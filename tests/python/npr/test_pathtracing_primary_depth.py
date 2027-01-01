# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check primary depth at grazing angles and subpixel coverage at reduced trace scales."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_pathtracing_curves_hair_and_froxel_volume import _configure_pt, _render_np


def check_tracing_scales(directory):
    """Old preset scripts keep their viewport and offline sizes, including manual overrides."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    eevee = bpy.context.scene.eevee
    expected = {
        'ULTRA_PERF': ('50', '67'),
        'BALANCED': ('67', '100'),
        'QUALITY': ('75', '100'),
        'NATIVE': ('100', '100'),
        'CUSTOM': ('100', '100'),
        'REFERENCE': ('100', '100'),
    }
    assert (eevee.pathtracing_viewport_scale, eevee.pathtracing_render_scale) == expected['BALANCED']
    for preset, pair in expected.items():
        eevee.pathtracing_preset = preset
        eevee.pathtracing_res_scale_mode = 'AUTO'
        assert (eevee.pathtracing_viewport_scale, eevee.pathtracing_render_scale) == pair
        assert eevee.pathtracing_use_reference == (preset == 'REFERENCE')
        for scale in ('50', '67', '75', '100'):
            eevee.pathtracing_res_scale_mode = scale
            assert (eevee.pathtracing_viewport_scale, eevee.pathtracing_render_scale) == (scale, scale)

    eevee.pathtracing_viewport_scale = '75'
    eevee.pathtracing_render_scale = '50'
    for reference in (False, True):
        eevee.pathtracing_use_reference = reference
        assert (eevee.pathtracing_viewport_scale, eevee.pathtracing_render_scale) == ('75', '50')
        assert (eevee.pathtracing_preset == 'REFERENCE') == reference

    path = str(directory / 'scales.blend')
    assert bpy.ops.wm.save_as_mainfile(filepath=path) == {'FINISHED'}
    assert bpy.ops.wm.open_mainfile(filepath=path, load_ui=False) == {'FINISHED'}
    eevee = bpy.context.scene.eevee
    assert eevee.pathtracing_use_reference
    eevee.pathtracing_use_reference = False
    assert not eevee.pathtracing_use_reference
    assert (eevee.pathtracing_viewport_scale, eevee.pathtracing_render_scale) == ('75', '50')


def check_rr_odd_extent(directory):
    """A unit-radiance emitter above a matte receiver cannot create HDR speckles."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=1637, samples=16)
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    eevee = scene.eevee
    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_denoiser_backend = 'DLSS_RR'
    eevee.pathtracing_dlss_preset = 'F'
    eevee.pathtracing_render_scale = '75'
    bpy.ops.object.camera_add(location=(0, 0, 3))
    scene.camera = bpy.context.object

    bpy.ops.mesh.primitive_plane_add(size=2, location=(0.1, 0, 4), rotation=(np.pi, 0, 0))
    lamp = bpy.context.object
    lamp.visible_shadow = False
    material = bpy.data.materials.new('Emitter')
    lamp.data.materials.append(material)
    material.pt_emission_mode = 'PHYSICAL'
    tree = material.node_tree
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (0.5, 0.5, 0.5, 1)
    emission.inputs['Strength'].default_value = 2
    tree.links.new(emission.outputs[0], tree.nodes['Material Output'].inputs['Surface'])

    bpy.ops.mesh.primitive_plane_add(size=20)
    material = bpy.data.materials.new('Matte')
    bpy.context.object.data.materials.append(material)
    bsdf = material.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (0.5, 0.5, 0.5, 1)
    bsdf.inputs['Roughness'].default_value = 1
    backends = set()
    for w, h in ((1637, 737), (361, 641), (640, 360)):
        scene.render.resolution_x, scene.render.resolution_y = w, h
        pixels, _ = _render_np(scene, directory / f'rr-{w}x{h}.exr')
        rgb = pixels[:, :, :3]
        print('PT_RR_EXTENT', w, h, eevee.pathtracing_active_denoiser_backend, rgb.max(), flush=True)
        backends.add(eevee.pathtracing_active_denoiser_backend)
        assert eevee.pathtracing_dlss_preset == 'F'
        assert eevee.pathtracing_active_res_scale == '75%'
        assert np.median(rgb) > 0.01
        assert rgb.max() < 1.0, 'Reconstruction exceeded the radiance of the only emitter'
    assert len(backends) == 1, 'Odd sizes must use the same denoiser as the even control'


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=200, samples=8)
    scene.render.resolution_x = 480
    scene.eevee.pathtracing_use_custom_samples = True
    scene.eevee.pathtracing_render_samples = 8
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0.0
    bpy.ops.object.light_add(type='SUN')
    bpy.context.object.data.energy = np.pi
    bpy.ops.mesh.primitive_cube_add(size=2, location=(0, 16, -0.003))
    receiver = bpy.context.object
    receiver.scale = (5, 29, 0.003)
    bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
    material = bpy.data.materials.new('Diffuse receiver')
    receiver.data.materials.append(material)
    tree = material.node_tree
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (0.6, 0.6, 0.6, 1)
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])

    bpy.ops.object.camera_add(location=(-0.49, -4.774, 0.826), rotation=(1.645176, 0, -0.057624))
    scene.camera = bpy.context.object
    camera = scene.camera.data
    camera.sensor_fit = 'VERTICAL'
    camera.lens = 38.18
    camera.clip_end = 500
    for projection in ('PERSP', 'ORTHO'):
        camera.type = projection
        if projection == 'ORTHO':
            scene.camera.location = (0, 10, 2)
            scene.camera.rotation_euler = (0, 0, 0)
            camera.ortho_scale = 4
        for scale in ('100', '67'):
            scene.eevee.pathtracing_viewport_scale = '50'
            scene.eevee.pathtracing_render_scale = scale
            levels = []
            for clip_start in (0.01, 0.0001):
                camera.clip_start = clip_start
                pixels, _ = _render_np(scene, directory / f'{projection}-{scale}-{clip_start}.exr')
                assert scene.eevee.pathtracing_active_res_scale == scale + '%'
                # Read the interior of the slab, away from its silhouette and the far edge.
                levels.append(pixels[49:65, 203:250, :3].mean(axis=2))
            control, small = levels
            print('PT_PRIMARY_DEPTH', projection, scale, control.mean(), small.mean(), flush=True)
            assert control.mean() > 0.3, 'Control receiver is not illuminated'
            assert np.mean(np.abs(small - control)) < 0.08 * control.mean(), 'Near clip changed lighting'


