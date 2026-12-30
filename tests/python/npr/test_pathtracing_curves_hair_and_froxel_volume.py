# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify OBJ_CURVES Principled Hair + UV packing, GPU froxel procedural volume, and shared PT_SURFACE instancing."""

from pathlib import Path
import sys
import tempfile
import time

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_pathtracing_m2_sequence_shadow_catcher import load_exr_rgba


def _configure_pt(scene, size=96, samples=4):
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = size
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.render.film_transparent = False
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'
    scene.world = bpy.data.worlds.new('BlackWorld')
    scene.world.use_nodes = True
    bg = scene.world.node_tree.nodes.get('Background')
    if bg:
        bg.inputs['Color'].default_value = (0.1, 0.1, 0.1, 1.0)
        bg.inputs['Strength'].default_value = 0.2
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.taa_render_samples = samples
    eevee.taa_samples = samples


def _render_np(scene, path):
    scene.render.filepath = str(path)
    t0 = time.perf_counter()
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    dt = time.perf_counter() - t0
    img = bpy.data.images.load(str(path), check_existing=False)
    arr = np.asarray(img.pixels[:], dtype=np.float32).reshape(img.size[1], img.size[0], 4)
    bpy.data.images.remove(img)
    assert np.isfinite(arr).all(), 'Non-finite pixels rendered'
    return arr, dt


