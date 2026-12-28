# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check swept shadows, sample budgets, and centered exposure on the first animation frame."""

import os
from pathlib import Path
import re
import sys

import bpy
import gpu
import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture


def setup(light_count):
    scene = fixture(256, mode='NATIVE_BSDF', light_count=light_count, radius=.001)
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 2
    scene.frame_start = scene.frame_end = 2
    scene.frame_set(2)
    scene.render.use_motion_blur = True
    scene.render.motion_blur_position = 'CENTER'
    scene.render.motion_blur_shutter = .5
    settings = scene.eevee
    settings.use_raytracing = True
    settings.ray_tracing_method = 'PATH_TRACING'
    settings.use_pathtracing_cycles_alignment = True
    settings.pathtracing_use_custom_samples = True
    settings.pathtracing_render_samples = 32
    settings.pathtracing_res_scale_mode = '100'
    settings.pathtracing_use_denoise = False
    settings.pathtracing_denoiser_backend = 'NONE'
    settings.motion_blur_steps = 1
    settings.use_performance_profiler = True
    settings.use_performance_profiler_pause = False
    return scene


def animate(scene, card):
    for frame in (1, 3):
        card.location.x = frame - 2
        assert card.keyframe_insert(data_path='location', index=0, frame=frame)
    anim = card.animation_data
    curve, = anim.action.layers[0].strips[0].channelbag(anim.action_slot).fcurves
    for key in curve.keyframe_points:
        key.interpolation = 'LINEAR'
    curve.update()
    scene.frame_set(2, subframe=.25)
    evaluated = card.evaluated_get(bpy.context.evaluated_depsgraph_get())
    assert abs(evaluated.location.x - .25) < 1e-4, evaluated.location.x
    scene.frame_set(2)


def render(scene, out, name, animation=False):
    scene.frame_set(2)
    scene.render.filepath = str(out / (name + ('-####' if animation else '.exr')))
    if animation:
        assert bpy.ops.render.render(animation=True) == {'FINISHED'}
    else:
        assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    assert scene.frame_current == 2 and scene.frame_subframe == 0
    path = out / (name + ('-0002.exr' if animation else '.exr'))
    image = bpy.data.images.load(str(path), check_existing=False)
    pixels = np.asarray(image.pixels[:], dtype=np.float32).reshape(256, 256, 4)
    bpy.data.images.remove(image)
    assert np.isfinite(pixels).all(), name
    report = scene.eevee.performance_profiler_render_report
    (out / (name + '.txt')).write_text(report, encoding='utf8')
    return pixels[:, :, :3]


def swept_shadow(out):
    scene = setup(1)
    settings = scene.eevee
    light = bpy.data.objects['TestLight0']
    light.rotation_euler.x = -np.pi / 3
    light.data.energy = 5
    # The card is entirely off camera. Only its cast shadow moves across the static receiver.
    card = bpy.data.objects['Blocker']
    card.data.materials.clear()
    corners = ((0, 1.1, 1), (4, 1.1, 1), (4, 3, 1), (0, 3, 1))
    for vertex, co in zip(card.data.vertices, corners):
        vertex.co = co
    card.data.update()
    # Remove one-time shader waits from the synchronization count.
    render(scene, out, 'warmup')
    for name in ('static', 'auto', 'manual', 'legacy', 'disabled'):
        if name == 'auto':
            animate(scene, card)
        settings.motion_blur_steps = 8 if name == 'manual' else 1
        settings.use_pathtracing_cycles_alignment = name != 'legacy'
        scene.view_layers[0].use_motion_blur = name != 'disabled'
        pixels = render(scene, out, name)
        report = settings.performance_profiler_render_report
        count = int(re.search(r'Sample Count:\s+(\d+)', report)[1])
        syncs = int(re.search(r' - Sync\.Begin\s+[\d.]+ ms \((\d+) call', report)[1])
        assert count == 32, (name, count)
        signal = pixels[108:148].mean(axis=(0, 2))
        lit = signal[24:60].mean()
        dark = signal[196:232].mean()
        assert lit > dark + .15, (name, lit, dark)
        profile = (signal - dark) / (lit - dark)
        # A uniform shutter at 128 pixels/frame exposes 64 pixels during half a frame.
        expected = np.clip((160.0 - np.arange(256) - .5) / 64, 0, 1)
        error = float(np.abs(profile[96:160] - expected[96:160]).mean())
        width = int(np.count_nonzero((profile > .07) & (profile < .93)))
        print('PT_SHADOW', name, count, syncs, error, width, flush=True)
        if name in ('auto', 'manual'):
            assert error < .07 and width > 40, (name, error, width)
        else:
            assert syncs == 1 and width < 8, (name, syncs, width)


def first_frame(out):
    scene = setup(0)
    # Isolate the two velocity endpoints from multisampling within the shutter.
    scene.eevee.use_pathtracing_cycles_alignment = False
    scene.eevee.pathtracing_render_samples = 16
    bpy.data.objects['Blocker'].hide_render = True
    card = bpy.data.objects['Receiver']
    card.scale = (.035, 1, 1)
    tree = card.active_material.node_tree
    tree.nodes.clear()
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (.9, 0, 0, 1)
    tree.links.new(emission.outputs[0], tree.nodes.new('ShaderNodeOutputMaterial').inputs['Surface'])
    animate(scene, card)
    profiles = {}
    for name in ('first', 'vector', 'still'):
        scene.view_layers[0].use_pass_vector = name == 'vector'
        image = render(scene, out, name, animation=name != 'still')
        profile = np.maximum((image[48:208, :, 0] - image[48:208, :, 1]).mean(axis=0), 0)
        assert profile.max() > .2 and np.count_nonzero(profile > .06) > 48, name
        center = float(np.dot(np.arange(256) + .5, profile) / profile.sum())
        print('PT_SHUTTER_CENTER', name, center, flush=True)
        assert abs(center - 128) < 2, (name, center)
        profiles[name] = profile
    for name in ('first', 'vector'):
        error = float(abs(profiles[name] - profiles['still']).mean())
        assert error < .01, (name, error)


if __name__ == '__main__':
    directory = Path(os.environ['BLENDER_TEST_OUTPUT_DIR'])
    directory.mkdir(parents=True, exist_ok=True)
    gpu.init()
    assert bpy.context.scene.eevee.is_hardware_raytracing_supported
    swept_shadow(directory)
    first_frame(directory)
    print('PT_SHUTTER_OK', flush=True)
