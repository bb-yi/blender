# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify OpenGL backend compatibility and graceful fallback when HWRT/PT is requested."""

from pathlib import Path
import sys

import bpy
import gpu
import numpy as np
from runner import sdk

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material


def parse_mode() -> str:
    argv = sys.argv[sys.argv.index('--') + 1:] if '--' in sys.argv else []
    return argv[0] if argv else 'screen'


def render_finite(scene, out_dir: Path, name: str):
    exr_path = out_dir / f'{name}.exr'
    if hasattr(scene.render.image_settings, 'media_type'):
        scene.render.image_settings.media_type = 'IMAGE'
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.render.filepath = str(exr_path)
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    img = bpy.data.images.load(str(exr_path), check_existing=False)
    try:
        arr = np.empty(len(img.pixels), dtype=np.float32)
        img.pixels.foreach_get(arr)
        rgba = arr.reshape(scene.render.resolution_y, scene.render.resolution_x, 4)
        assert np.isfinite(rgba).all()
        assert rgba[..., :3].max() > 0.05
    finally:
        bpy.data.images.remove(img)


def main() -> None:
    gpu.init()
    assert gpu.platform.backend_type_get() == 'OPENGL'

    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 96
    scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.eevee.taa_render_samples = 2

    # Hardware raytracing must report unsupported under OpenGL.
    assert not scene.eevee.is_hardware_raytracing_supported

    cam_data = bpy.data.cameras.new('Cam')
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, -4.0, 1.5)
    cam.rotation_euler = (1.2, 0.0, 0.0)
    scene.camera = cam

    bpy.ops.object.light_add(type='SUN', location=(2.0, -2.0, 4.0))

    bpy.ops.mesh.primitive_cube_add(size=1.5, location=(0.0, 0.0, 0.0))
    cube = bpy.context.object
    mat = bpy.data.materials.new('OpenGLNPRMat')
    mat.use_nodes = True
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (0.3, 0.6, 0.9, 1.0)
    npr = bpy.data.node_groups.new('OpenGLNPR', 'ShaderNodeTree')
    nin = npr.nodes.new('ShaderNodeNPR_Input')
    nout = npr.nodes.new('ShaderNodeNPR_Output')
    npr.links.new(nin.outputs['Combined Color'], nout.inputs['Color'])
    mat.node_tree.nodes['Material Output'].nprtree = npr
    cube.data.materials.append(mat)

    fmat = bpy.data.materials.new('OpenGLFilter')
    fmat.eevee_domain = 'FILTER'
    fmat.use_nodes = True
    fnt = fmat.node_tree
    fnt.nodes.clear()
    fin = fnt.nodes.new('ShaderNodeFilterGraphInput')
    fsamp = fnt.nodes.new('ShaderNodeNPR_ImageSample')
    fout = fnt.nodes.new('ShaderNodeOutputFilter')
    fnt.links.new(fin.outputs['Image'], fsamp.inputs['Image'])
    fnt.links.new(fsamp.outputs[0], fout.inputs['Color'])
    fout.inputs['Alpha'].default_value = 1.0
    attach_filter_material(fmat, stage='BEFORE_COMPOSITE', scene_socket='Color Image')

    mode = parse_mode()
    out_dir = sdk.out_dir()
    if mode == 'screen':
        # Standard OpenGL SCREEN + NPR + FilterGraph must render cleanly and exit 0.
        scene.eevee.use_raytracing = True
        scene.eevee.ray_tracing_method = 'SCREEN'
        scene.eevee.ray_tracing_options.use_hardware_shadows = False
        render_finite(scene, out_dir, 'opengl_screen')
        print('OPENGL_COMPAT_SCREEN_OK', flush=True)
    elif mode == 'fallback':
        # Requesting Vulkan-only HWRT shadows on OpenGL final render must fail cleanly via RuntimeError (no crash/hang).
        scene.eevee.use_raytracing = True
        scene.eevee.ray_tracing_method = 'SCREEN'
        scene.eevee.ray_tracing_options.use_hardware_shadows = True
        try:
            bpy.ops.render.render(write_still=False)
            raise AssertionError('Expected RuntimeError when use_hardware_shadows=True on OpenGL final render')
        except RuntimeError:
            pass

        # Requesting Vulkan-only Path Tracing on OpenGL final render must fail cleanly via RuntimeError (no crash/hang).
        scene.eevee.ray_tracing_options.use_hardware_shadows = False
        scene.eevee.ray_tracing_method = 'PATH_TRACING'
        try:
            bpy.ops.render.render(write_still=False)
            raise AssertionError('Expected RuntimeError when PATH_TRACING on OpenGL final render')
        except RuntimeError:
            pass
        print('OPENGL_COMPAT_FALLBACK_OK', flush=True)
    else:
        raise AssertionError(f'Unknown mode: {mode}')


if __name__ == '__main__':
    main()
