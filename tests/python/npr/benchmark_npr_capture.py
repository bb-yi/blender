# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare 4K capture footprints at equal coverage. Enable BLENDER_NPR_GRAPH_STATS for sizes."""
import json
import os
import statistics
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import scene_setup, capture_tree


def main():
    material = scene_setup()
    obj = bpy.context.object
    scene = bpy.context.scene
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True
    scene.render.resolution_x = scene.camera.data.ortho_scale = 3840
    scene.render.resolution_y = 2160
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    emission = material.node_tree.nodes['Emission']
    material.node_tree.links.remove(emission.inputs[0].links[0])
    emission.inputs[0].default_value = (1, 1, 1, 1)
    other = bpy.data.materials.new('Other')
    black = other.node_tree.nodes.new('ShaderNodeEmission')
    black.inputs[0].default_value = (0, 0, 0, 1)
    other.node_tree.links.new(black.outputs[0], other.node_tree.nodes['Material Output'].inputs[0])
    tree = capture_tree(material)
    new, link = tree.nodes.new, tree.links.new
    image = new('ShaderNodeNPR_Input').outputs[0]
    for axis in (None, 0, 1):
        sample = new('ShaderNodeNPR_ImageSample')
        sample.offset_type = 'PIXEL'
        link(image, sample.inputs[0])
        if axis is not None:
            shift = new('ShaderNodeCombineXYZ')
            shift.inputs[axis].default_value = 1
            link(shift.outputs[0], sample.inputs[1])
        if axis != 1:
            capture = new('ShaderNodeNPR_CaptureImage')
            link(sample.outputs[0], capture.inputs[0])
            image = capture.outputs[0]
    link(sample.outputs[0], tree.nodes['NPR Output'].inputs[0])

    center = (-192, -108, 192, 108)
    corners = [(-1920, -1080, -1728, -864), (1728, 864, 1920, 1080)]
    for label, targets, background in [('compact', [center], []), ('multimat', [center], corners),
                                       ('sparse', corners, []), ('quarter', [(-960, -540, 960, 540)], []),
                                       ('full', [(-1920, -1080, 1920, 1080)], [])]:
        vertices, faces = [], []
        expected = np.zeros((2160, 3840), dtype=bool)
        for i, (x0, y0, x1, y1) in enumerate(targets + background):
            vertices.extend([(x0, y0, 0), (x1, y0, 0), (x1, y1, 0), (x0, y1, 0)])
            faces.append(tuple(range(i * 4, i * 4 + 4)))
            if i < len(targets):
                expected[y0+1080:y1+1079, x0+1920:x1+1919] = True
        mesh = bpy.data.meshes.new(label)
        mesh.from_pydata(vertices, [], faces)
        mesh.materials.append(material)
        if background:
            mesh.materials.append(other)
            for f in mesh.polygons:
                f.material_index = int(f.index >= len(targets))
        mesh.update()
        obj.data = mesh
        print('LAYOUT', label, flush=True)
        timings = []
        for _ in range(6):
            bpy.ops.render.render()
            frame, = json.loads(scene.eevee.performance_profiler_latest_frame)
            stack = [frame['views'][0]['tree']]
            while stack:
                item = stack.pop()
                if item['stage'] == 'Deferred.NPRGraph':
                    timings.append(item['gpu_ms'])
                stack.extend(item['children'])
        assert len(timings) == 6 and min(timings) > 0
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, 'pixels.exr')
            bpy.data.images['Render Result'].save_render(path)
            result = bpy.data.images.load(path, check_existing=False)
            pixels = np.empty(len(result.pixels), np.float32)
            result.pixels.foreach_get(pixels)
            bpy.data.images.remove(result)
            red = pixels.reshape(2160, 3840, 4)[:, :, 0]
            assert np.allclose(red, expected, atol=.002), (label, np.sum(red), expected.sum())
        print('CAPTURE_AREA', label, statistics.median(timings[1:]), 'ms', flush=True)
    print('NPR_CAPTURE_BENCHMARK_OK', flush=True)


if __name__ == '__main__':
    main()
