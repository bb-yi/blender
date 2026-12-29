# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify EEVEE Path Tracing Cycles-alignment switches and BSDF/shadow/terminator parity features."""

import math
from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np
from runner import sdk


def render_exr(scene, out_dir: Path, name: str) -> np.ndarray:
    path = out_dir / f'{name}.exr'
    if hasattr(scene.render.image_settings, 'media_type'):
        scene.render.image_settings.media_type = 'IMAGE'
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    img = bpy.data.images.load(str(path), check_existing=False)
    try:
        w, h = img.size[0], img.size[1]
        arr = np.empty(len(img.pixels), dtype=np.float32)
        img.pixels.foreach_get(arr)
        rgba = arr.reshape(h, w, 4)
        assert np.isfinite(rgba).all(), f'{name}: non-finite pixels detected'
        return rgba
    finally:
        bpy.data.images.remove(img)


def make_principled_mat(name: str, **inputs):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    bsdf = mat.node_tree.nodes['Principled BSDF']
    for k, v in inputs.items():
        if k in bsdf.inputs:
            bsdf.inputs[k].default_value = v
    return mat


def build_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 128
    scene.render.resolution_y = 96
    scene.render.resolution_percentage = 100

    cam_data = bpy.data.cameras.new('Cam')
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, -5.5, 1.8)
    cam.rotation_euler = (math.radians(75.0), 0.0, 0.0)
    scene.camera = cam

    world = bpy.data.worlds.new('World')
    world.use_nodes = True
    bg = world.node_tree.nodes['Background']
    bg.inputs['Color'].default_value = (0.08, 0.1, 0.14, 1.0)
    bg.inputs['Strength'].default_value = 1.0
    scene.world = world

    sun_data = bpy.data.lights.new('Sun', 'SUN')
    sun_data.energy = 4.0
    sun_data.angle = math.radians(2.0)
    sun_data.use_shadow = True
    sun = bpy.data.objects.new('Sun', sun_data)
    sun.rotation_euler = (math.radians(45.0), math.radians(15.0), math.radians(-20.0))
    scene.collection.objects.link(sun)

    # Diffuse floor receiving direct light + transparent tinted shadow.
    bpy.ops.mesh.primitive_plane_add(size=10.0, location=(0.0, 0.0, 0.0))
    floor = bpy.context.object
    floor.data.materials.append(make_principled_mat('Floor', **{'Base Color': (0.7, 0.7, 0.7, 1.0), 'Roughness': 0.8}))

    # 1) Coat + Sheen sphere.
    bpy.ops.mesh.primitive_uv_sphere_add(segments=16, ring_count=8, radius=0.65, location=(-1.5, 0.0, 0.65))
    coat_obj = bpy.context.object
    bpy.ops.object.shade_smooth()
    coat_obj.data.materials.append(
        make_principled_mat(
            'CoatSheen',
            **{
                'Base Color': (0.15, 0.25, 0.55, 1.0),
                'Roughness': 0.45,
                'Coat Weight': 1.0,
                'Coat Roughness': 0.04,
                'Coat IOR': 1.5,
                'Sheen Weight': 1.0,
                'Sheen Roughness': 0.35,
                'Sheen Tint': (0.95, 0.4, 0.5, 1.0),
            },
        )
    )

    # 2) Thin-Film Iridescence + Dispersion glass sphere.
    bpy.ops.mesh.primitive_uv_sphere_add(segments=24, ring_count=16, radius=0.65, location=(0.0, 0.0, 0.65))
    irid_obj = bpy.context.object
    bpy.ops.object.shade_smooth()
    irid_mat = make_principled_mat(
        'ThinFilmGlass',
        **{
            'Base Color': (0.9, 0.95, 1.0, 1.0),
            'Roughness': 0.05,
            'IOR': 1.52,
            'Transmission Weight': 1.0,
            'Transmission Dispersion Scale': 0.4,
            'Thin Film Thickness': 480.0,
            'Thin Film IOR': 1.38,
        },
    )
    irid_mat.use_transparent_shadow = True
    irid_obj.data.materials.append(irid_mat)

    # 3) Thin-Walled colored transmissive blocker casting tinted shadow.
    bpy.ops.mesh.primitive_plane_add(size=1.1, location=(1.5, 0.0, 0.9))
    thin_obj = bpy.context.object
    thin_obj.rotation_euler = (math.radians(65.0), 0.0, 0.0)
    thin_mat = make_principled_mat(
        'ThinWalled',
        **{
            'Base Color': (0.2, 0.9, 0.35, 1.0),
            'Roughness': 0.08,
            'Transmission Weight': 1.0,
            'Thin Wall': True,
        },
    )
    thin_mat.use_transparent_shadow = True
    thin_obj.data.materials.append(thin_mat)

    return scene


