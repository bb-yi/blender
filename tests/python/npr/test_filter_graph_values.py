# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Evaluate stage and image dimensions, numeric conversions and frame-dependent switches."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, center, near, render, scene

s, _, _ = scene()
material = bpy.data.materials.new('Dimensions')
material.eevee_domain = 'FILTER'
tree = material.node_tree
tree.nodes.clear()
params = tree.nodes.new('ShaderNodeFilterGraphInput')
params.interface_items.new('Data').socket_type = 'VECTOR'
refresh_tree(tree)
output = tree.nodes.new('ShaderNodeOutputFilter')
output.inputs['Alpha'].default_value = 1
tree.links.new(params.outputs['Data'], output.inputs['Color'])
graph, first, stage = attach_filter_material(material)
first.resolution_basis = 'FIXED'
first.resolution_width = 31
first.resolution_height = 19
second = graph.nodes.new(first.bl_idname)
second.material = material
refresh_tree(graph)
graph.links.new(second.outputs[0], stage.inputs[0])
info = graph.nodes.new('EeveeFilterGraphNodeImageInfo')
graph.links.new(first.outputs[0], info.inputs[0])
resolution = graph.nodes.new('EeveeFilterGraphNodeRenderResolution')
combine = graph.nodes.new('ShaderNodeCombineXYZ')
for i, name in enumerate(('Width', 'Height')):
    divide = graph.nodes.new('ShaderNodeMath')
    divide.operation = 'DIVIDE'
    graph.links.new(info.outputs[name], divide.inputs[0])
    graph.links.new(resolution.outputs[name], divide.inputs[1])
    graph.links.new(divide.outputs[0], combine.inputs[i])
time = graph.nodes.new('GeometryNodeInputSceneTime')
time.inputs['Scale'].default_value = 4
compare = graph.nodes.new('FunctionNodeCompare')
compare.data_type = 'FLOAT'
compare.operation = 'GREATER_THAN'
graph.links.new(time.outputs['Frame'], compare.inputs[0])
compare.inputs[1].default_value = 1
switch = graph.nodes.new('GeometryNodeSwitch')
switch.input_type = 'FLOAT'
graph.links.new(compare.outputs[0], switch.inputs['Switch'])
switch.inputs['False'].default_value = .125
graph.links.new(time.outputs['Scaled Frame'], switch.inputs['True'])
graph.links.new(switch.outputs[0], combine.inputs[2])
graph.links.new(combine.outputs[0], second.inputs['Data'])
for frame, expected in [(1, .125), (3, .75)]:
    s.frame_set(frame)
    near(center(render(f'dimensions_{frame}')), [31 / 64, 19 / 48, expected])
pass_info = tree.nodes.new('ShaderNodeFilterPassInfo')
tree.links.new(pass_info.outputs['Pixel Size'], output.inputs['Color'])
graph.links.new(first.outputs[0], stage.inputs[0])
near(center(render('pass_pixels')), [1 / 31, 1 / 19, 0], .0002)
print('FILTER_GRAPH_VALUES_OK', flush=True)
