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


def sequence_motion(out):
    """Guide motion must point to the last sample, including across and within shutters."""
    scene = setup(0)
    bpy.data.objects['Blocker'].hide_render = True
    scene.frame_start, scene.frame_end = 2, 4
    scene.render.resolution_x, scene.render.resolution_y = 240, 144
    scene.render.use_compositing = False
    settings = scene.eevee
    settings.pathtracing_use_denoise = True
    settings.pathtracing_denoiser_backend = 'NRD_SH'
    settings.pathtracing_debug_view = 'GUIDE_MOTION'
    settings.pathtracing_seq_enable = True
    settings.pathtracing_seq_mode = 'FAST_AI'
    settings.pathtracing_seq_use_deform_mv = True
    settings.pathtracing_seq_warmup = settings.pathtracing_seq_discard_first = 0

    def linear(owner):
        animation = owner.animation_data
        bag = animation.action.layers[0].strips[0].channelbag(animation.action_slot)
        for curve in bag.fcurves:
            for point in curve.keyframe_points:
                point.interpolation = 'LINEAR'
            curve.update()

    # Two foreground cards move relative to a stationary background. At 120 px/unit
    # the camera moves (+3,+1.5) per frame, the cards (+15,+6) and (-9,-3).
    surface = bpy.data.objects['Receiver'].active_material
    bpy.ops.mesh.primitive_plane_add(size=.4, location=(-.45, .125, 1))
    rigid = bpy.context.object
    rigid.data.materials.append(surface)
    bpy.ops.mesh.primitive_plane_add(size=.4, location=(.45, .125, 1))
    deform = bpy.context.object
    deform.data.materials.append(surface)
    deform.shape_key_add(name='Basis')
    key = deform.shape_key_add(name='Slide')
    for point in key.data:
        point.co.x -= .3
        point.co.y -= .1
    for frame in (1, 5):
        scene.camera.location = ((frame - 3) * .025, (frame - 3) * .0125, 6)
        rigid.location = (-.45 + (frame - 3) * .125, .125 + (frame - 3) * .05, 1)
        key.value = (frame - 1) / 4
        assert scene.camera.keyframe_insert(data_path='location', frame=frame)
        assert rigid.keyframe_insert(data_path='location', frame=frame)
        assert key.keyframe_insert(data_path='value', frame=frame)
    for owner in (scene.camera, rigid, deform.data.shape_keys):
        linear(owner)

    # EXR rows in bpy start at the bottom. The motion guide uses top-down Y and
    # stores previous minus current displacement in trace pixels, mapped to [0,1].
    probes = (('floor', 120, 24, 3, -1.5), ('rigid', 66, 87, -12, 4.5), ('shape', 156, 81, 12, -4.5))
    failures = []
    # Debug view displays the final sample. With two steps on a half-frame shutter,
    # their centers are .25 frames apart, including on the first output frame.
    # Two or more samples within the same step must report zero displacement.
    cases = (
        ('full', '100', None, 'CENTER', 1, 1),
        ('center', '100', .5, 'CENTER', 1, 1),
        ('start', '100', .5, 'START', 1, 1),
        ('end', '100', .5, 'END', 1, 1),
        ('scaled', '67', .25, 'CENTER', 1, 1),
        ('repeat', '100', .5, 'CENTER', 1, 2),
        ('substep', '100', .5, 'CENTER', 2, 2),
        ('subrepeat', '100', .5, 'CENTER', 2, 4),
        ('cut', '100', .5, 'CENTER', 1, 1),
    )
    for label, mode, shutter, position, steps, samples in cases:
        scene.frame_set(2)
        settings.pathtracing_res_scale_mode = mode
        settings.pathtracing_seq_cut_distance = .01 if label == 'cut' else 0
        settings.motion_blur_steps = steps
        settings.pathtracing_seq_samples = samples
        scene.render.use_motion_blur = shutter is not None
        scene.render.motion_blur_position = position
        if shutter is not None:
            scene.render.motion_blur_shutter = shutter
        scene.render.filepath = str(out / ('guide_' + label + '_####'))
        assert bpy.ops.render.render(animation=True) == {'FINISHED'}
        assert settings.pathtracing_active_denoiser_backend == 'NRD'
        assert settings.pathtracing_active_res_scale == mode + '%'
        for frame in (2, 3, 4):
            elapsed = 0 if frame == 2 or label == 'cut' else 1
            if samples > steps:
                elapsed = 0
            elif steps > 1:
                elapsed = shutter / steps
            scale = 1 if mode == '100' else 2 / 3
            path = out / f'guide_{label}_{frame:04d}.exr'
            image = bpy.data.images.load(str(path), check_existing=False)
            try:
                pixels = np.asarray(image.pixels[:], dtype=np.float32).reshape(144, 240, 4)
            finally:
                bpy.data.images.remove(image)
            assert np.isfinite(pixels).all(), path
            for kind, cx, cy, dx, dy in probes:
                x = round(cx - (frame - 3) * dx)
                y = round(cy + (frame - 3) * dy)
                observed = (pixels[y - 6:y + 6, x - 6:x + 6, :2] - .5) * 50
                target = np.array([dx, dy]) * scale * elapsed
                error = float(np.max(abs(observed - target)))
                center = observed.mean(axis=(0, 1))
                print('PT_SEQUENCE_GUIDE', label, frame, kind, center, target, error, flush=True)
                if error > .2:
                    failures.append((label, frame, kind, center, target, error))
    assert not failures, failures


if __name__ == '__main__':
    directory = Path(os.environ['BLENDER_TEST_OUTPUT_DIR'])
    directory.mkdir(parents=True, exist_ok=True)
    gpu.init()
    assert bpy.context.scene.eevee.is_hardware_raytracing_supported
    swept_shadow(directory)
    first_frame(directory)
    sequence_motion(directory)
    print('PT_SHUTTER_OK', flush=True)
