# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Helper script for vulkan-compile-cache-perf: compile multiple procedural/NPR materials and render."""

from pathlib import Path
import time

import bpy
import gpu
import numpy as np
from runner import sdk


def main() -> None:
    gpu.init()
    assert gpu.platform.backend_type_get() == 'VULKAN'

    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 96
    scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.eevee.taa_render_samples = 2
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = 'SCREEN'
    if scene.eevee.is_hardware_raytracing_supported:
        scene.eevee.ray_tracing_options.use_hardware_shadows = True

    cam_data = bpy.data.cameras.new('Cam')
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, -6.0, 2.0)
    cam.rotation_euler = (1.25, 0.0, 0.0)
    scene.camera = cam

    bpy.ops.object.light_add(type='SUN', location=(2.0, -2.0, 4.0))

    # Build 12 distinct procedural/NPR materials to exercise shaderc + PSO caching.
    for i in range(12):
        bpy.ops.mesh.primitive_uv_sphere_add(segments=12, ring_count=8, radius=0.35, location=((i - 5.5) * 0.8, 0.0, 0.0))
        obj = bpy.context.object
        mat = bpy.data.materials.new(f'CompileCacheMat_{i:02d}')
        mat.use_nodes = True
        nt = mat.node_tree
        bsdf = nt.nodes['Principled BSDF']
        noise = nt.nodes.new('ShaderNodeTexNoise')
        noise.inputs['Scale'].default_value = 3.0 + i * 0.7
        ramp = nt.nodes.new('ShaderNodeValToRGB')
        ramp.color_ramp.elements[1].color = ((i % 3) * 0.35 + 0.2, ((i + 1) % 3) * 0.35 + 0.2, 0.7, 1.0)
        nt.links.new(noise.outputs['Fac'], ramp.inputs['Fac'])
        nt.links.new(ramp.outputs['Color'], bsdf.inputs['Base Color'])
        bsdf.inputs['Roughness'].default_value = 0.1 + 0.05 * i
        bsdf.inputs['Coat Weight'].default_value = 0.5 if (i % 2 == 0) else 0.0

        npr = bpy.data.node_groups.new(f'NPR_{i:02d}', 'ShaderNodeTree')
        nin = npr.nodes.new('ShaderNodeNPR_Input')
        nout = npr.nodes.new('ShaderNodeNPR_Output')
        mix = npr.nodes.new('ShaderNodeMixRGB')
        mix.inputs['Fac'].default_value = 0.1 + 0.04 * i
        npr.links.new(nin.outputs['Combined Color'], mix.inputs[1])
        npr.links.new(nin.outputs['Diffuse Direct'], mix.inputs[2])
        npr.links.new(mix.outputs['Color'], nout.inputs['Color'])
        nt.nodes['Material Output'].nprtree = npr
        obj.data.materials.append(mat)

    out_dir = sdk.out_dir()
    exr_path = out_dir / 'compile_cache.exr'
    if hasattr(scene.render.image_settings, 'media_type'):
        scene.render.image_settings.media_type = 'IMAGE'
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.render.filepath = str(exr_path)

    t0 = time.perf_counter()
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    render_sec = time.perf_counter() - t0

    img = bpy.data.images.load(str(exr_path), check_existing=False)
    try:
        arr = np.empty(len(img.pixels), dtype=np.float32)
        img.pixels.foreach_get(arr)
        assert np.isfinite(arr).all()
    finally:
        bpy.data.images.remove(img)

    print(f'COMPILE_CACHE_RENDER_SEC={render_sec:.4f}', flush=True)


if __name__ == '__main__':
    main()
