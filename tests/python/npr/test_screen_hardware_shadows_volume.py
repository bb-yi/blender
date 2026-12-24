# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Screen ray tracing must shadow both surfaces and fog without shadow maps."""

from math import pi
from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gbuffer_output import (
    SKY_COLOR,
    emission_material,
    make_light,
    make_plane,
    make_world,
    link_color,
    link_value,
    link_vector,
    pixel,
    render,
    setup_scene,
)


def fog_scene(density):
    scene = setup_scene()
    scene.eevee.taa_render_samples = 4
    scene.eevee.use_raytracing = True
    scene.eevee.use_fast_gi = False
    scene.eevee.use_volumetric_shadows = True
    scene.eevee.ray_tracing_method = 'SCREEN'
    scene.eevee.use_shadows = True
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    world = make_world(scene, (0.0, 0.0, 0.0, 1.0))
    world_volume = next(node for node in world.nodes if node.bl_idname == 'ShaderNodeOutputWorld')
    volume = world.nodes.new('ShaderNodeVolumePrincipled')
    volume.inputs['Density'].default_value = density
    volume.inputs['Color'].default_value = (0.8, 0.8, 0.8, 1.0)
    world.links.new(volume.outputs['Volume'], world_volume.inputs['Volume'])

    return scene


def test_surface(directory):
    scene = fog_scene(0.02)
    world = scene.world.node_tree
    gbuffer = world.nodes.new('ShaderNodeOutputGBuffer')
    gbuffer.surface_source = 'PBR'
    link_value(world, gbuffer.inputs['Depth'], 3.0)
    link_color(world, gbuffer.inputs['Base Color'], (0.8, 0.8, 0.8, 1.0))
    link_vector(world, gbuffer.inputs['Normal'], (0.0, 0.0, 1.0))

    light = make_light(scene, (-1.0, 0.0, 5.0), 40.0)
    light.shadow_soft_size = 0.0
    blocker = make_plane('Volume hardware shadow blocker',
                         emission_material('Volume shadow blocker', SKY_COLOR), 4.0, size=0.45)
    blocker.location.x = -0.5

    light.use_shadow = False
    unoccluded = render(scene, directory, 'volume-hwrt-unoccluded')
    light.use_shadow = True
    shadowed = render(scene, directory, 'volume-hwrt-shadowed')

    unoccluded_shadow = pixel(unoccluded, 'Combined', 'RGBA', u=0.55)
    shadowed_shadow = pixel(shadowed, 'Combined', 'RGBA', u=0.55)
    unoccluded_lit = pixel(unoccluded, 'Combined', 'RGBA', u=0.85)
    shadowed_lit = pixel(shadowed, 'Combined', 'RGBA', u=0.85)
    values = np.array([unoccluded_shadow, shadowed_shadow, unoccluded_lit, shadowed_lit])
    assert np.isfinite(values).all(), values
    assert max(unoccluded_shadow[:3]) > 0.02, unoccluded_shadow
    assert shadowed_shadow[0] < unoccluded_shadow[0] * 0.4, (
        unoccluded_shadow, shadowed_shadow)
    assert max(shadowed_shadow[:3]) > 0.0, shadowed_shadow
    assert shadowed_lit[0] > 0.02, shadowed_lit
    np.testing.assert_allclose(shadowed_lit[:3], unoccluded_lit[:3], atol=0.02)
    print('SCREEN_HWRT_VOLUME',
          unoccluded_shadow, shadowed_shadow, unoccluded_lit, shadowed_lit, flush=True)