def test_curves_hair_and_uv(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=64, samples=4)
    bpy.ops.object.camera_add(location=(0.0, -3.5, 0.5), rotation=(np.pi * 0.5, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(2.0, -2.0, 4.0), rotation=(0.6, 0.3, 0.4))
    sun = bpy.context.object.data
    sun.energy = 3.0

    # Create a small hair patch of OBJ_CURVES with per-curve surface_uv_coordinate.
    curves = bpy.data.curves.new('HairTest', type='CURVES') if False else bpy.data.hair_curves.new('HairTest')
    num_curves = 64
    pts_per = 4
    curves.add_curves([pts_per] * num_curves)
    pos = np.zeros((num_curves * pts_per, 3), dtype=np.float32)
    rad = np.full(num_curves * pts_per, 0.04, dtype=np.float32)
    uv_attr = curves.attributes.new('surface_uv_coordinate', 'FLOAT_VECTOR', 'CURVE')
    uvs = np.zeros((num_curves, 3), dtype=np.float32)
    for ci in range(num_curves):
        gx = (ci % 8) / 7.0
        gz = (ci // 8) / 7.0
        x0 = (gx - 0.5) * 1.4
        z0 = (gz - 0.5) * 1.4 + 0.5
        uvs[ci] = (gx, gz, 0.0)
        for pi in range(pts_per):
            idx = ci * pts_per + pi
            pos[idx] = (x0 + pi * 0.03, pi * 0.12, z0 - pi * 0.06)
    curves.attributes['position'].data.foreach_set('vector', pos.ravel())
    rad_attr = curves.attributes.get('radius') or curves.attributes.new('radius', 'FLOAT', 'POINT')
    rad_attr.data.foreach_set('value', rad)
    uv_attr.data.foreach_set('vector', uvs.ravel())
    obj = bpy.data.objects.new('HairObj', curves)
    scene.collection.objects.link(obj)

    mat = bpy.data.materials.new('HairMat')
    mat.use_nodes = True
    tree = mat.node_tree
    tree.nodes.clear()
    out = tree.nodes.new('ShaderNodeOutputMaterial')
    hair = tree.nodes.new('ShaderNodeBsdfHairPrincipled')
    hair.parametrization = 'COLOR'
    tex = tree.nodes.new('ShaderNodeTexImage')
    img = bpy.data.images.new('HairUV', 8, 8, alpha=True, float_buffer=True)
    img.pixels[:] = ([0.1, 0.9, 0.2, 1.0] * 64)
    img.update()
    tex.image = img
    attr = tree.nodes.new('ShaderNodeAttribute')
    attr.attribute_name = 'surface_uv_coordinate'
    tree.links.new(attr.outputs['Vector'], tex.inputs['Vector'])
    tree.links.new(tex.outputs['Color'], hair.inputs['Color'])
    tree.links.new(hair.outputs[0], out.inputs['Surface'])
    obj.data.materials.append(mat)

    arr1, dt1 = _render_np(scene, directory / 'hair1.exr')
    arr2, dt2 = _render_np(scene, directory / 'hair2.exr')
    center = arr1[16:48, 16:48, :3].mean(axis=(0, 1))
    print('PT_CURVES_HAIR', center, f'dt1={dt1:.2f}s dt2={dt2:.2f}s', flush=True)
    assert center.max() > 0.01, f'Hair rendered completely black: {center}'
    assert np.allclose(arr1, arr2, atol=0.05), 'Second render diverged (BLAS cache issue)'

    # With only the sun, compare both combined NRD and split components temporal history
    # against an unfiltered raw baseline. Both must reduce frame-to-frame variation without
    # adding or losing energy.
    scene.world = None
    sun.angle = 0.45
    scene.frame_start, scene.frame_end = 1, 7
    eevee = scene.eevee
    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_denoiser_backend = 'NRD_SH'
    eevee.pathtracing_seq_enable = True
    eevee.pathtracing_seq_mode = 'FAST_AI'
    eevee.pathtracing_seq_samples = 4
    eevee.pathtracing_max_bounces = 1

    def sunlight(label, split=False, direct=True, denoise=True):
        scene.view_layers[0].use_pass_diffuse_direct = split
        eevee.pathtracing_use_direct = direct
        eevee.pathtracing_use_denoise = denoise
        scene.render.filepath = str(directory / f'{label}_####')
        assert bpy.ops.render.render(animation=True) == {'FINISHED'}
        if denoise:
            assert eevee.pathtracing_active_denoiser_backend.startswith('NRD')
        frames = np.stack([load_exr_rgba(directory / f'{label}_{i:04d}.exr')
                           for i in range(scene.frame_start + 1, scene.frame_end + 1)])
        signal = frames[:, 8:-8, 8:-8, :3]
        rgb = signal.mean(axis=(0, 1, 2))
        delta = np.abs(np.diff(signal, axis=0)).mean()
        print('PT_HAIR_SUN', label, rgb, delta, flush=True)
        return rgb, delta

    combined, filtered_delta = sunlight('combined')
    split, split_delta = sunlight('split', split=True)
    raw, raw_delta = sunlight('raw', denoise=False)
    indirect, _ = sunlight('no_direct', direct=False)
    assert split.mean() > 0 and indirect.mean() < split.mean() * 0.05
    np.testing.assert_allclose(combined, split, rtol=0.15)
    np.testing.assert_allclose(combined, raw, rtol=0.15)
    assert filtered_delta / combined.mean() < 0.9 * raw_delta / raw.mean()
    assert split_delta / split.mean() < 0.9 * raw_delta / raw.mean()


def test_strand_anisotropy(directory):
    # A bank of straight, parallel fibers. A narrow TT lobe concentrates a backlit
    # highlight around the plane perpendicular to the tangent. A rough one spreads it.
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=96, samples=8)
    scene.render.hair_type = 'STRIP'
    scene.eevee.pathtracing_max_bounces = 1
    scene.eevee.use_pathtracing_cycles_alignment = True
    scene.world = None
    bpy.ops.object.camera_add(location=(0, -2, 0), rotation=(np.pi / 2, 0, 0))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 1
    bpy.ops.object.light_add(type='SUN')
    sun = bpy.context.object
    sun.data.energy = 2
    sun.data.angle = 0
    curves = bpy.data.hair_curves.new('Straight')
    curves.add_curves([4] * 16)
    points = np.array([((i - 7.5) / 16, 0, z) for i in range(16) for z in (-0.8, -0.4, 0.4, 0.8)], 'f')
    curves.attributes['position'].data.foreach_set('vector', points.ravel())
    radius = curves.attributes.get('radius') or curves.attributes.new('radius', 'FLOAT', 'POINT')
    radius.data.foreach_set('value', np.full(len(points), 0.023, dtype=np.float32))
    strands = bpy.data.objects.new('Bristles', curves)
    scene.collection.objects.link(strands)
    mat = bpy.data.materials.new('Bristles')
    curves.materials.append(mat)
    tree = mat.node_tree
    hair = tree.nodes.new('ShaderNodeBsdfHairPrincipled')
    hair.model = 'CHIANG'
    hair.parametrization = 'MELANIN'
    hair.inputs['Melanin'].default_value = 0.136
    hair.inputs['Radial Roughness'].default_value = 0.3
    hair.inputs['Random Roughness'].default_value = 0
    tree.links.new(hair.outputs[0], tree.nodes['Material Output'].inputs['Surface'])

    def highlight(elevation, roughness):
        sun.rotation_euler.x = np.radians(elevation - 90)
        hair.inputs['Roughness'].default_value = roughness
        image, _ = _render_np(scene, directory / f'bristle_{elevation}_{roughness}.exr')
        mean = image[12:84, 12:84, :3].mean()
        print('PT_BRISTLE', elevation, roughness, mean, flush=True)
        return mean

    assert highlight(0, 0.2) > 1.5 * highlight(0, 0.5) > 0
    assert highlight(30, 0.5) > 1.5 * highlight(30, 0.2)

    # Move the fibers behind the camera. At normal incidence the smooth and hard
    # Chiang hemisphere weights coincide. The hair mix must not become diffuse roughness.
    from test_pathtracing_surface import plane
    scene.camera.location = (0, 0, 4)
    scene.camera.rotation_euler = (0, 0, 0)
    strands.location.z = 6
    strands.rotation_euler.x = -np.pi / 2
    _, mirror = plane('Mirror', 0, 4)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Roughness'].default_value = 0
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)
    scene.eevee.pathtracing_use_psr = False
    scene.eevee.pathtracing_max_bounces = 2
    sun.rotation_euler.x = 0
    sun.data.energy = np.pi
    sun.data.specular_factor = 0
    sun.data.use_shadow = False
    hair.parametrization = 'COLOR'
    hair.inputs['Color'].default_value = (0.02, 0.02, 0.02, 1)
    hair.inputs['IOR'].default_value = 1.5
    hair.inputs['Radial Roughness'].default_value = 0.1
    reflected = []
    for aligned in (False, True):
        scene.eevee.use_pathtracing_cycles_alignment = aligned
        image, _ = _render_np(scene, directory / f'hair_mirror_{aligned}.exr')
        reflected.append(image[12:84, 12:84, :3].mean())
    print('PT_SECONDARY_HAIR', reflected, flush=True)
    assert min(reflected) > 0.03
    np.testing.assert_allclose(reflected[0], reflected[1], rtol=0.025, atol=0.001)


