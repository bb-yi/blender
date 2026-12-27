# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify multi-stage FilterGraph with GLSL Function, resampling, and pooling executes cleanly."""

from pathlib import Path
import sys

import bpy
import numpy as np
from runner import sdk

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree


def make_filter_mat(name: str, scale_rgb=(1.0, 1.0, 1.0), invert_alpha: bool = False):
    mat = bpy.data.materials.new(name)
    mat.eevee_domain = 'FILTER'
    mat.use_nodes = True
    nt = mat.node_tree
    nt.nodes.clear()
    inp = nt.nodes.new('ShaderNodeFilterGraphInput')
    sample = nt.nodes.new('ShaderNodeNPR_ImageSample')
    nt.links.new(inp.outputs['Image'], sample.inputs['Image'])

    mul = nt.nodes.new('ShaderNodeVectorMath')
    mul.operation = 'MULTIPLY'
    mul.inputs[1].default_value = scale_rgb
    nt.links.new(sample.outputs[0], mul.inputs[0])

    out = nt.nodes.new('ShaderNodeOutputFilter')
    nt.links.new(mul.outputs[0], out.inputs['Color'])
    if invert_alpha:
        inv = nt.nodes.new('ShaderNodeMath')
        inv.operation = 'SUBTRACT'
        inv.inputs[0].default_value = 1.0
        nt.links.new(sample.outputs['Alpha'], inv.inputs[1])
        nt.links.new(inv.outputs[0], out.inputs['Alpha'])
    else:
        out.inputs['Alpha'].default_value = 1.0
    return mat


def main() -> None:
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 128
    scene.render.resolution_y = 96
    scene.render.resolution_percentage = 100
    scene.eevee.taa_render_samples = 2
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True

    cam_data = bpy.data.cameras.new('Cam')
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, 0.0, 4.0)
    scene.camera = cam

    bpy.ops.mesh.primitive_plane_add(size=10.0, location=(0.0, 0.0, 0.0))
    plane = bpy.context.object
    smat = bpy.data.materials.new('BaseEmit')
    smat.use_nodes = True
    smat.node_tree.nodes.clear()
    sout = smat.node_tree.nodes.new('ShaderNodeOutputMaterial')
    em = smat.node_tree.nodes.new('ShaderNodeEmission')
    em.inputs['Color'].default_value = (0.4, 0.8, 0.5, 1.0)
    em.inputs['Strength'].default_value = 1.0
    smat.node_tree.links.new(em.outputs['Emission'], sout.inputs['Surface'])
    plane.data.materials.append(smat)

    # 6-stage FilterGraph chain across multiple scales and materials.
    mats = [
        make_filter_mat('FG_Stage1', (0.5, 1.0, 1.0), invert_alpha=False),
        make_filter_mat('FG_Stage2', (1.0, 0.5, 1.0), invert_alpha=True),
        make_filter_mat('FG_Stage3', (1.0, 1.0, 0.5), invert_alpha=True),
        make_filter_mat('FG_Stage4', (1.0, 1.0, 1.0), invert_alpha=False),
        make_filter_mat('FG_Stage5', (1.0, 1.0, 1.0), invert_alpha=False),
        make_filter_mat('FG_Stage6', (1.0, 1.0, 1.0), invert_alpha=False),
    ]
    graph, prev, stage_out = attach_filter_material(mats[0], stage='BEFORE_COMPOSITE', scene_socket='Color Image')
    prev.resolution_basis = 'STAGE'
    prev.resolution_scale = 0.5
    scales = (1.0, 0.5, 1.0, 0.75, 1.0)
    for idx, mat in enumerate(mats[1:]):
        node = graph.nodes.new('EeveeFilterGraphNodeFilterMaterial')
        node.material = mat
        node.resolution_basis = 'STAGE'
        node.resolution_scale = scales[idx]
        refresh_tree(graph)
        graph.links.new(prev.outputs['Image'], node.inputs['Image'])
        prev = node
    graph.links.new(prev.outputs['Image'], stage_out.inputs['Image'])
    refresh_tree(graph)

    out_dir = sdk.out_dir()
    exr_path = out_dir / 'filter_multi_stage.exr'
    if hasattr(scene.render.image_settings, 'media_type'):
        scene.render.image_settings.media_type = 'IMAGE'
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.render.filepath = str(exr_path)

    for _ in range(4):
        assert bpy.ops.render.render(write_still=True) == {'FINISHED'}

    img = bpy.data.images.load(str(exr_path), check_existing=False)
    try:
        arr = np.empty(len(img.pixels), dtype=np.float32)
        img.pixels.foreach_get(arr)
        rgba = arr.reshape(96, 128, 4)
        assert np.isfinite(rgba).all()
        center = rgba[48, 64, :3]
        # Base (0.4, 0.8, 0.5) * (0.5, 0.5, 0.5) = (0.2, 0.4, 0.25)
        np.testing.assert_allclose(center, [0.2, 0.4, 0.25], atol=0.02, rtol=0.0)
    finally:
        bpy.data.images.remove(img)

    print('FILTER_GRAPH_MULTI_STAGE_PERF_OK', flush=True)


if __name__ == '__main__':
    main()