def test_fog(directory, kind, method, hardware, glass=0.0):
    scene = fog_scene(0.15)
    ee = scene.eevee
    ee.volumetric_method = method
    ee.volumetric_tile_size = '4'
    ee.use_volume_custom_range = True
    ee.volumetric_start = 0.1
    ee.volumetric_end = 6.0
    ee.ray_tracing_options.use_hardware_shadows = hardware
    # An edge-on wall casts a shadow across the camera rays. Both probes see only fog.
    wall_material = emission_material('Black', (0, 0, 0, 1))
    if glass:
        wall_material = bpy.data.materials.new('Transmissive shadow blocker')
        wall_material.use_nodes = True
        wall_bsdf = wall_material.node_tree.nodes['Principled BSDF']
        wall_bsdf.inputs['Base Color'].default_value = (0.8, 0.9, 1.0, 1.0)
        wall_bsdf.inputs['Roughness'].default_value = 0.0
        wall_bsdf.inputs['Transmission Weight'].default_value = glass
        wall_material.use_transparent_shadow = True
    wall = make_plane('Wall', wall_material, 3.0, size=1.0)
    wall.rotation_euler.y = -pi / 2
    wall.scale.x = 9.0
    wall.location.x = -0.3
    light = bpy.data.lights.new(kind, kind)
    obj = bpy.data.objects.new(kind, light)
    scene.collection.objects.link(obj)
    obj.location = (-3.0, 0.0, 3.0)
    obj.rotation_euler.y = -pi / 2
    light.energy = 3.0 if kind == 'SUN' else 400.0
    if kind == 'SUN':
        # EEVEE deliberately excludes suns from an infinite absorbing world medium.
        scene.world.node_tree.nodes.remove(scene.world.node_tree.nodes['Principled Volume'])
        bpy.ops.mesh.primitive_cube_add(size=7.0, location=(0.0, 0.0, 3.0))
        fog = bpy.data.materials.new('Bounded fog')
        bpy.context.object.data.materials.append(fog)
        tree = fog.node_tree
        tree.nodes.clear()
        volume = tree.nodes.new('ShaderNodeVolumePrincipled')
        volume.inputs['Density'].default_value = 0.15
        tree.links.new(volume.outputs['Volume'], tree.nodes.new('ShaderNodeOutputMaterial').inputs['Volume'])
        light.angle = 0.0
    elif kind == 'POINT':
        light.shadow_soft_size = 0.0

    label = f'{kind}-{method}-{hardware}'

    def probes(state):
        image = render(scene, directory, f'{label}-{state}')
        assert np.isfinite(image['Combined']['R']).all(), label
        return np.array([pixel(image, u=0.8, v=v)[0] for v in (0.5, 0.89)])

    ee.use_volumetric_shadows = False
    light.use_shadow = False
    clear = probes('clear')
    light.use_shadow = True
    blocked = probes('wall')
    ee.use_volumetric_shadows = True
    attenuated = probes('extinction')
    print('FOG', label, clear, blocked, attenuated, flush=True)
    assert clear.min() > 0.001, clear
    if glass:
        assert blocked[0] > clear[0] * 0.05, (clear, blocked)
    else:
        assert blocked[0] < clear[0] * 0.25, (clear, blocked)
    np.testing.assert_allclose(blocked[1], clear[1], rtol=0.08)
    assert 0 < attenuated[1] < blocked[1] * 0.9, (blocked, attenuated)