def test_base_color_alpha_isolation(out_dir: Path) -> None:
    """Base Color texture alpha must not leak into opacity when Alpha socket is unconnected."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 96
    scene.render.resolution_y = 96
    scene.render.resolution_percentage = 100
    scene.world = None

    cam_data = bpy.data.cameras.new('Cam')
    cam_data.type = 'ORTHO'
    cam_data.ortho_scale = 4.0
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, 0.0, 5.0)
    scene.camera = cam

    sun_data = bpy.data.lights.new('Sun', 'SUN')
    sun_data.energy = 3.0
    sun_data.angle = 0.0
    sun_data.use_shadow = True
    sun = bpy.data.objects.new('Sun', sun_data)
    scene.collection.objects.link(sun)

    bpy.ops.mesh.primitive_plane_add(size=8.0, location=(0.0, 0.0, 0.0))
    floor = bpy.context.object
    floor.data.materials.append(
        make_principled_mat('Floor', **{'Base Color': (0.8, 0.8, 0.8, 1.0), 'Roughness': 1.0})
    )

    # Blocker on the right half: RGBA base-color texture has alpha=0, Alpha socket unconnected=0.5.
    bpy.ops.mesh.primitive_plane_add(size=1.8, location=(1.0, 0.0, 1.0))
    blocker = bpy.context.object
    blocker.visible_camera = False
    mat = make_principled_mat('BaseColorAlphaZero', **{'Roughness': 1.0, 'Alpha': 0.5})
    mat.use_transparent_shadow = True
    mat.surface_render_method = 'BLENDED'
    nt = mat.node_tree
    bsdf = nt.nodes['Principled BSDF']
    tex = nt.nodes.new('ShaderNodeTexImage')
    img = bpy.data.images.new('ZeroAlphaBase', 4, 4, alpha=True, float_buffer=True)
    img.pixels[:] = [1.0, 1.0, 1.0, 0.0] * 16
    img.update()
    tex.image = img
    nt.links.new(tex.outputs['Color'], bsdf.inputs['Base Color'])
    blocker.data.materials.append(mat)

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.use_shadows = True
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 16
    eevee.taa_render_samples = 16
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_diffuse = False
    eevee.pathtracing_use_specular = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_res_scale_mode = '100'

    for method in ('PATH_TRACING', 'SCREEN'):
        eevee.ray_tracing_method = method
        eevee.ray_tracing_options.use_hardware_shadows = (method == 'SCREEN')
        rgba = render_exr(scene, out_dir, f'btex_alpha_iso_{method.lower()}')
        lit = float(rgba[48, 24, :3].mean())
        shad = float(rgba[48, 72, :3].mean())
        assert lit > 0.1, f'{method} lit pixel too dark: {lit}'
        ratio = shad / lit
        assert 0.35 <= ratio <= 0.65, (
            f'{method} btex.a leaked into alpha! expected ~0.5 transmission, got {ratio:.4f} '
            f'(lit={lit:.4f}, shad={shad:.4f})'
        )
        print(f'PT_BTEX_ALPHA_ISO_OK {method} ratio={ratio:.4f}', flush=True)


def test_light_falloff_muted_and_smooth(out_dir: Path) -> None:
    """Muted Light Falloff must revert to quadratic; negative Smooth must clamp to 0."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 64
    scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.world = None

    cam_data = bpy.data.cameras.new('Cam')
    cam_data.type = 'ORTHO'
    cam_data.ortho_scale = 2.0
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, 0.0, 6.0)
    scene.camera = cam

    bpy.ops.mesh.primitive_plane_add(size=8.0, location=(0.0, 0.0, 0.0))
    floor = bpy.context.object
    floor.data.materials.append(
        make_principled_mat('Floor', **{'Base Color': (0.8, 0.8, 0.8, 1.0), 'Roughness': 1.0})
    )

    ld = bpy.data.lights.new('PtFalloff', 'POINT')
    ld.energy = 1.0
    ld.shadow_soft_size = 0.0
    ld.use_nodes = True
    nt = ld.node_tree
    em = next(n for n in nt.nodes if n.type == 'EMISSION')
    falloff = nt.nodes.new('ShaderNodeLightFalloff')
    falloff.inputs['Strength'].default_value = 100.0
    falloff.inputs['Smooth'].default_value = -2.0
    nt.links.new(falloff.outputs['Constant'], em.inputs['Strength'])
    light = bpy.data.objects.new('PtFalloff', ld)
    scene.collection.objects.link(light)

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 8
    eevee.taa_render_samples = 8
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_diffuse = False
    eevee.pathtracing_use_specular = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_res_scale_mode = '100'

    def sample_at(dist: float, label: str) -> float:
        light.location = (0.0, 0.0, dist)
        rgba = render_exr(scene, out_dir, label)
        return float(rgba[32, 32, :3].mean())

    # Unmuted Constant with negative Smooth (must clamp to 0, no NaN/blow-up, constant across dist).
    falloff.mute = False
    falloff.inputs['Smooth'].default_value = -2.0
    c_neg2 = sample_at(2.0, 'falloff_const_neg_d2')
    c_neg4 = sample_at(4.0, 'falloff_const_neg_d4')
    falloff.inputs['Smooth'].default_value = 0.0
    c_zero2 = sample_at(2.0, 'falloff_const_zero_d2')
    ratio_const = c_neg4 / max(c_neg2, 1e-6)
    assert 0.85 <= ratio_const <= 1.15, (
        f'Unmuted Constant Light Falloff not constant: d2={c_neg2:.4f}, d4={c_neg4:.4f}, ratio={ratio_const:.4f}'
    )
    assert abs(c_neg2 - c_zero2) <= max(0.02 * c_zero2, 1e-4), (
        f'Negative Smooth not clamped to 0: neg={c_neg2:.4f}, zero={c_zero2:.4f}'
    )

    # Muted Constant must revert to quadratic falloff (1/d^2 -> ratio ~0.25) while keeping Strength=100.
    falloff.mute = True
    m2 = sample_at(2.0, 'falloff_muted_d2')
    m4 = sample_at(4.0, 'falloff_muted_d4')
    ratio_muted = m4 / max(m2, 1e-6)
    assert 0.15 <= ratio_muted <= 0.35, (
        f'Muted Light Falloff did not revert to quadratic: d2={m2:.4f}, d4={m4:.4f}, ratio={ratio_muted:.4f}'
    )
    assert m2 > 0.1, f'Muted Light Falloff lost Strength pass-through: d2={m2:.4f}'
    print(
        f'PT_LIGHT_FALLOFF_OK ratio_const={ratio_const:.4f} ratio_muted={ratio_muted:.4f} '
        f'neg2={c_neg2:.4f} zero2={c_zero2:.4f} muted2={m2:.4f}',
        flush=True,
    )


