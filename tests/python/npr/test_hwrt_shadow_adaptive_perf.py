# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify HWRT shadow surface mode & adaptive tint controls under SCREEN + HWRT shadows."""

import math
from pathlib import Path

import bpy
import gpu
import numpy as np
from runner import sdk


def build_shadow_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 128
    scene.render.resolution_y = 96
    scene.render.resolution_percentage = 100

    cam_data = bpy.data.cameras.new('Cam')
    cam_data.type = 'ORTHO'
    cam_data.ortho_scale = 6.0
    cam = bpy.data.objects.new('Cam', cam_data)
    cam.location = (0.0, 0.0, 6.0)
    scene.collection.objects.link(cam)
    scene.camera = cam

    world = bpy.data.worlds.new('World')
    world.use_nodes = True
    world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0.0
    scene.world = world

    # Diffuse receiver at Z=0.
    bpy.ops.mesh.primitive_plane_add(size=8.0, location=(0.0, 0.0, 0.0))
    recv = bpy.context.object
    rmat = bpy.data.materials.new('Receiver')
    rmat.use_nodes = True
    rbsdf = rmat.node_tree.nodes['Principled BSDF']
    rbsdf.inputs['Base Color'].default_value = (0.8, 0.8, 0.8, 1.0)
    rbsdf.inputs['Roughness'].default_value = 1.0
    recv.data.materials.append(rmat)

    # Left opaque blocker (X=-1.5) casting dark shadow.
    bpy.ops.mesh.primitive_plane_add(size=1.2, location=(-1.5, 0.0, 1.2))
    op_obj = bpy.context.object
    op_obj.visible_camera = False
    omat = bpy.data.materials.new('OpaqueBlocker')
    omat.use_nodes = True
    omat.node_tree.nodes['Principled BSDF'].inputs['Base Color'].default_value = (0.1, 0.1, 0.1, 1.0)
    op_obj.data.materials.append(omat)

    # Right colored transparent blocker stack (X=+1.5) casting tinted shadow.
    tmat = bpy.data.materials.new('RedTransparent')
    tmat.use_nodes = True
    tmat.use_transparent_shadow = True
    tmat.surface_render_method = 'DITHERED'
    tmat.node_tree.nodes.clear()
    tout = tmat.node_tree.nodes.new('ShaderNodeOutputMaterial')
    transp = tmat.node_tree.nodes.new('ShaderNodeBsdfTransparent')
    transp.inputs['Color'].default_value = (0.95, 0.15, 0.1, 1.0)
    tmat.node_tree.links.new(transp.outputs['BSDF'], tout.inputs['Surface'])
    for idx in range(3):
        bpy.ops.mesh.primitive_plane_add(size=1.2, location=(1.5, 0.0, 1.0 + idx * 0.15))
        layer = bpy.context.object
        layer.visible_camera = False
        layer.data.materials.append(tmat)

    light_data = bpy.data.lights.new('AreaLight', 'AREA')
    light_data.energy = 180.0
    light_data.size = 0.6
    light_data.use_shadow = True
    light = bpy.data.objects.new('AreaLight', light_data)
    light.location = (0.0, 0.0, 3.5)
    scene.collection.objects.link(light)
    return scene


def render_rgba(scene, out_dir: Path, tag: str) -> np.ndarray:
    path = out_dir / f'{tag}.exr'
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
        assert np.isfinite(rgba).all(), f'{tag}: non-finite pixels'
        return rgba
    finally:
        bpy.data.images.remove(img)


def main() -> None:
    gpu.init()
    scene = build_shadow_scene()
    if gpu.platform.backend_type_get() != 'VULKAN' or not scene.eevee.is_hardware_raytracing_supported:
        raise RuntimeError('Vulkan hardware ray tracing is required for hwrt-shadow-adaptive-perf')

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'SCREEN'
    eevee.use_shadows = True
    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.hardware_raytracing_shadow_samples = 2
    eevee.hardware_raytracing_shadow_transparency = 1.0
    eevee.hardware_raytracing_shadow_color_intensity = 1.0
    eevee.taa_render_samples = 8

    out_dir = sdk.out_dir()
    rgba = render_rgba(scene, out_dir, 'hwrt_full_quality')
    h, w, _ = rgba.shape
    opaque_patch = rgba[h // 2 - 4:h // 2 + 4, w // 4 - 4:w // 4 + 4, :3].mean(axis=(0, 1))
    open_patch = rgba[h // 2 - 4:h // 2 + 4, w // 2 - 4:w // 2 + 4, :3].mean(axis=(0, 1))
    tinted_patch = rgba[h // 2 - 4:h // 2 + 4, (3 * w) // 4 - 4:(3 * w) // 4 + 4, :3].mean(axis=(0, 1))
    assert open_patch[0] > 0.1, open_patch
    assert opaque_patch[0] < open_patch[0] * 0.25, (opaque_patch, open_patch)
    assert tinted_patch[0] > tinted_patch[2] * 2.0, tinted_patch

    print('HWRT_SHADOW_ADAPTIVE_PERF_OK', flush=True)


if __name__ == '__main__':
    main()