def test_gpu_froxel_procedural_volume(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=96, samples=4)
    scene.eevee.pathtracing_volume_mode = 'SPARSE_LPV'
    scene.eevee.volumetric_tile_size = '8'
    scene.eevee.volumetric_samples = 32
    bpy.ops.object.camera_add(location=(0.0, -8.0, 0.0), rotation=(np.pi * 0.5, 0.0, 0.0))
    scene.camera = bpy.context.object

    bpy.ops.mesh.primitive_cube_add(size=12.0, location=(0.0, 0.0, 0.0))
    vol = bpy.context.object
    mat = bpy.data.materials.new('ProcMist')
    mat.use_nodes = True
    tree = mat.node_tree
    tree.nodes.clear()
    out = tree.nodes.new('ShaderNodeOutputMaterial')
    add = tree.nodes.new('ShaderNodeAddShader')
    emis = tree.nodes.new('ShaderNodeEmission')
    emis.inputs['Color'].default_value = (0.2, 0.4, 0.8, 1.0)
    abs_n = tree.nodes.new('ShaderNodeVolumeAbsorption')
    abs_n.inputs['Color'].default_value = (0.8, 0.8, 0.8, 1.0)
    noise = tree.nodes.new('ShaderNodeTexNoise')
    noise.inputs['Scale'].default_value = 0.5
    ramp = tree.nodes.new('ShaderNodeValToRGB')
    ramp.color_ramp.elements[0].position = 0.2
    ramp.color_ramp.elements[0].color = (0.0, 0.0, 0.0, 1.0)
    ramp.color_ramp.elements[1].position = 0.8
    ramp.color_ramp.elements[1].color = (0.15, 0.15, 0.15, 1.0)
    tree.links.new(noise.outputs['Fac'], ramp.inputs['Fac'])
    tree.links.new(ramp.outputs['Color'], emis.inputs['Strength'])
    tree.links.new(ramp.outputs['Color'], abs_n.inputs['Density'])
    tree.links.new(emis.outputs[0], add.inputs[0])
    tree.links.new(abs_n.outputs[0], add.inputs[1])
    tree.links.new(add.outputs[0], out.inputs['Volume'])
    vol.data.materials.append(mat)

    arr, dt1 = _render_np(scene, directory / 'froxel_mist.exr')
    arr2, dt2 = _render_np(scene, directory / 'froxel_mist_warm.exr')
    mean_rgb = arr[:, :, :3].mean(axis=(0, 1))
    print('PT_FROXEL_VOLUME', mean_rgb, f'dt1={dt1:.2f}s dt2={dt2:.2f}s', flush=True)
    assert dt1 < 120.0, f'Procedural volume initial render too slow (CPU fallback?): {dt1:.2f}s'
    assert dt2 < 10.0, f'Procedural volume steady-state render too slow: {dt2:.2f}s'
    assert mean_rgb.max() > 0.02 and mean_rgb.max() < 5.0, f'Unexpected mist radiance: {mean_rgb}'
    assert mean_rgb[2] > mean_rgb[0], f'Blue mist emission tint lost: {mean_rgb}'
    assert np.allclose(arr, arr2, atol=0.1), 'Warm froxel render diverged unexpectedly'