def test_transparent_fog(directory, mode, transparency=0.0, color_intensity=0.0, transparent_shadow=True):
    scene = fog_scene(0.15)
    ee = scene.eevee
    ee.volumetric_method = 'EEVEE'
    ee.volumetric_tile_size = '4'
    ee.use_volume_custom_range = True
    ee.volumetric_start = 0.1
    ee.volumetric_end = 6.0
    ee.use_volumetric_shadows = False
    ee.ray_tracing_options.use_hardware_shadows = True
    ee.hardware_raytracing_shadow_transparency = transparency
    ee.hardware_raytracing_shadow_color_intensity = color_intensity

    wall_material = bpy.data.materials.new(f'VolumeTransp_{mode}')
    wall_material.use_nodes = True
    wall_material.use_transparent_shadow = transparent_shadow
    tree = wall_material.node_tree
    bsdf = tree.nodes['Principled BSDF']
    surface_in = tree.nodes['Material Output'].inputs['Surface']

    if mode == 'linear_image_alpha':
        # Bottom half (v < 0.5, World Y < 0) transparent, top half opaque, using default Linear interpolation.
        img = bpy.data.images.new(f'VolAlpha_{mode}', width=8, height=8, alpha=True, float_buffer=True)
        texels = np.ones((8, 8, 4), dtype=np.float32)
        texels[:4, :, 3] = 0.0
        img.pixels.foreach_set(texels.ravel())
        img.update()
        img.pack()
        tex = tree.nodes.new('ShaderNodeTexImage')
        tex.image = img
        tex.interpolation = 'Linear'
        tree.links.new(tex.outputs['Alpha'], bsdf.inputs['Alpha'])
    elif mode == 'procedural_alpha':
        tc = tree.nodes.new('ShaderNodeTexCoord')
        sep = tree.nodes.new('ShaderNodeSeparateXYZ')
        gt = tree.nodes.new('ShaderNodeMath')
        gt.operation = 'GREATER_THAN'
        gt.inputs[1].default_value = 0.5
        tree.links.new(tc.outputs['UV'], sep.inputs[0])
        tree.links.new(sep.outputs['Y'], gt.inputs[0])
        tree.links.new(gt.outputs[0], bsdf.inputs['Alpha'])
    elif mode == 'transparent_bsdf':
        transp = tree.nodes.new('ShaderNodeBsdfTransparent')
        transp.inputs['Color'].default_value = (1.0, 0.25, 0.1, 1.0) if color_intensity > 0.0 else (1.0, 1.0, 1.0, 1.0)
        tree.links.new(transp.outputs[0], surface_in)
    elif mode == 'mixed_transparent':
        transp = tree.nodes.new('ShaderNodeBsdfTransparent')
        transp.inputs['Color'].default_value = (1.0, 1.0, 1.0, 1.0)
        diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
        mix = tree.nodes.new('ShaderNodeMixShader')
        mix.inputs[0].default_value = 0.5
        tree.links.new(transp.outputs[0], mix.inputs[1])
        tree.links.new(diffuse.outputs[0], mix.inputs[2])
        tree.links.new(mix.outputs[0], surface_in)
    elif mode == 'double_layer_cutout':
        tc = tree.nodes.new('ShaderNodeTexCoord')
        sep = tree.nodes.new('ShaderNodeSeparateXYZ')
        gt = tree.nodes.new('ShaderNodeMath')
        gt.operation = 'GREATER_THAN'
        gt.inputs[1].default_value = 0.5
        tree.links.new(tc.outputs['UV'], sep.inputs[0])
        tree.links.new(sep.outputs['Y'], gt.inputs[0])
        tree.links.new(gt.outputs[0], bsdf.inputs['Alpha'])
    elif mode == 'full_alpha_zero':
        bsdf.inputs['Alpha'].default_value = 0.0

    # Vertical plane aligned with X=-0.3: UV.x spans Z depth, UV.y spans screen v (World Y).
    wall = make_plane(f'Wall_{mode}', wall_material, 3.0, size=1.0)
    uv_layer = wall.data.uv_layers.new(name='UVMap')
    for loop_idx, uv in zip(range(4), ((0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0))):
        uv_layer.data[loop_idx].uv = uv
    wall.rotation_euler = (0.0, -pi / 2, 0.0)
    wall.scale = (9.0, 4.0, 1.0)
    wall.location = (-0.3, 0.0, 3.0)
    if mode == 'double_layer_cutout':
        wall2 = wall.copy()
        scene.collection.objects.link(wall2)
        wall2.location.x = -0.5

    light = bpy.data.lights.new(f'PT_{mode}', 'POINT')
    obj = bpy.data.objects.new(f'PT_{mode}', light)
    scene.collection.objects.link(obj)
    obj.location = (-3.0, 0.0, 3.0)
    light.energy = 400.0
    light.shadow_soft_size = 0.0

    def sample_rgb(state):
        image = render(scene, directory, f'transp-{mode}-{transparency}-{transparent_shadow}-{state}')
        assert np.isfinite(image['Combined']['R']).all(), mode
        # Bottom/center probe (v=0.5) is behind the lower transparent region; upper probe (v=0.72) is behind the top half.
        return (
            np.array(pixel(image, u=0.75, v=0.35)[:3]),
            np.array(pixel(image, u=0.75, v=0.65)[:3]),
        )

    light.use_shadow = False
    open_low, open_high = sample_rgb('open')
    light.use_shadow = True
    low, high = sample_rgb('shadow')
    print('TRANSP_FOG', mode, f't={transparency}', f'ts={transparent_shadow}',
          'open=', open_low, open_high, 'shadow=', low, high, flush=True)
    assert open_low[0] > 0.001 and open_high[0] > 0.001, (mode, open_low, open_high)
    if not transparent_shadow:
        assert low[0] < open_low[0] * 0.25 and high[0] < open_high[0] * 0.25, (mode, open_low, low, high)
    elif mode in ('linear_image_alpha', 'procedural_alpha', 'double_layer_cutout'):
        assert low[0] > open_low[0] * 0.75, (mode, open_low, low)
        assert high[0] < open_high[0] * 0.25, (mode, open_high, high)
    elif mode == 'transparent_bsdf':
        if color_intensity > 0.0:
            assert low[0] > open_low[0] * 0.75, (mode, open_low, low)
            assert low[0] > low[1] * 2.0 and low[1] > low[2] * 1.5, (mode, low)
        else:
            np.testing.assert_allclose(low[0], open_low[0], rtol=0.1)
    elif mode == 'mixed_transparent':
        assert 0.35 * open_low[0] < low[0] < 0.65 * open_low[0], (mode, open_low, low)
    elif mode == 'full_alpha_zero':
        np.testing.assert_allclose(low[0], open_low[0], rtol=0.1)


