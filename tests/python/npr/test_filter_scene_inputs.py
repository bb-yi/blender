# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Read Scene Color, linear depth, normals and reconstructed position in one Filter Pass."""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, center, near, render, scene

s, _, emission = scene()
emission.inputs['Color'].default_value = (.125, .25, .5, 1)
mat = bpy.data.materials.new('Scene sources')
mat.eevee_domain = 'FILTER'
t = mat.node_tree
t.nodes.clear()
inputs = t.nodes.new('ShaderNodeFilterGraphInput')
for name in ['Depth', 'Normal', 'Position']:
    inputs.interface_items.new(name)
refresh_tree(t)
combine = t.nodes.new('ShaderNodeCombineXYZ')
out = t.nodes.new('ShaderNodeOutputFilter')
readers = []
for i in range(4):
    sample = t.nodes.new('ShaderNodeNPR_ImageSample')
    t.links.new(inputs.outputs[i], sample.inputs[0])
    split = t.nodes.new('ShaderNodeSeparateXYZ')
    t.links.new(sample.outputs[0], split.inputs[0])
    readers.append(split)
    if i < 3:
        t.links.new(split.outputs[i], combine.inputs[i])
t.links.new(combine.outputs[0], out.inputs[0])
graph, node, stage = attach_filter_material(mat, scene_socket='Color Image')
source = node.inputs[0].links[0].from_node
for name in ('Depth', 'Normal', 'Position'):
    graph.links.new(source.outputs[name + ' Image'], node.inputs[name])
near(center(render('color_depth_normal')), [.125, 3, 1], .015)
t.links.new(readers[3].inputs[0].links[0].from_socket, out.inputs['Color'])
pixel = center(render('position'))
near(pixel, [1 / 64, 1 / 64, 0], .005)
print('FILTER_SCENE_INPUTS_OK', flush=True)