def test_volume_emission_integral(directory):
    """The emission integral approaches the ray length as extinction tends to zero."""
    from test_pathtracing_surface import plane

    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=64, samples=4)
    scene.world = None
    eevee = scene.eevee
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 4
    eevee.pathtracing_use_volume = True
    eevee.pathtracing_volume_mode = 'LEGACY_BOX'
    eevee.pathtracing_volume_steps = 4
    eevee.pathtracing_max_bounces = 1
    bpy.ops.object.camera_add(location=(0, 0, 5))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 2
    _, black = plane('Backing', 0, 4)
    black.inputs['Base Color'].default_value = (0, 0, 0, 1)
    black.inputs['Specular IOR Level'].default_value = 0
    black.inputs['Roughness'].default_value = 1

    bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, 2.5))
    box = bpy.context.object
    box.scale = (4, 4, 2)
    material = bpy.data.materials.new('Emitting medium')
    box.data.materials.append(material)
    results, expected = [], []
    for domain in ('box', 'world'):
        if domain == 'world':
            box.hide_render = True
            scene.world = bpy.data.worlds.new('Emitting world')
        tree = material.node_tree if domain == 'box' else scene.world.node_tree
        tree.nodes.clear()
        output = tree.nodes.new('ShaderNodeOutputMaterial' if domain == 'box' else 'ShaderNodeOutputWorld')
        emission = tree.nodes.new('ShaderNodeEmission')
        emission.inputs['Color'].default_value = (0.1, 0.1, 0.1, 1)
        # Compare exact zero, near zero and unit extinction in the same pixel.
        absorption = tree.nodes.new('ShaderNodeVolumeAbsorption')
        absorption.inputs['Density'].default_value = 1
        absorption.inputs['Color'].default_value = (1, 0.999999, 0, 1)
        add = tree.nodes.new('ShaderNodeAddShader')
        tree.links.new(emission.outputs[0], add.inputs[0])
        tree.links.new(absorption.outputs[0], add.inputs[1])
        distance = 2 if domain == 'box' else 5 - scene.camera.data.clip_start
        for name, node in (('colored', add), ('pure', emission)):
            tree.links.new(node.outputs[0], output.inputs['Volume'])
            image, _ = _render_np(scene, directory / f'volume_{domain}_{name}.exr')
            results.append(image[16:48, 16:48, :3].mean(axis=(0, 1)))
            blue = -np.expm1(-distance) if name == 'colored' else distance
            expected.append(np.array([distance, distance, blue]) * 0.1)
            print('PT_VOLUME_EMISSION', domain, name, results[-1], expected[-1], flush=True)
    np.testing.assert_allclose(results, expected, atol=0.015)

    # Reuse the emitter as a thin procedural medium. The full optical depth in all
    # channels is below 1e-6 even though only the first channel has zero extinction.
    scene.world = None
    box.hide_render = False
    box.scale.z = 0.008
    eevee.pathtracing_volume_mode = 'SPARSE_LPV'
    eevee.volumetric_tile_size = '2'
    eevee.volumetric_samples = 64
    tree = material.node_tree
    nodes = {node.bl_idname: node for node in tree.nodes}
    emission = nodes['ShaderNodeEmission']
    absorption = nodes['ShaderNodeVolumeAbsorption']
    emission.inputs['Color'].default_value = (1, 1, 1, 1)
    emission.inputs['Strength'].default_value = 10
    absorption.inputs['Color'].default_value = (1, 0, 0.5, 1)
    noise = tree.nodes.new('ShaderNodeTexNoise')
    noise.inputs['Scale'].default_value = 0
    density = tree.nodes.new('ShaderNodeMath')
    density.operation = 'MULTIPLY'
    density.inputs[1].default_value = 2 ** -13
    tree.links.new(noise.outputs['Fac'], density.inputs[0])
    tree.links.new(density.outputs[0], absorption.inputs['Density'])
    tree.links.new(nodes['ShaderNodeAddShader'].outputs[0], nodes['ShaderNodeOutputMaterial'].inputs['Volume'])
    image, _ = _render_np(scene, directory / 'froxel_thin.exr')
    rgb = image[16:48, 16:48, :3].mean(axis=(0, 1))
    print('PT_FROXEL_THIN', rgb, flush=True)
    assert rgb[0] > 0.02, rgb
    np.testing.assert_allclose(rgb, rgb[0], rtol=0.01, atol=0.0001)