def test_offline_full_spec_depth(out_dir: Path) -> None:
    """Offline raw render bypasses the 2-bounce shortcut for rough low-F0 specular hits."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 48
    scene.render.resolution_y = 48
    scene.render.resolution_percentage = 100
    scene.world = None

    cam_data = bpy.data.cameras.new('Cam')
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, 0.0, 1.0)
    cam.rotation_euler = (0.0, 0.0, 0.0)
    scene.camera = cam

    # Primary plane: rough=0.55 (>0.45) and low dielectric F0=0.04 (<0.08).
    bpy.ops.mesh.primitive_plane_add(size=4.0, location=(0.0, 0.0, 0.0))
    primary = bpy.context.object
    primary.data.materials.append(
        make_principled_mat(
            'RoughLowF0',
            **{'Base Color': (0.0, 0.0, 0.0, 1.0), 'Roughness': 0.55, 'Specular IOR Level': 0.5},
        )
    )

    # Bounce 1: diffuse ceiling directly above primary (clear line of sight from primary).
    bpy.ops.mesh.primitive_plane_add(size=4.0, location=(0.0, 0.0, 2.0))
    wall_a = bpy.context.object
    wall_a.rotation_euler = (math.pi, 0.0, 0.0)
    wall_a.data.materials.append(
        make_principled_mat('WallA', **{'Base Color': (0.95, 0.95, 0.95, 1.0), 'Roughness': 1.0})
    )

    # Bounce 2: tall side diffuse wall on the right, visible from Wall A.
    bpy.ops.mesh.primitive_plane_add(size=5.0, location=(4.0, 0.0, 1.2))
    wall_b = bpy.context.object
    wall_b.rotation_euler = (0.0, -math.pi * 0.5, 0.0)
    wall_b.data.materials.append(
        make_principled_mat('WallB', **{'Base Color': (0.95, 0.95, 0.95, 1.0), 'Roughness': 1.0})
    )

    # Bright emitter at x=2.6, z=0.4 illuminating Wall B; shielded from x<2.1 so neither primary nor Wall A sees it directly.
    bpy.ops.mesh.primitive_plane_add(size=1.8, location=(2.6, 0.0, 0.4))
    emitter = bpy.context.object
    emitter.rotation_euler = (0.0, math.pi * 0.5, 0.0)
    em_mat = bpy.data.materials.new('BrightEmit')
    em_mat.use_nodes = True
    em_bsdf = em_mat.node_tree.nodes['Principled BSDF']
    em_bsdf.inputs['Base Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    em_bsdf.inputs['Emission Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    em_bsdf.inputs['Emission Strength'].default_value = 80.0
    emitter.data.materials.append(em_mat)
    emitter.visible_camera = False

    # Two-piece black baffle housing the emitter on its left (-X) and top (+Z) sides so only Wall B (x=4.0) sees it.
    bpy.ops.mesh.primitive_plane_add(size=3.0, location=(2.1, 0.0, 0.4))
    shield_left = bpy.context.object
    shield_left.rotation_euler = (0.0, math.pi * 0.5, 0.0)
    shield_left.data.materials.append(
        make_principled_mat('ShieldLeft', **{'Base Color': (0.0, 0.0, 0.0, 1.0), 'Roughness': 1.0})
    )
    bpy.ops.mesh.primitive_plane_add(size=2.0, location=(2.6, 0.0, 1.4))
    shield_top = bpy.context.object
    shield_top.scale = (0.6, 1.5, 1.0)
    shield_top.data.materials.append(
        make_principled_mat('ShieldTop', **{'Base Color': (0.0, 0.0, 0.0, 1.0), 'Roughness': 1.0})
    )

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_preset = 'CUSTOM'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 64
    eevee.taa_render_samples = 64
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_denoiser_backend = 'NONE'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_restir_gi = False
    eevee.pathtracing_use_diffuse = False
    eevee.pathtracing_use_specular = True
    eevee.pathtracing_res_scale_mode = '100'

    eevee.pathtracing_max_bounces = 2
    b2 = render_exr(scene, out_dir, 'full_spec_depth_b2')
    eevee.pathtracing_max_bounces = 6
    b6 = render_exr(scene, out_dir, 'full_spec_depth_b6')

    m2 = float(b2[..., :3].mean())
    m6 = float(b6[..., :3].mean())
    assert m6 > m2 + 1e-4, (
        f'Offline raw render did not bypass 2-bounce specular shortcut: b2={m2:.6f}, b6={m6:.6f}'
    )
    print(f'PT_FULL_SPEC_DEPTH_OK b2={m2:.6f} b6={m6:.6f}', flush=True)


def main() -> None:
    gpu.init()
    scene = build_scene()
    if gpu.platform.backend_type_get() != 'VULKAN' or not scene.eevee.is_hardware_raytracing_supported:
        raise RuntimeError('Vulkan hardware ray tracing is required for pt-cycles-alignment')

    eevee = scene.eevee
    # Verify Cycles-alignment RNA switch exists and produces a measurable difference.
    assert hasattr(eevee, 'use_pathtracing_cycles_alignment')

    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 8
    eevee.taa_render_samples = 8
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_max_bounces = 6

    out_dir = sdk.out_dir()
    eevee.use_pathtracing_cycles_alignment = True
    aligned = render_exr(scene, out_dir, 'aligned_auto')
    assert aligned[..., :3].max() > 0.2, f'Aligned render too dark: {aligned[..., :3].max()}'
    assert aligned[..., :3].std() > 0.05, f'Aligned render nearly flat: {aligned[..., :3].std()}'

    # Isolate use_pathtracing_cycles_alignment toggle so it cannot silently become a no-op.
    eevee.use_pathtracing_cycles_alignment = False
    unaligned = render_exr(scene, out_dir, 'unaligned_auto')
    diff = np.abs(aligned[..., :3] - unaligned[..., :3])
    mae_diff = float(diff.mean())
    max_diff = float(diff.max())
    assert mae_diff > 1e-4 or max_diff > 1e-3, (
        f'use_pathtracing_cycles_alignment toggle had no measurable effect: '
        f'mae={mae_diff:.6g}, max_abs_diff={max_diff:.6g}'
    )

    test_base_color_alpha_isolation(out_dir)
    test_light_falloff_muted_and_smooth(out_dir)
    test_offline_full_spec_depth(out_dir)

    print(
        'PT_CYCLES_ALIGNMENT_OK',
        f'aligned_mean={aligned[..., :3].mean():.4f}',
        f'unaligned_mean={unaligned[..., :3].mean():.4f}',
        f'mae_diff={mae_diff:.6f}',
        f'max_diff={max_diff:.6f}',
        flush=True,
    )


if __name__ == '__main__':
    main()
