# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check shutter timing, sequence budgets, temporal reconstruction, and captured lighting."""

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


def animate(scene, card, start=1, end=3, speed=1):
    center = (start + end) / 2
    for frame in (start, end):
        card.location.x = (frame - center) * speed
        assert card.keyframe_insert(data_path='location', index=0, frame=frame)
    anim = card.animation_data
    curve, = anim.action.layers[0].strips[0].channelbag(anim.action_slot).fcurves
    for key in curve.keyframe_points:
        key.interpolation = 'LINEAR'
    curve.update()
    scene.frame_set(2, subframe=.25)
    evaluated = card.evaluated_get(bpy.context.evaluated_depsgraph_get())
    assert abs(evaluated.location.x - (2.25 - center) * speed) < 1e-4, evaluated.location.x
    scene.frame_set(2)


def read_pixels(path):
    image = bpy.data.images.load(str(path), check_existing=False)
    try:
        pixels = np.asarray(image.pixels[:], dtype=np.float32).reshape(image.size[1], image.size[0], 4)
    finally:
        bpy.data.images.remove(image)
    assert np.isfinite(pixels).all(), path
    return pixels[:, :, :3]


def sample_count(settings):
    return int(re.search(r'Sample Count:\s+(\d+)', settings.performance_profiler_render_report)[1])


def render(scene, out, name, animation=False):
    scene.frame_set(2)
    scene.render.filepath = str(out / (name + ('-####' if animation else '.exr')))
    if animation:
        assert bpy.ops.render.render(animation=True) == {'FINISHED'}
    else:
        assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    assert scene.frame_current == 2 and scene.frame_subframe == 0
    path = out / (name + ('-0002.exr' if animation else '.exr'))
    report = scene.eevee.performance_profiler_render_report
    (out / (name + '.txt')).write_text(report, encoding='utf8')
    return read_pixels(path)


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
        count = sample_count(settings)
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


def emissive_card(scale):
    bpy.data.objects['Blocker'].hide_render = True
    card = bpy.data.objects['Receiver']
    card.scale = scale
    tree = card.active_material.node_tree
    tree.nodes.clear()
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (.9, 0, 0, 1)
    tree.links.new(emission.outputs[0], tree.nodes.new('ShaderNodeOutputMaterial').inputs['Surface'])
    return card


def first_frame(out):
    scene = setup(0)
    # Isolate the two velocity endpoints from multisampling within the shutter.
    scene.eevee.use_pathtracing_cycles_alignment = False
    scene.eevee.pathtracing_render_samples = 16
    animate(scene, emissive_card((.035, 1, 1)))
    profiles = {}
    for name in ('first', 'vector', 'still', 'warmup', 'cold'):
        scene.view_layers[0].use_pass_vector = name == 'vector'
        # Keep the exposure centered when warmup or cold samples would occupy
        # whole shutter intervals if they counted towards the exposure.
        if name in ('warmup', 'cold'):
            settings = scene.eevee
            settings.motion_blur_steps = 4
            settings.pathtracing_seq_enable = True
            settings.pathtracing_seq_mode = 'FAST_AI'
            settings.pathtracing_seq_samples = 4
            settings.pathtracing_seq_warmup = 5 if name == 'warmup' else 0
            settings.pathtracing_seq_discard_first = 1 if name == 'warmup' else 2
        image = render(scene, out, name, animation=name != 'still')
        if name in ('warmup', 'cold'):
            count = sample_count(settings)
            assert count == (10 if name == 'warmup' else 6), (name, count)
        profile = np.maximum((image[48:208, :, 0] - image[48:208, :, 1]).mean(axis=0), 0)
        assert profile.max() > .2 and np.count_nonzero(profile > .06) > 48, name
        center = float(np.dot(np.arange(256) + .5, profile) / profile.sum())
        print('PT_SHUTTER_CENTER', name, center, flush=True)
        assert abs(center - 128) < 2, (name, center)
        profiles[name] = profile
    for name in ('first', 'vector'):
        error = float(abs(profiles[name] - profiles['still']).mean())
        assert error < .01, (name, error)


def sequence_lens(out):
    """Discarded samples must not shift a defocused image, even with partial lens rings."""
    scene = setup(0)
    scene.render.use_compositing = False
    emissive_card((.08, .08, .08))
    camera = scene.camera.data
    camera.dof.use_dof = True
    camera.dof.focus_distance = 2
    camera.dof.aperture_fstop = .15
    settings = scene.eevee
    settings.pathtracing_seq_enable = True
    settings.pathtracing_seq_mode = 'FAST_AI'
    settings.pathtracing_seq_discard_first = 0
    settings.pathtracing_use_denoise = True
    settings.pathtracing_denoiser_backend = 'NRD_SH'
    settings.use_bokeh_jittered = True
    xy = np.arange(256, dtype=np.float64) + .5
    for steps, samples in [(1, 4), (1, 5), (1, 7), (2, 4), (2, 6)]:
        settings.motion_blur_steps = steps
        settings.pathtracing_seq_samples = samples
        centers = []
        for warmup in (0, 5):
            settings.pathtracing_seq_warmup = warmup
            tag = f'lens_{steps}_{samples}_{warmup}'
            red = render(scene, out, tag, animation=True)[:, :, 0].astype(np.float64)
            assert sample_count(settings) == samples + warmup, tag
            assert red.sum() > 100 and red.max() > .1, tag
            centers.append(np.array([xy @ red.sum(axis=0), xy @ red.sum(axis=1)]) / red.sum())
        shift = np.linalg.norm(centers[0] - centers[1])
        print('PT_LENS_SHIFT', steps, samples, shift, centers, flush=True)
        assert shift < .8 and np.max(abs(np.array(centers) - 128)) < 1, (steps, samples, centers)


