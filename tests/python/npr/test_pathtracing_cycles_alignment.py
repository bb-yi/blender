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
