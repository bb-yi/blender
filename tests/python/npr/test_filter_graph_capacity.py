# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Image and parameter indices must be independent, including at the last valid slot."""

from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, center, near, render, scene

s, _, emission = scene()
emission.inputs['Color'].default_value = (.25, .5, .75, 1)
mat = bpy.data.materials.new('Capacity')
mat.eevee_domain = 'FILTER'
t = mat.node_tree
t.nodes.clear()
params = t.nodes.new('ShaderNodeFilterGraphInput')
for i in range(32):
    if i:
        params.interface_items.new(f'Image {i}')
    params.interface_items.new(f'Factor {i}').socket_type = 'FLOAT'
refresh_tree(t)
sample = t.nodes.new('ShaderNodeNPR_ImageSample')
t.links.new(params.outputs['Image 31'], sample.inputs['Image'])
mul = t.nodes.new('ShaderNodeVectorMath')
mul.operation = 'SCALE'
t.links.new(sample.outputs[0], mul.inputs[0])
t.links.new(params.outputs['Factor 31'], mul.inputs['Scale'])
out = t.nodes.new('ShaderNodeOutputFilter')
t.links.new(mul.outputs[0], out.inputs[0])
graph, node, stage = attach_filter_material(mat)
source = graph.nodes.new('EeveeFilterGraphNodeSceneColor')
graph.links.new(source.outputs[0], node.inputs['Image 31'])
node.inputs['Factor 31'].default_value = .5
near(center(render('last_valid')), [.125, .25, .375])
params.interface_items.new('Too many')
refresh_tree(t)
near(center(render('too_many')), [0, 0, 0])
params.interface_items.remove(params.interface_items[-1])
refresh_tree(t)
near(center(render('recovered')), [.125, .25, .375])
print('FILTER_GRAPH_CAPACITY_OK', flush=True)