def _mesh_emitter(x, color, strength):
    bpy.ops.mesh.primitive_plane_add(size=2.0, location=(x, 0, 0), rotation=(0, -np.pi * .5, 0))
    emitter = bpy.context.object
    light = bpy.data.materials.new('Mesh light')
    light.pt_emission_mode = 'PHYSICAL'
    bsdf = light.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Emission Color'].default_value = (*color, 1.0)
    bsdf.inputs['Emission Strength'].default_value = strength
    emitter.data.materials.append(light)
    return emitter, bsdf


def test_volume_mesh_light(directory):
    """An off-camera emissive mesh is the only light in a thin procedural mist."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=96, samples=16)
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0.0
    scene.eevee.use_pathtracing_cycles_alignment = True
    scene.eevee.pathtracing_use_neeat = True
    bpy.ops.object.camera_add(location=(0.0, -4.0, 0.0), rotation=(np.pi * 0.5, 0.0, 0.0))
    scene.camera = bpy.context.object

    bpy.ops.mesh.primitive_cube_add(size=2.0)
    mist = bpy.context.object
    mist.scale.y = 0.04
    mat = bpy.data.materials.new('Scattering mist')
    tree = mat.node_tree
    tree.nodes.clear()
    out = tree.nodes.new('ShaderNodeOutputMaterial')
    scatter = tree.nodes.new('ShaderNodeVolumeScatter')
    noise = tree.nodes.new('ShaderNodeTexNoise')
    density = tree.nodes.new('ShaderNodeMath')
    density.operation = 'MULTIPLY'
    density.inputs[1].default_value = 16.0
    tree.links.new(noise.outputs['Fac'], density.inputs[0])
    tree.links.new(density.outputs[0], scatter.inputs['Density'])
    tree.links.new(scatter.outputs[0], out.inputs['Volume'])
    mist.data.materials.append(mat)

    emitter, _ = _mesh_emitter(2, (.1, .3, 1), 30)

    lit, _ = _render_np(scene, directory / 'volume_mesh_light.exr')
    emitter.visible_diffuse = False
    emitter.visible_glossy = False
    volume_only, _ = _render_np(scene, directory / 'volume_mesh_only.exr')
    emitter.visible_diffuse = True
    emitter.visible_glossy = True
    emitter.visible_volume_scatter = False
    dark, _ = _render_np(scene, directory / 'volume_mesh_hidden.exr')
    rgb = lit[36:60, 36:60, :3].mean(axis=(0, 1))
    hidden = dark[36:60, 36:60, :3].mean(axis=(0, 1))
    isolated = volume_only[36:60, 36:60, :3].mean(axis=(0, 1))
    print('PT_VOLUME_MESH_LIGHT', rgb, 'volume only', isolated, 'hidden', hidden, flush=True)
    assert rgb[2] > 0.05 and rgb[2] > 3.0 * rgb[0], f'Missing mesh-lit scattering: {rgb}'
    np.testing.assert_allclose(isolated, rgb, rtol=0.05, atol=0.005)
    assert hidden.max() < 0.005, f'Mesh ignored volume visibility: {hidden}'


def test_volume_light_transmittance(directory):
    """Switching shadows on with no blockers must not attenuate the medium twice."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=64, samples=8)
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    ee = scene.eevee
    ee.use_shadows = True
    ee.use_pathtracing_cycles_alignment = True
    ee.pathtracing_volume_mode = 'LEGACY_BOX'
    ee.pathtracing_volume_steps = 4
    bpy.ops.object.camera_add(location=(0, -4, 0), rotation=(np.pi * .5, 0, 0))
    scene.camera = bpy.context.object

    bpy.ops.mesh.primitive_cube_add(size=2)
    medium = bpy.data.materials.new('Uniform mist')
    tree = medium.node_tree
    tree.nodes.clear()
    output = tree.nodes.new('ShaderNodeOutputMaterial')
    mist = tree.nodes.new('ShaderNodeVolumeScatter')
    mist.inputs['Density'].default_value = .8
    mist.inputs['Color'].default_value = (1, 1, 1, 1)
    tree.links.new(mist.outputs[0], output.inputs['Volume'])
    bpy.context.object.data.materials.append(medium)

    # Keep a real surface behind the mist, outside all shadow segments.
    bpy.ops.mesh.primitive_plane_add(size=16, location=(0, 2, 0), rotation=(np.pi * .5, 0, 0))
    black = bpy.data.materials.new('Black backdrop')
    tree = black.node_tree
    node = tree.nodes.new('ShaderNodeEmission')
    node.inputs['Strength'].default_value = 0
    tree.links.new(node.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    bpy.context.object.data.materials.append(black)

    lights = []
    # One local light is enumerated in Reference. Five use reservoir sampling.
    for preset, count in [('CUSTOM', 1), ('REFERENCE', 1), ('REFERENCE', 5)]:
        ee.pathtracing_preset = preset
        while len(lights) < count:
            bpy.ops.object.light_add(type='POINT', location=(2, 0, 0))
            lights.append(bpy.context.object.data)
        means = []
        for shadow in (False, True):
            for lamp in lights:
                lamp.energy = 160 / count
                lamp.shadow_soft_size = .01
                lamp.use_shadow = shadow
            path = directory / f'volume_{preset}_{count}_{shadow}.exr'
            image, _ = _render_np(scene, path)
            means.append(float(image[24:40, 24:40, :3].mean()))
        print('PT_VOLUME_SHADOW', preset, count, means, flush=True)
        assert means[0] > .001, 'Missing unshadowed volume lighting'
        np.testing.assert_allclose(means[1], means[0], rtol=.04)


def test_vdb_mesh_light(directory):
    """Sparse VDB scattering must receive the same textured emitters as a homogeneous box."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from test_pathtracing_m3_volume_sss import base_scene, make_vdb_sphere_volume, make_volume_mat

    scene, ee = base_scene(64, 64, samples=16)
    ee.pathtracing_preset = 'REFERENCE'
    ee.pathtracing_volume_steps = 4
    ee.use_shadows = True
    ee.use_pathtracing_cycles_alignment = True
    bpy.ops.object.camera_add(location=(0, -4, 0), rotation=(np.pi * .5, 0, 0))
    scene.camera = bpy.context.object
    medium, _ = make_volume_mat('Neutral mist', (1, 1, 1), density=.7, anisotropy=0)
    make_vdb_sphere_volume('Mist', radius=1, density=1, voxel_amount=32, mat=medium)
    emitter, bsdf = _mesh_emitter(2.5, (.1, .4, 1), 8)
    emitter.visible_camera = emitter.visible_diffuse = emitter.visible_glossy = False
    emitter.visible_volume_scatter = False

    def sample(name):
        image, _ = _render_np(scene, directory / f'vdb_emitter_{name}.exr')
        rgb = image[24:40, 24:40, :3].mean(axis=(0, 1))
        print('PT_VDB_MESH_LIGHT', name, rgb, flush=True)
        return rgb

    # A point-light control distinguishes missing geometry from missing mesh sampling.
    bpy.ops.object.light_add(type='POINT', location=(2.5, 0, 0))
    point = bpy.context.object
    point.data.energy = 180
    point.data.use_shadow = False
    assert sample('point').min() > .001, 'No VDB scattering from point light'
    point.hide_render = True
    assert sample('hidden').max() < .003, 'Volume visibility ignored'
    emitter.visible_volume_scatter = True
    rgb = sample('mesh')
    assert rgb[2] > .01 and rgb[2] > 3 * rgb[0], f'Missing mesh-lit VDB scattering: {rgb}'
    bsdf.inputs['Emission Strength'].default_value = 16
    np.testing.assert_allclose(sample('double'), 2 * rgb, rtol=.10, atol=.001)

    image = bpy.data.images.new('Linear RGB', width=4, height=4, float_buffer=True)
    image.pixels.foreach_set(np.tile(np.array([.5, .25, .125, 1], np.float32), 16))
    image.update()
    tree = emitter.active_material.node_tree
    texture = tree.nodes.new('ShaderNodeTexImage')
    texture.image = image
    texture.interpolation = 'Closest'
    tree.links.new(texture.outputs['Color'], bsdf.inputs['Emission Color'])
    np.testing.assert_allclose(sample('texture'), rgb[2] * np.array([1, .5, .25]), rtol=.13, atol=.002)

    bpy.ops.mesh.primitive_plane_add(size=6, location=(1.4, 0, 0), rotation=(0, -np.pi * .5, 0))
    blocker = bpy.context.object
    blocker.visible_camera = False
    blocker.visible_shadow = True
    blocker.data.materials.append(bpy.data.materials.new('Opaque blocker'))
    assert sample('blocked').max() < .003, 'Mesh light leaked through an opaque blocker'


def test_shared_pt_surface_instances(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=64, samples=2)
    bpy.ops.object.camera_add(location=(0.0, -10.0, 2.0), rotation=(np.pi * 0.45, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(0.0, -2.0, 6.0))
    bpy.context.object.data.energy = 2.0

    bpy.ops.mesh.primitive_plane_add(size=1.0, location=(0.0, 0.0, 0.0))
    base = bpy.context.object
    mat = bpy.data.materials.new('SharedProc')
    mat.use_nodes = True
    tree = mat.node_tree
    bsdf = tree.nodes['Principled BSDF']
    coord = tree.nodes.new('ShaderNodeTexCoord')
    noise = tree.nodes.new('ShaderNodeTexNoise')
    tree.links.new(coord.outputs['UV'], noise.inputs['Vector'])
    tree.links.new(noise.outputs['Color'], bsdf.inputs['Base Color'])
    base.data.materials.append(mat)
    for i in range(48):
        dup = base.copy()
        dup.location = ((i % 8) - 3.5, (i // 8) - 2.5, 0.0)
        scene.collection.objects.link(dup)

    arr, dt = _render_np(scene, directory / 'shared_inst.exr')
    print('PT_SHARED_SURFACE_INSTANCES', arr[:, :, :3].mean(axis=(0, 1)), f'dt={dt:.2f}s', flush=True)
    assert arr[:, :, :3].mean() > 0.01


def main():
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        test_curves_hair_and_uv(d)
        test_strand_anisotropy(d)
        test_gpu_froxel_procedural_volume(d)
        test_volume_emission_integral(d)
        test_volume_mesh_light(d)
        test_volume_light_transmittance(d)
        test_vdb_mesh_light(d)
        test_shared_pt_surface_instances(d)
    print('PT_CURVES_HAIR_AND_FROXEL_VOLUME_OK', flush=True)


if __name__ == '__main__':
    main()