gpu.init()
if gpu.platform.backend_type_get() == 'VULKAN' and bpy.context.scene.eevee.is_hardware_raytracing_supported:
    with tempfile.TemporaryDirectory(dir=Path(bpy.app.tempdir)) as temp:
        test_fog(Path(temp), 'POINT', 'EEVEE', True)
        test_fog(Path(temp), 'SUN', 'HYBRID', True)
        test_fog(Path(temp), 'POINT', 'EEVEE', False)
        test_fog(Path(temp), 'AREA', 'EEVEE', True)
        test_fog(Path(temp), 'SPOT', 'HYBRID', True)
        test_fog(Path(temp), 'POINT', 'EEVEE', True, glass=0.8)
        test_transparent_fog(Path(temp), 'linear_image_alpha', transparency=0.0)
        test_transparent_fog(Path(temp), 'linear_image_alpha', transparency=1.0)
        test_transparent_fog(Path(temp), 'procedural_alpha', transparency=0.0)
        test_transparent_fog(Path(temp), 'transparent_bsdf', transparency=0.0)
        test_transparent_fog(Path(temp), 'transparent_bsdf', transparency=1.0, color_intensity=1.0)
        test_transparent_fog(Path(temp), 'mixed_transparent', transparency=0.0)
        test_transparent_fog(Path(temp), 'double_layer_cutout', transparency=0.0)
        test_transparent_fog(Path(temp), 'full_alpha_zero', transparency=0.0, transparent_shadow=False)
        test_transparent_fog(Path(temp), 'full_alpha_zero', transparency=0.0, transparent_shadow=True)
        test_surface(Path(temp))
    print('SCREEN_HWRT_VOLUME_OK', flush=True)
else:
    print('Skipping screen hardware shadows with volume: Vulkan ray queries are unavailable', flush=True)