def sequence_subpixel_coverage(out):
    """A static edge must retain its subpixel coverage across all shutter intervals."""
    scene = setup(0)
    scene.frame_end = 6
    scene.render.use_compositing = False
    emissive_card((.08, .08, .08)).rotation_euler.z = .19
    settings = scene.eevee
    settings.pathtracing_use_denoise = True
    settings.pathtracing_denoiser_backend = 'NRD_SH'
    settings.pathtracing_seq_enable = True
    settings.pathtracing_seq_mode = 'FAST_AI'
    settings.pathtracing_seq_discard_first = 0
    settings.pathtracing_seq_warmup = 5
    settings.pathtracing_res_scale_mode = '67'
    for steps, samples in [(1, 2), (2, 2), (3, 3), (4, 4), (1, 4), (2, 4), (2, 6), (3, 6), (3, 9)]:
        settings.motion_blur_steps = steps
        settings.pathtracing_seq_samples = samples
        tag = f'static_{steps}_{samples}'
        first = render(scene, out, tag, animation=True)
        assert settings.pathtracing_active_denoiser_backend == 'NRD'
        assert settings.pathtracing_active_res_scale == '67%'
        rgb = np.stack([first] + [read_pixels(out / f'{tag}-{frame:04d}.exr') for frame in range(3, 7)])
        # Subtract the neutral world, then restrict the comparison to the slanted edges.
        red = rgb[:, :, :, 0] - rgb[:, :, :, 1]
        mask = np.hypot(*np.gradient(red.mean(axis=0))) > .1
        assert 100 < mask.sum() < 2000 and red.max() > .75, tag
        diff = abs(np.diff(red, axis=0))[:, mask]
        print('PT_STATIC_JITTER', tag, diff.mean(), diff.max(), mask.sum(), flush=True)
        assert diff.mean() < .005, (tag, diff.mean())


def sequence_budget(out):
    """Only active shutter intervals round sequence exposure. Ordinary DoF fills whole rings."""
    scene = setup(0)
    scene.render.use_compositing = False
    emissive_card((1, 1, 1))
    scene.camera.data.dof.use_dof = True
    scene.camera.data.dof.focus_distance = scene.camera.location.z
    settings = scene.eevee
    settings.pathtracing_render_samples = 8
    settings.pathtracing_seq_samples = 5
    settings.pathtracing_seq_warmup = 4
    settings.pathtracing_seq_discard_first = 2
    settings.motion_blur_steps = 4
    settings.use_bokeh_jittered = True
    cases = [('ring', 19), ('disabled', 11), ('layer', 11), ('four_steps', 14), ('unbiased', 5)]
    if os.environ.get('BLENDER_DLSS_SR_TEST_FAILURE') == 'after_first_sample':
        cases.append(('retry', 11))
    for tag, expected in cases:
        scene.render.use_motion_blur = tag in ('layer', 'four_steps')
        scene.view_layers[0].use_motion_blur = tag != 'layer'
        settings.pathtracing_seq_enable = tag != 'ring'
        settings.pathtracing_seq_mode = 'UNBIASED_FINAL' if tag == 'unbiased' else 'FAST_AI'
        settings.dlss_sr_render_quality = 'QUALITY' if tag == 'retry' else 'OFF'
        pixels = render(scene, out, 'budget_' + tag)
        count = sample_count(settings)
        print('PT_SEQUENCE_BUDGET', tag, count, expected, flush=True)
        assert count == expected, (tag, count, expected)
        if tag == 'retry':
            assert 'test injection' in settings.dlss_sr_render_status, settings.dlss_sr_render_status
        np.testing.assert_allclose(pixels[32:-32, 32:-32].mean(axis=(0, 1)), [.9, 0, 0], atol=.03)


def sequence_receiver(light_count, samples, end):
    scene = setup(light_count)
    scene.frame_end = end
    scene.render.use_compositing = False
    tree = bpy.data.objects['Receiver'].active_material.node_tree
    tree.nodes.clear()
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    tree.links.new(diffuse.outputs[0], tree.nodes.new('ShaderNodeOutputMaterial').inputs['Surface'])
    settings = scene.eevee
    settings.pathtracing_use_denoise = True
    settings.pathtracing_denoiser_backend = 'NRD_SH'
    settings.pathtracing_seq_enable = True
    settings.pathtracing_seq_mode = 'FAST_AI'
    settings.pathtracing_seq_samples = samples
    settings.pathtracing_seq_warmup = 4
    settings.pathtracing_seq_discard_first = 0
    return scene


