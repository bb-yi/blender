# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Each use of a shared Filter material must read its own animated parameters."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import OUT, bpy, center, near, render, scene

s, _, emission = scene()
emission.inputs['Color'].default_value = (1, 1, 1, 1)
material = bpy.data.materials.new('Multiply')
material.eevee_domain = 'FILTER'
tree = material.node_tree
tree.nodes.clear()
inputs = tree.nodes.new('ShaderNodeFilterGraphInput')
for name, kind in [('Gain', 'FLOAT'), ('Axis', 'VECTOR'), ('Tint', 'RGBA'),
                   ('Count', 'INT'), ('Enabled', 'BOOLEAN')]:
    item = inputs.interface_items.new(name)
    item.socket_type = kind
refresh_tree(tree)
sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
tree.links.new(inputs.outputs['Image'], sample.inputs['Image'])
scale = tree.nodes.new('ShaderNodeVectorMath')
scale.operation = 'SCALE'
tree.links.new(sample.outputs[0], scale.inputs[0])
tree.links.new(inputs.outputs['Gain'], scale.inputs['Scale'])
output = tree.nodes.new('ShaderNodeOutputFilter')
tree.links.new(scale.outputs[0], output.inputs['Color'])
output.inputs['Alpha'].default_value = 1

graph, first, stage = attach_filter_material(material, scene_socket='Color Image')
second = graph.nodes.new(first.bl_idname)
second.material = material
refresh_tree(graph)
graph.links.new(first.outputs['Image'], second.inputs['Image'])
graph.links.new(second.outputs['Image'], stage.inputs['Image'])
assert [sock.type for sock in first.inputs[:6]] == ['IMAGE', 'VALUE', 'VECTOR', 'RGBA', 'INT', 'BOOLEAN']
first.inputs['Gain'].default_value = .25
second.inputs['Gain'].default_value = .5
near(center(render('two_gains')), [.125] * 3)
second.inputs['Gain'].keyframe_insert('default_value', frame=1)
second.inputs['Gain'].default_value = 1
second.inputs['Gain'].keyframe_insert('default_value', frame=3)
inputs.interface_items[1].name = 'Amplitude'
inputs.interface_items.move(1, 3)
refresh_tree(graph)
assert first.inputs['Amplitude'].default_value == .25
s.frame_set(1)
near(center(render('reordered')), [.125] * 3)
path = str(OUT / 'shared-pass.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
bpy.context.scene.frame_set(3)
near(center(render('reloaded')), [.25] * 3)
graph = bpy.context.scene.eevee.filter_graph
gain = graph.nodes.new('ShaderNodeValue')
gain.outputs[0].default_value = .125
scale = graph.nodes.new('ShaderNodeMath')
scale.operation = 'MULTIPLY'
scale.inputs[1].default_value = 2
graph.links.new(gain.outputs[0], scale.inputs[0])
for node in graph.nodes:
    if node.bl_idname == 'EeveeFilterGraphNodeFilterMaterial':
        graph.links.new(scale.outputs[0], node.inputs['Amplitude'])
near(center(render('linked')), [.0625] * 3)
gain.outputs[0].default_value = .25
near(center(render('edited')), [.25] * 3)
print('FILTER_PASS_PARAMETERS_OK')