def check_thin_coverage(directory):
    """A subpixel opaque silhouette must retain its full-resolution coverage."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    size = 192
    samples = 32
    _configure_pt(scene, size=size, samples=samples)
    eevee = scene.eevee
    eevee.pathtracing_preset = 'CUSTOM'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = samples
    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_denoiser_backend = 'NRD_SH'
    eevee.pathtracing_use_restir_gi = False
    eevee.pathtracing_use_psr = False
    background = scene.world.node_tree.nodes['Background']
    background.inputs['Color'].default_value = (1, 1, 1, 1)
    background.inputs['Strength'].default_value = 1
    bpy.ops.object.camera_add(location=(0, 0, 3))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 3
    pixel = scene.camera.data.ortho_scale / size
    material = bpy.data.materials.new('Opaque wire')
    tree = material.node_tree
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (0.04, 0.04, 0.04, 1)
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    # Sample different subpixel phases with a fixed camera.
    # Each 24-row band contains a single 0.45-pixel wire, surrounded by empty sky.
    for i in range(8):
        y = (i + 0.5) * 24 - size / 2 + (i + 0.5) / 8
        bpy.ops.mesh.primitive_plane_add(size=1, location=(0, y * pixel, 0))
        wire = bpy.context.object
        wire.scale = (3.5, 0.45 * pixel, 1)
        wire.rotation_euler.z = (1 if i % 2 else -1) * 0.06
        wire.data.materials.append(material)

    widths = {}
    for scale in ('100', '67', '50'):
        eevee.pathtracing_res_scale_mode = scale
        rgba, _ = _render_np(scene, directory / f'thin-{scale}.exr')
        assert eevee.pathtracing_active_denoiser_backend == 'NRD', eevee.pathtracing_active_denoiser_backend
        assert eevee.pathtracing_active_res_scale == scale + '%', eevee.pathtracing_active_res_scale
        # Integrate across each wire to allow reconstruction to spread the same
        # energy over adjacent rows. Keep columns separate to catch broken lines.
        luma = rgba[:, 16:-16, :3].mean(axis=2).reshape(8, 24, -1)
        sky = luma[:, :3].mean()
        assert sky > 0.8, 'Control sky is not illuminated'
        widths[scale] = (1 - luma / sky).sum(axis=1)

    control = widths['100']
    # Expected integrated darkening is approximately 0.45 * (1 - 0.04) = 0.432.
    assert 0.30 < control.mean() < 0.55, ('Unexpected full-resolution coverage', control.mean())
    for scale in ('67', '50'):
        ratio = widths[scale].mean() / control.mean()
        error = np.abs(widths[scale] - control).mean() / control.mean()
        print('PT_THIN_COVERAGE', scale, ratio, error, flush=True)
        assert 0.88 <= ratio <= 1.12, ('Scaled wire lost or gained coverage', scale, ratio)
        assert error < 0.20, ('Scaled wire has local gaps or excess coverage', scale, error)


def check_sun_subsamples(directory):
    """Several visibility samples must preserve the integrated shadow of a finite sun."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    size = 192
    _configure_pt(scene, size=size, samples=32)
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    eevee = scene.eevee
    eevee.pathtracing_preset = 'CUSTOM'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 32
    eevee.pathtracing_denoiser_backend = 'NRD_SH'
    eevee.pathtracing_use_restir_gi = False
    eevee.pathtracing_use_psr = False
    bpy.ops.object.camera_add(location=(0, 0, 3))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 3
    # The overhead camera sees a six-pixel-wide shadow centered on the plane.
    # The blocker is left of the measurement region and reflects no light.
    for name, location, scale, albedo in (
            ('Receiver', (0, 0, 0), (5, 5, 1), 0.7),
            ('Blocker', (-0.5, 0, 0.5), (6 * 3 / size, 1.5, 1), 0.0)):
        bpy.ops.mesh.primitive_plane_add(size=1, location=location)
        plane = bpy.context.object
        plane.scale = scale
        material = bpy.data.materials.new(name)
        plane.data.materials.append(material)
        tree = material.node_tree
        diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
        diffuse.inputs['Color'].default_value = (albedo, albedo, albedo, 1)
        tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    bpy.ops.object.light_add(type='SUN', location=(-2, 0, 2), rotation=(0, -np.pi / 4, 0))
    sun = bpy.context.object.data
    sun.energy = 6
    sun.angle = 0.14
    profiles = []
    for samples, backend in ((1, 'Off'), (4, 'NRD')):
        eevee.pathtracing_samples_per_pixel = samples
        eevee.pathtracing_use_denoise = backend == 'NRD'
        pixels, _ = _render_np(scene, directory / f'sun-{samples}.exr')
        assert eevee.pathtracing_active_denoiser_backend == backend, eevee.pathtracing_active_denoiser_backend
        assert eevee.pathtracing_active_res_scale == '100%', eevee.pathtracing_active_res_scale
        row = pixels[64:128, 76:116, :3].mean(axis=(0, 2))
        lit = (row[:5].mean() + row[-5:].mean()) * 0.5
        assert lit > 0.2, 'Receiver is not illuminated'
        profiles.append(1 - row[8:32] / lit)
    raw, filtered = profiles
    assert 5 < raw.sum() < 7, ('Unexpected control shadow', raw.sum())
    ratio = filtered.sum() / raw.sum()
    error = np.abs(filtered - raw).mean()
    print('PT_SUN_SUBSAMPLES', ratio, error, flush=True)
    assert 0.85 < ratio < 1.15, ('Sub-samples changed integrated visibility', ratio)
    assert error < 0.08, ('Sub-samples changed the penumbra', error)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        check_tracing_scales(Path(tmp))
        check_rr_odd_extent(Path(tmp))
        check(Path(tmp))
        check_thin_coverage(Path(tmp))
        check_sun_subsamples(Path(tmp))
    print('PT_PRIMARY_DEPTH_OK', flush=True)