def moving_area_shadow(out):
    """A moving off-camera card casts a 32 px penumbra on a stationary receiver."""
    scene = sequence_receiver(1, 4, 9)
    card = bpy.data.objects['Blocker']
    card.data.materials.clear()
    corners = ((0, 1.1, 2), (4, 1.1, 2), (4, 2.1, 2), (0, 2.1, 2))
    for vertex, co in zip(card.data.vertices, corners):
        vertex.co = co
    card.data.update()
    lamp = bpy.data.objects['TestLight0']
    lamp.location = (0, 3, 4)
    lamp.data.type = 'AREA'
    lamp.data.shape = 'SQUARE'
    lamp.data.energy = 300
    lamp.data.size = .25
    animate(scene, card, start=1, end=10, speed=1 / 16)
    settings = scene.eevee
    settings.pathtracing_seq_warmup = 5
    for mode in ('100', '67'):
        settings.pathtracing_res_scale_mode = mode
        render(scene, out, 'shadow_' + mode, animation=True)
        assert settings.pathtracing_active_denoiser_backend == 'NRD'
        assert settings.pathtracing_active_res_scale == mode + '%'
        for frame in range(2, 10):
            pixels = read_pixels(out / f'shadow_{mode}-{frame:04d}.exr')
            profile = pixels[96:160].mean(axis=(0, 2))
            lit, dark = profile[20:40].mean(), profile[-40:-20].mean()
            assert lit > dark + .1, (mode, frame, lit, dark)
            profile = (profile - dark) / (lit - dark)
            edge = np.count_nonzero(profile > .5)
            target = 128 + (frame - 5.5) * 16
            width = np.count_nonzero((profile > .1) & (profile < .9))
            print('PT_AREA_SHADOW', mode, frame, edge, target, width, flush=True)
            assert abs(edge - target) <= 4 and 16 <= width <= 44, (mode, frame, edge, width)


def captured_world(out):
    """A stationary sky must converge. An eightfold jump must appear in the first bright frame."""
    scene = sequence_receiver(0, 2, 6)
    bpy.data.objects['Blocker'].hide_render = True
    tree = scene.world.node_tree
    tree.nodes.clear()
    direction = tree.nodes.new('ShaderNodeTexCoord')
    split = tree.nodes.new('ShaderNodeSeparateXYZ')
    absolute = tree.nodes.new('ShaderNodeMath')
    absolute.operation = 'ABSOLUTE'
    ramp = tree.nodes.new('ShaderNodeValToRGB')
    ramp.color_ramp.elements[0].color = (.24, .30, .45, 1)
    ramp.color_ramp.elements[0].position = .98
    ramp.color_ramp.elements[1].color = (25, 18, 8, 1)
    bg = tree.nodes.new('ShaderNodeBackground')
    tree.links.new(direction.outputs['Generated'], split.inputs[0])
    tree.links.new(split.outputs['Z'], absolute.inputs[0])
    tree.links.new(absolute.outputs[0], ramp.inputs[0])
    tree.links.new(ramp.outputs[0], bg.inputs['Color'])
    tree.links.new(bg.outputs[0], tree.nodes.new('ShaderNodeOutputWorld').inputs['Surface'])
    strength = bg.inputs['Strength']
    for frame, value in [(2, .3), (5, 2.4)]:
        strength.default_value = value
        assert strength.keyframe_insert(data_path='default_value', frame=frame)
    anim = tree.animation_data
    curve, = anim.action.layers[0].strips[0].channelbag(anim.action_slot).fcurves
    for point in curve.keyframe_points:
        point.interpolation = 'CONSTANT'
    curve.update()
    render(scene, out, 'world', animation=True)
    assert scene.eevee.pathtracing_active_denoiser_backend == 'NRD'
    frames = np.stack([read_pixels(out / f'world-{frame:04d}.exr')[24:-24, 24:-24].mean(axis=2)
                       for frame in range(2, 7)])
    means = frames.mean(axis=(1, 2))
    assert min(means) > .001, means
    noise = frames.std(axis=(1, 2)) / means
    print('PT_CAPTURED_WORLD', means, noise, flush=True)
    np.testing.assert_allclose(means / means[0], [1, 1, 1, 8, 8], rtol=.12)
    assert noise[2] < .9 * noise[0], noise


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
            pixels = read_pixels(path)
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
    sequence_budget(directory)
    sequence_lens(directory)
    sequence_subpixel_coverage(directory)
    moving_area_shadow(directory)
    captured_world(directory)
    sequence_motion(directory)
    print('PT_SHUTTER_OK', flush=True)
