# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify Milestone M3 EEVEE Path Tracing features on Vulkan:
1a. Real OpenVDB OB_VOLUME (Smoke-only R16F atlas + source cache reuse + volume
    shadow onto diffuse floor under NONE and DLSS_RR).
1b. Overlapping multi-volume (smoke OB_VOLUME + procedural fire/emission OB_MESH
    RGBA16F path).
1c. Camera and specular reflection segments through an absorbing slab.
2a. Random-Walk SSS on Principled BSDF (backlit thin slab glow + toggle OFF dark).
2b. Standalone ShaderNodeSubsurfaceScattering (RANDOM_WALK and RANDOM_WALK_LEGACY)
    visible both directly and in a secondary-bounce mirror reflection.
"""

import os
from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np


def parse_output_dir():
    if '--' in sys.argv:
        args = sys.argv[sys.argv.index('--') + 1:]
        if '--output-dir' in args:
            idx = args.index('--output-dir')
            if idx + 1 < len(args):
                out = Path(args[idx + 1])
                out.mkdir(parents=True, exist_ok=True)
                return out
    env = os.environ.get('BLENDER_TEST_OUTPUT_DIR')
    if env:
        out = Path(env)
        out.mkdir(parents=True, exist_ok=True)
        return out
    return Path(tempfile.mkdtemp(prefix='pt_m3_verify_'))


def load_exr_rgba(path, expected_w=None, expected_h=None):
    img = bpy.data.images.load(str(path), check_existing=False)
    try:
        w, h = img.size[0], img.size[1]
        if expected_w is not None:
            assert w == expected_w and h == expected_h, f'Expected {expected_w}x{expected_h}, got {w}x{h}'
        arr = np.array(img.pixels[:], dtype=np.float32).reshape(h, w, 4)
        assert np.all(np.isfinite(arr)), f'Non-finite pixels in {path}'
        return arr
    finally:
        bpy.data.images.remove(img)


def render_single_exr(scene, path):
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=False) == {'FINISHED'}
    bpy.data.images['Render Result'].save_render(str(path), scene=scene)
    return load_exr_rgba(path, scene.render.resolution_x, scene.render.resolution_y)


def base_scene(w=192, h=192, samples=8, denoiser='NONE', denoise=False):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = w
    scene.render.resolution_y = h
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'

    world = bpy.data.worlds.new('World')
    world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0.0
    scene.world = world

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_denoiser_backend = denoiser
    eevee.pathtracing_use_denoise = denoise
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = True
    eevee.pathtracing_use_sss = True
    eevee.pathtracing_volume_mode = 'SPARSE_LPV'
    eevee.pathtracing_debug_view = 'COMPOSITE'
    eevee.taa_render_samples = samples
    return scene, eevee


def make_principled_mat(name, color, roughness=0.7, metallic=0.0):
    mat = bpy.data.materials.new(name)
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (*color, 1.0)
    bsdf.inputs['Roughness'].default_value = roughness
    bsdf.inputs['Metallic'].default_value = metallic
    return mat


def make_volume_mat(name, color=(0.9, 0.9, 0.9), density=2.5, anisotropy=0.3):
    mat = bpy.data.materials.new(name)
    nt = mat.node_tree
    nt.nodes.clear()
    out = nt.nodes.new('ShaderNodeOutputMaterial')
    vol = nt.nodes.new('ShaderNodeVolumePrincipled')
    vol.inputs['Color'].default_value = (*color, 1.0)
    vol.inputs['Density'].default_value = density
    vol.inputs['Anisotropy'].default_value = anisotropy
    nt.links.new(vol.outputs['Volume'], out.inputs['Volume'])
    return mat, vol


def make_vdb_sphere_volume(name, location=(0.0, 0.0, 0.0), radius=1.0, density=3.0, voxel_amount=32, mat=None):
    vol_data = bpy.data.volumes.new(name + 'Data')
    vol_obj = bpy.data.objects.new(name, vol_data)
    vol_obj.location = location
    bpy.context.scene.collection.objects.link(vol_obj)

    mod = vol_obj.modifiers.new('MeshToVol', 'NODES')
    ng = bpy.data.node_groups.new(name + 'GN', 'GeometryNodeTree')
    mod.node_group = ng
    ng.interface.new_socket(name='Geometry', in_out='OUTPUT', socket_type='NodeSocketGeometry')
    sph = ng.nodes.new('GeometryNodeMeshUVSphere')
    sph.inputs['Segments'].default_value = 32
    sph.inputs['Rings'].default_value = 16
    sph.inputs['Radius'].default_value = radius
    m2v = ng.nodes.new('GeometryNodeMeshToVolume')
    if hasattr(m2v, 'resolution_mode'):
        m2v.resolution_mode = 'VOXEL_AMOUNT'
    elif 'Resolution Mode' in m2v.inputs:
        rm = m2v.inputs['Resolution Mode']
        if rm.default_value not in ('Amount', 'VOXEL_AMOUNT'):
            rm.default_value = 'Amount'
    m2v.inputs['Voxel Amount'].default_value = float(voxel_amount)
    m2v.inputs['Density'].default_value = density
    out = ng.nodes.new('NodeGroupOutput')
    ng.links.new(sph.outputs['Mesh'], m2v.inputs['Mesh'])
    if mat is not None:
        setmat = ng.nodes.new('GeometryNodeSetMaterial')
        setmat.inputs['Material'].default_value = mat
        ng.links.new(m2v.outputs['Volume'], setmat.inputs['Geometry'])
        ng.links.new(setmat.outputs['Geometry'], out.inputs['Geometry'])
        vol_obj.data.materials.append(mat)
    else:
        ng.links.new(m2v.outputs['Volume'], out.inputs['Geometry'])
    return vol_obj


def test_1a_vdb_smoke_and_cache(out_dir):
    print('\n=== TEST 1a: OpenVDB OB_VOLUME (R16F Smoke, Shadow, Cache Reuse) ===', flush=True)
    for denoiser, denoise in (('NONE', False), ('DLSS_RR', True)):
        scene, _ = base_scene(192, 192, samples=8, denoiser=denoiser, denoise=denoise)
        bpy.ops.object.camera_add(location=(0.0, -5.8, 0.3), rotation=(np.radians(87.0), 0.0, 0.0))
        scene.camera = bpy.context.object

        # Sun angled along +X, -Z so shadow falls onto floor right of center (+X).
        bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 6.0), rotation=(0.0, np.radians(-35.0), 0.0))
        bpy.context.object.data.energy = 6.0
        bpy.context.object.data.angle = 0.0

        bpy.ops.mesh.primitive_plane_add(size=18.0, location=(0.0, 0.0, -1.6))
        bpy.context.object.data.materials.append(make_principled_mat('Floor', (0.85, 0.85, 0.85), roughness=0.9))

        mat, vol_node = make_volume_mat('SmokeMat', (0.9, 0.9, 0.9), density=2.5, anisotropy=0.3)
        make_vdb_sphere_volume('SmokeSphere', location=(-0.5, 0.0, 0.0), radius=1.0, density=3.0, voxel_amount=32, mat=mat)

        rgba = render_single_exr(scene, out_dir / f'vdb_smoke_{denoiser}.exr')
        rgb = rgba[:, :, :3]
        lum = rgb.mean(axis=2)
        # Smoke sphere is slightly left of center (~x=60..92, y=82..114).
        vol_center_lum = float(lum[82:114, 62:94].mean())
        # Dark sky background near top corners.
        bg_lum = float(lum[170:188, 10:28].mean())
        # Floor lit far left (unoccluded) vs shadow region under/right of sphere (y=28..58).
        floor_lit_lum = float(lum[28:52, 145:175].mean())
        floor_shadow_min = float(lum[20:60, 70:135].min())
        print(f'  VDB_SMOKE {denoiser:7s}: vol_lum={vol_center_lum:.4f} bg_lum={bg_lum:.4f} '
              f'floor_lit={floor_lit_lum:.4f} floor_shadow_min={floor_shadow_min:.4f}', flush=True)
        assert vol_center_lum > 0.05, f'{denoiser}: VDB smoke too dark ({vol_center_lum:.4f})'
        assert bg_lum < 0.02, f'{denoiser}: background not dark ({bg_lum:.4f})'
        assert floor_lit_lum > 0.05, f'{denoiser}: lit floor too dark ({floor_lit_lum:.4f})'
        assert floor_shadow_min < floor_lit_lum * 0.90, (
            f'{denoiser}: volume shadow missing on floor ({floor_shadow_min:.4f} vs {floor_lit_lum:.4f})'
        )

        if denoiser == 'NONE':
            # Re-render changing only material Color -> hits vdb_source_cache_ zero-reextract + ind_dirty.
            vol_node.inputs['Color'].default_value = (0.2, 0.95, 0.2, 1.0)
            mat.node_tree.update_tag()
            rgba_g = render_single_exr(scene, out_dir / 'vdb_smoke_green_cache.exr')
            g_roi = rgba_g[82:114, 62:94, :3].mean(axis=(0, 1))
            print(f'  VDB_CACHE_REUSE green_rgb={g_roi}', flush=True)
            assert g_roi[1] > g_roi[0] * 1.5 and g_roi[1] > 0.05, f'Green scatter cache reuse failed: {g_roi}'


def test_1b_overlapping_multivolume(out_dir):
    print('\n=== TEST 1b: Overlapping Multi-Volume (OB_VOLUME + Procedural Fire/Emission) ===', flush=True)
    scene, _ = base_scene(192, 192, samples=8, denoiser='NONE', denoise=False)
    bpy.ops.object.camera_add(location=(0.0, -5.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(0.0, -2.0, 5.0), rotation=(np.radians(25.0), 0.0, 0.0))
    bpy.context.object.data.energy = 4.0

    # Front smoke OB_VOLUME sphere.
    smoke_mat, _ = make_volume_mat('FrontSmoke', (0.2, 0.5, 1.0), density=2.0, anisotropy=0.2)
    make_vdb_sphere_volume('OverlapSmoke', location=(-0.35, -0.3, 0.0), radius=1.0, density=2.5, voxel_amount=24, mat=smoke_mat)

    # Overlapping procedural OB_MESH volume with noise-driven density + emission/blackbody (RGBA16F path).
    bpy.ops.mesh.primitive_cube_add(size=1.8, location=(0.35, 0.2, 0.0))
    fire_cube = bpy.context.object
    fire_mat = bpy.data.materials.new('ProcFireMat')
    nt = fire_mat.node_tree
    nt.nodes.clear()
    out = nt.nodes.new('ShaderNodeOutputMaterial')
    vol = nt.nodes.new('ShaderNodeVolumePrincipled')
    noise = nt.nodes.new('ShaderNodeTexNoise')
    noise.inputs['Scale'].default_value = 3.0
    noise.inputs['Detail'].default_value = 2.0
    vol.inputs['Color'].default_value = (0.9, 0.5, 0.2, 1.0)
    vol.inputs['Emission Color'].default_value = (1.0, 0.35, 0.05, 1.0)
    vol.inputs['Blackbody Intensity'].default_value = 0.5
    nt.links.new(noise.outputs['Fac'], vol.inputs['Density'])
    nt.links.new(noise.outputs['Fac'], vol.inputs['Emission Strength'])
    nt.links.new(vol.outputs['Volume'], out.inputs['Volume'])
    fire_cube.data.materials.append(fire_mat)

    rgba = render_single_exr(scene, out_dir / 'vdb_multivol_overlap.exr')
    center_rgb = rgba[76:116, 76:116, :3].mean(axis=(0, 1))
    center_lum = float(center_rgb.mean())
    print(f'  MULTI_VOL_OVERLAP center_rgb={center_rgb} lum={center_lum:.4f}', flush=True)
    assert center_lum > 0.05, f'Overlapping multi-volume too dark: {center_rgb}'


def test_1c_mirror_absorption(out_dir):
    scene, ee = base_scene(64, 64, samples=4)
    ee.pathtracing_preset = 'CUSTOM'
    ee.pathtracing_max_bounces = 2
    ee.pathtracing_use_neeat = False
    ee.pathtracing_use_volume = True
    ee.pathtracing_volume_mode = 'LEGACY_BOX'
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 2

    # Red crosses the medium once from the mirror, green twice from behind the camera.
    for z, color in ((0, (1, 0, 0)), (6, (0, 1, 0))):
        bpy.ops.mesh.primitive_plane_add(size=8, location=(0, 0, z), rotation=(np.pi if z else 0, 0, 0))
        mat = make_principled_mat('Mirror' if not z else 'Card', (1, 1, 1), 0, 1)
        bpy.context.object.data.materials.append(mat)
        bsdf = mat.node_tree.nodes['Principled BSDF']
        bsdf.inputs['Emission Color'].default_value = (*color, 1)
        bsdf.inputs['Emission Strength'].default_value = 1

    bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, 2))
    bpy.context.object.scale = (4, 4, 1)
    mat = bpy.data.materials.new('Absorber')
    bpy.context.object.data.materials.append(mat)
    tree = mat.node_tree
    tree.nodes.clear()
    output = tree.nodes.new('ShaderNodeOutputMaterial')
    absorption = tree.nodes.new('ShaderNodeVolumeAbsorption')
    absorption.inputs['Density'].default_value = 0.45
    absorption.inputs['Color'].default_value = (0, 0, 0, 1)
    tree.links.new(absorption.outputs[0], output.inputs['Volume'])
    for psr in (False, True):
        ee.pathtracing_use_psr = psr
        image = render_single_exr(scene, out_dir / f'mirror_absorption_{psr}.exr')
        value = image[16:48, 16:48, :3].mean(axis=(0, 1))
        print(f'  MIRROR_ABSORPTION psr={psr} rgb={value}', flush=True)
        np.testing.assert_allclose(value, (np.exp(-0.45), np.exp(-0.9), 0), atol=0.025)


def build_sss_slab_scene(denoiser='NONE', denoise=False, use_sss=True, with_mirror=False, mirror_rough=0.0):
    scene, eevee = base_scene(192, 192, samples=16, denoiser=denoiser, denoise=denoise)
    eevee.pathtracing_use_sss = use_sss

    bpy.ops.object.camera_add(location=(0.0, -3.5, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object

    # Strong rear Point light behind the closed thin slab (zero direct light hits front face).
    bpy.ops.object.light_add(type='POINT', location=(-0.75 if with_mirror else 0.0, 1.2, 0.0))
    pt = bpy.context.object
    pt.data.energy = 1500.0
    pt.data.shadow_soft_size = 0.1

    bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0.0, 0.0, 0.0))
    slab = bpy.context.object
    slab.scale = (1.5, 0.12, 1.5)
    bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)

    if with_mirror:
        # Move slab slightly left and place a vertical 100% mirror angled right so camera sees both.
        slab.location = (-0.75, 0.0, 0.0)
        bpy.ops.mesh.primitive_plane_add(size=2.6, location=(1.15, -0.35, 0.0), rotation=(np.pi / 2, 0.0, np.radians(-57.5)))
        mirror = bpy.context.object
        mirror.data.materials.append(make_principled_mat('Mirror', (1.0, 1.0, 1.0), roughness=mirror_rough, metallic=1.0))

    return scene, eevee, slab


def test_2a_sss_principled(out_dir):
    print('\n=== TEST 2a: Random-Walk SSS (Principled BSDF, Backlit Slab & Toggle) ===', flush=True)
    r_on_none = 0.0
    for denoiser, denoise in (('NONE', False), ('DLSS_RR', True)):
        scene, _, slab = build_sss_slab_scene(denoiser=denoiser, denoise=denoise, use_sss=True)
        mat = bpy.data.materials.new('PrincipledSSS')
        bsdf = mat.node_tree.nodes['Principled BSDF']
        bsdf.inputs['Base Color'].default_value = (0.9, 0.8, 0.75, 1.0)
        bsdf.inputs['Roughness'].default_value = 0.5
        bsdf.inputs['Subsurface Weight'].default_value = 1.0
        bsdf.inputs['Subsurface Scale'].default_value = 0.25
        bsdf.inputs['Subsurface Radius'].default_value = (1.0, 0.15, 0.05)
        bsdf.inputs['Subsurface Anisotropy'].default_value = 0.2
        slab.data.materials.append(mat)

        rgba = render_single_exr(scene, out_dir / f'sss_principled_{denoiser}.exr')
        c = rgba[80:112, 80:112, :3].mean(axis=(0, 1))
        print(f'  SSS_PRINCIPLED {denoiser:7s}: center_rgb={c}', flush=True)
        assert c[0] > 0.03, f'{denoiser}: expected backlit red glow > 0.03, got {c}'
        assert c[0] > c[1] * 1.5 and c[0] > c[2] * 2.0, f'{denoiser}: expected warm red SSS scatter, got {c}'
        if denoiser == 'NONE':
            r_on_none = float(c[0])

    # Toggle OFF must kill subsurface transport completely.
    scene, _, slab = build_sss_slab_scene(denoiser='NONE', denoise=False, use_sss=False)
    mat = bpy.data.materials.new('PrincipledSSSOff')
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (0.9, 0.8, 0.75, 1.0)
    bsdf.inputs['Roughness'].default_value = 0.5
    bsdf.inputs['Subsurface Weight'].default_value = 1.0
    bsdf.inputs['Subsurface Scale'].default_value = 0.25
    bsdf.inputs['Subsurface Radius'].default_value = (1.0, 0.15, 0.05)
    bsdf.inputs['Subsurface Anisotropy'].default_value = 0.2
    slab.data.materials.append(mat)
    rgba_off = render_single_exr(scene, out_dir / 'sss_principled_OFF.exr')
    c_off = rgba_off[80:112, 80:112, :3].mean(axis=(0, 1))
    print(f'  SSS_TOGGLE_OFF center_rgb={c_off} (on/off R ratio={r_on_none / max(float(c_off[0]), 1e-6):.1f}x)', flush=True)
    assert c_off[0] < 0.005, f'Expected dark front face with SSS OFF, got {c_off}'
    assert r_on_none > float(c_off[0]) * 5.0, f'SSS ON/OFF contrast too low: {r_on_none} vs {c_off[0]}'


def test_sss_sun(out_dir):
    # A partially scattering slab has random exit points even for a hard sun.
    scene, eevee, slab = build_sss_slab_scene()
    sun = next(obj for obj in scene.objects if obj.type == 'LIGHT')
    sun.data.type = 'SUN'
    sun.rotation_euler.x = -np.pi / 2
    sun.data.energy = 6.67
    sun.data.angle = 0
    eevee.pathtracing_use_restir_gi = False
    eevee.pathtracing_max_bounces = 2
    mat = make_principled_mat('Skin', (0.65, 0.25, 0.16))
    slab.data.materials.append(mat)
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.subsurface_method = 'RANDOM_WALK'
    bsdf.inputs['Subsurface Weight'].default_value = 0.67
    bsdf.inputs['Subsurface Scale'].default_value = 0.12
    bsdf.inputs['Subsurface Radius'].default_value = (0.87, 0.407, 0.223)

    def sunlight(backend):
        eevee.pathtracing_denoiser_backend = backend
        eevee.pathtracing_use_denoise = backend != 'NONE'
        red = render_single_exr(scene, out_dir / f'sss_sun_{backend}.exr')[64:128, 64:128, 0]
        energy = red.mean()
        noise = np.abs(np.diff(red, axis=0)).mean()
        print('PT_SSS_SUN', backend, energy, noise, flush=True)
        return energy, noise

    raw, raw_noise = sunlight('NONE')
    combined, combined_noise = sunlight('NRD_SH')
    assert raw > 0.1 and raw_noise > 0
    np.testing.assert_allclose(combined, raw, rtol=0.25)
    assert combined_noise / combined < 0.7 * raw_noise / raw


def test_2b_sss_standalone_node_and_mirror(out_dir):
    print('\n=== TEST 2b: Standalone ShaderNodeSubsurfaceScattering + Mirror Reflection ===', flush=True)
    cases = (
        ('RANDOM_WALK', 0.0, 'psr'),
        ('RANDOM_WALK', 0.08, 'glossy_b1'),
        ('RANDOM_WALK_LEGACY', 0.0, 'psr'),
    )
    for method, mirror_r, tag in cases:
        scene, _, slab = build_sss_slab_scene(
            denoiser='NONE', denoise=False, use_sss=True, with_mirror=True, mirror_rough=mirror_r
        )
        # Re-aim camera slightly to center slab+mirror nicely.
        scene.camera.location = (0.15, -4.2, 0.0)
        mat = bpy.data.materials.new(f'StandaloneSSS_{method}_{tag}')
        nt = mat.node_tree
        nt.nodes.clear()
        out = nt.nodes.new('ShaderNodeOutputMaterial')
        sss = nt.nodes.new('ShaderNodeSubsurfaceScattering')
        sss.falloff = method
        sss.inputs['Color'].default_value = (0.9, 0.8, 0.75, 1.0)
        sss.inputs['Scale'].default_value = 0.25 if method == 'RANDOM_WALK' else 0.6
        sss.inputs['Radius'].default_value = (1.0, 0.15, 0.05)
        sss.inputs['Anisotropy'].default_value = 0.2
        nt.links.new(sss.outputs['BSSRDF'], out.inputs['Surface'])
        slab.data.materials.append(mat)

        rgba = render_single_exr(scene, out_dir / f'sss_node_{method}_{tag}.exr')
        rgb = rgba[:, :, :3]
        # Direct slab occupies left half (x=25..85), mirror reflection of slab front face occupies x=156..174.
        left_roi = rgb[64:128, 25:85]
        right_roi = rgb[56:136, 156:174]
        left_red = float(np.percentile(left_roi[:, :, 0], 90))
        left_blue = float(np.percentile(left_roi[:, :, 2], 90))
        right_red = float(np.percentile(right_roi[:, :, 0], 90))
        right_blue = float(np.percentile(right_roi[:, :, 2], 90))
        print(f'  SSS_NODE {method:18s} ({tag:9s}): direct_p90(R={left_red:.4f}, B={left_blue:.4f}) '
              f'mirror_p90(R={right_red:.4f}, B={right_blue:.4f})', flush=True)
        assert left_red > 0.02 and left_red > left_blue * 1.8, (
            f'{method} ({tag}): direct slab SSS missing (R={left_red:.4f}, B={left_blue:.4f})'
        )
        assert right_red > 0.02 and right_red > right_blue * 1.8, (
            f'{method} ({tag}): mirror secondary-bounce SSS missing (R={right_red:.4f}, B={right_blue:.4f})'
        )


def test_3_volume_sss_nonfinite_and_degenerate_guards(out_dir):
    print('\n=== TEST 3: Volume & SSS Non-Finite / Extreme Coord Guards ===', flush=True)

    # 3a. Procedural volume with non-finite emission/blackbody/temperature/anisotropy.
    scene, _ = base_scene(128, 128, samples=2, denoiser='NONE', denoise=False)
    bpy.ops.object.camera_add(location=(0.0, -4.5, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(0.0, -2.0, 4.0))
    bpy.context.object.data.energy = 2.0
    bpy.ops.mesh.primitive_cube_add(size=1.8, location=(0.0, 0.0, 0.0))
    vol_cube = bpy.context.object
    vol_mat, vol_node = make_volume_mat('NonFiniteVol', color=(0.8, 0.8, 0.8), density=1.5, anisotropy=0.0)
    # RNA stores +Inf as finite FLT_MAX. Its HDR emission can saturate the FP16 output.
    vol_node.inputs['Emission Strength'].default_value = float('inf')
    vol_node.inputs['Blackbody Intensity'].default_value = float('nan')
    vol_node.inputs['Temperature'].default_value = float('inf')
    vol_node.inputs['Anisotropy'].default_value = float('nan')
    noise = vol_mat.node_tree.nodes.new('ShaderNodeTexNoise')
    vol_mat.node_tree.links.new(noise.outputs['Fac'], vol_node.inputs['Density'])
    vol_cube.data.materials.append(vol_mat)
    rgba_3a = render_single_exr(scene, out_dir / 'guard_vol_nonfinite.exr')
    print(f'  GUARD_VOL_NONFINITE mean={float(rgba_3a[:, :, :3].mean()):.4f}', flush=True)
    assert np.all(np.isfinite(rgba_3a))

    # A NaN does reach the shader. Compare against zero emission with otherwise valid inputs.
    vol_node.inputs['Blackbody Intensity'].default_value = 0.0
    vol_node.inputs['Temperature'].default_value = 1000.0
    vol_node.inputs['Anisotropy'].default_value = 0.0
    vol_node.inputs['Emission Strength'].default_value = 0.0
    dark = render_single_exr(scene, out_dir / 'guard_vol_no_emission.exr')
    vol_node.inputs['Emission Strength'].default_value = float('nan')
    nan_emission = render_single_exr(scene, out_dir / 'guard_vol_nan_emission.exr')
    np.testing.assert_allclose(nan_emission, dark, atol=1e-4, rtol=0.0)

    # 3b. Extreme-coordinate mesh volume (exceeding kMaxMeshVolumeCoord) must be skipped safely.
    scene, eevee = base_scene(128, 128, samples=2, denoiser='NONE', denoise=False)
    bpy.ops.object.camera_add(location=(0.0, -4.5, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(0.0, -2.0, 4.0), rotation=(np.pi / 2, 0.0, 0.0))
    bpy.context.object.data.energy = 2.0
    bpy.ops.mesh.primitive_plane_add(size=6.0, location=(0.0, 2.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    bpy.context.object.data.materials.append(make_principled_mat('ValidWall', (0.7, 0.7, 0.7)))

    wall = render_single_exr(scene, out_dir / 'guard_vol_wall.exr')[:, :, :3]
    assert float(wall.mean()) > 0.1, 'Control wall must face the sun'
    ext_mesh = bpy.data.meshes.new('ExtremeVolMesh')
    ext_mesh.from_pydata([(0.0, 0.0, 0.0), (1e9, 0.0, 0.0), (0.0, 1e9, 0.0), (0.0, 0.0, 1e9)], [],
                         [(0, 1, 2), (0, 1, 3), (0, 2, 3), (1, 2, 3)])
    ext_mesh.update()
    ext_obj = bpy.data.objects.new('ExtremeVolObj', ext_mesh)
    scene.collection.objects.link(ext_obj)
    ext_mat, _ = make_volume_mat('ExtremeVolMat', density=1.0)
    ext_obj.data.materials.append(ext_mat)
    for mode in ('SPARSE_LPV', 'LEGACY_BOX'):
        eevee.pathtracing_volume_mode = mode
        result = render_single_exr(scene, out_dir / f'guard_vol_extreme_coords_{mode}.exr')[:, :, :3]
        mae = float(np.abs(result - wall).mean())
        print(f'  GUARD_VOL_EXTREME_COORDS {mode} mean={float(result.mean()):.4f} MAE={mae:.6f}', flush=True)
        assert mae < 1e-4, f'{mode} invalid volume still affects the wall (MAE={mae:.6f})'

    # Rejecting bad bounds must still allow the homogeneous fallback for a valid box.
    bpy.data.objects.remove(ext_obj, do_unlink=True)
    eevee.pathtracing_volume_mode = 'SPARSE_LPV'
    bpy.ops.mesh.primitive_cube_add(size=1.8)
    bpy.context.object.data.materials.append(ext_mat)
    valid = render_single_exr(scene, out_dir / 'guard_vol_valid_box.exr')[:, :, :3]
    assert float(np.abs(valid - wall).mean()) > 0.01, 'Valid box did not affect the wall'

    # A second procedural volume enables the shared raster froxel pass. Keep the world bounds
    # of the test box fixed while taking its local coordinates outside the supported range.
    box = bpy.context.object
    box.hide_render = True
    bpy.ops.mesh.primitive_cube_add(size=1.8, location=(-0.6, 0.0, 0.0))
    proc, companion = make_volume_mat('ProceduralCompanion')
    noise = proc.node_tree.nodes.new('ShaderNodeTexNoise')
    proc.node_tree.links.new(noise.outputs['Fac'], companion.inputs['Density'])
    bpy.context.object.data.materials.append(proc)
    reference = render_single_exr(scene, out_dir / 'guard_vol_companion.exr')[:, :, :3]
    assert float(np.abs(reference - wall).mean()) > 0.01, 'Missing procedural volume'

    box.hide_render = False
    for vertex in box.data.vertices:
        vertex.co.x *= 2 ** 25
    box.scale.x = 2 ** -25
    box.data.update()
    mixed = render_single_exr(scene, out_dir / 'guard_vol_mixed.exr')[:, :, :3]
    mixed_mae = float(np.abs(mixed - reference).mean())
    print(f'  GUARD_VOL_MIXED MAE={mixed_mae:.6f}', flush=True)
    assert mixed_mae < 1e-4, 'Rejected mesh leaked into shared volume textures'

    for vertex in box.data.vertices:
        vertex.co.x *= 2 ** -25
    box.scale.x = 1.0
    box.data.update()
    restored = render_single_exr(scene, out_dir / 'guard_vol_restored.exr')[:, :, :3]
    assert float(np.abs(restored - reference).mean()) > 0.01, 'Repaired box was still rejected'

    # 3c. Backlit Principled BSDF with extreme/+Inf SSS radius and NaN anisotropy.
    scene, _, slab = build_sss_slab_scene(denoiser='NONE', denoise=False, use_sss=True)
    mat = bpy.data.materials.new('ExtremeSSS')
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (0.9, 0.8, 0.75, 1.0)
    bsdf.inputs['Subsurface Weight'].default_value = 1.0
    bsdf.inputs['Subsurface Scale'].default_value = 1e6
    bsdf.inputs['Subsurface Radius'].default_value = (float('inf'), 1e9, 0.1)
    bsdf.inputs['Subsurface Anisotropy'].default_value = float('nan')
    slab.data.materials.append(mat)
    rgba_3c = render_single_exr(scene, out_dir / 'guard_sss_extreme.exr')
    print(f'  GUARD_SSS_EXTREME mean={float(rgba_3c[:, :, :3].mean()):.4f}', flush=True)
    assert np.all(np.isfinite(rgba_3c))


def main():
    out_dir = parse_output_dir()
    print(f'M3 Verification output dir: {out_dir}', flush=True)
    test_1a_vdb_smoke_and_cache(out_dir)
    test_1b_overlapping_multivolume(out_dir)
    test_1c_mirror_absorption(out_dir)
    test_2a_sss_principled(out_dir)
    test_sss_sun(out_dir)
    test_2b_sss_standalone_node_and_mirror(out_dir)
    test_3_volume_sss_nonfinite_and_degenerate_guards(out_dir)
    print('\nPT_M3_VERIFY_OK', flush=True)


if __name__ == '__main__':
    main()
