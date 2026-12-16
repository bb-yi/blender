# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Read a procedural Pass at full precision before resolving into the display buffer."""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, center, near, render, scene

s, _, _ = scene()
mat = bpy.data.materials.new('Numbers')
mat.eevee_domain = 'FILTER'
mat.node_tree.nodes.clear()
output = mat.node_tree.nodes.new('ShaderNodeOutputFilter')
output.inputs['Color'].default_value = (3073, .5, .25, 1)
output.inputs['Alpha'].default_value = 1
graph, source, stage = attach_filter_material(mat)
source.resolution_basis = 'FIXED'
source.resolution_width = 19
source.resolution_height = 17
read = bpy.data.materials.new('Decode')
read.eevee_domain = 'FILTER'
tree = read.node_tree
tree.nodes.clear()
params = tree.nodes.new('ShaderNodeFilterGraphInput')
sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
tree.links.new(params.outputs[0], sample.inputs[0])
subtract = tree.nodes.new('ShaderNodeVectorMath')
subtract.operation = 'SUBTRACT'
subtract.inputs[1].default_value = (3072, 0, 0)
tree.links.new(sample.outputs[0], subtract.inputs[0])
out = tree.nodes.new('ShaderNodeOutputFilter')
out.inputs['Alpha'].default_value = 1
tree.links.new(subtract.outputs[0], out.inputs[0])
decode = graph.nodes.new(source.bl_idname)
decode.material = read
decode.sampling_mode = 'NATIVE'
refresh_tree(graph)
graph.links.new(source.outputs[0], decode.inputs[0])
graph.links.new(decode.outputs[0], stage.inputs[0])
for channels in ['R', 'RG', 'RGBA']:
    for precision in ['16F', '32F']:
        source.format = channels + precision
        expected = [1 if precision == '32F' else 0, .5 if 'G' in channels else 0, .25 if 'B' in channels else 0]
        near(center(render(source.format)), expected)
alpha = mat.node_tree.nodes.new('ShaderNodeValue')
alpha.outputs[0].default_value = 2.5
mat.node_tree.links.new(alpha.outputs[0], output.inputs['Alpha'])
tree.links.new(sample.outputs['Alpha'], out.inputs['Color'])
source.is_data = True
source.format = 'RGBA16F'
assert source.is_data
near(center(render('raw_alpha')), [2.5] * 3)
source.is_data = False
near(center(render('opacity')), [1] * 3)
print('FILTER_PASS_FORMATS_OK', flush=True)
