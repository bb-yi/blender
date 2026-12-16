# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""The editable graph must preserve typed values, driver paths, links and compiled passes."""

from pathlib import Path
import sys
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, OUT, center, near, render, scene

s, _, _ = scene()
mat = bpy.data.materials.new('Editable')
mat.eevee_domain = 'FILTER'
tree = mat.node_tree
tree.nodes.clear()
params = tree.nodes.new('ShaderNodeFilterGraphInput')
out = tree.nodes.new('ShaderNodeOutputFilter')
for name, kind in [('Factor', 'FLOAT'), ('Count', 'INT'), ('Enabled', 'BOOLEAN'),
                   ('Vector', 'VECTOR'), ('Color', 'RGBA')]:
    item = params.interface_items.new(name)
    item.socket_type = kind
params.interface_items[1].subtype = 'FACTOR'
params.interface_items[1].default_value = (.25, 0, 0, 0)
params.interface_items[1].description = 'Amount of pigment'
params.interface_items[1].min_value = 0
params.interface_items[1].max_value = 1
params.interface_items[2].default_int = 3
params.interface_items[3].default_boolean = True
params.interface_items[4].default_value = (.25, .5, .75, 0)
params.interface_items[5].default_value = (.125, .25, .5, 1)
refresh_tree(tree)
out.interface_items.new('Other')
refresh_tree(tree)
add = tree.nodes.new('ShaderNodeVectorMath')
add.operation = 'ADD'
tree.links.new(params.outputs['Vector'], add.inputs[0])
tree.links.new(params.outputs['Color'], add.inputs[1])
tree.links.new(add.outputs[0], out.inputs[2])
combine = tree.nodes.new('ShaderNodeCombineXYZ')
for index, name in enumerate(('Factor', 'Count', 'Enabled')):
    tree.links.new(params.outputs[name], combine.inputs[index])
tree.links.new(combine.outputs[0], out.inputs[0])
graph, node, stage = attach_filter_material(mat)
assert node.inputs['Factor'].bl_idname == 'NodeSocketFloatFactor'
assert node.inputs['Count'].default_value == 3 and node.inputs['Enabled'].default_value
near(center(render('typed')), [.25, 3, 1])
graph.links.new(node.outputs[1], stage.inputs[0])
near(center(render('vector_color')), [.375, .75, 1.25])
merge = bpy.data.materials.new('Merge')
merge.eevee_domain = 'FILTER'
mt = merge.node_tree
mt.nodes.clear()
mi = mt.nodes.new('ShaderNodeFilterGraphInput')
mi.interface_items.new('Other')
refresh_tree(mt)
blend = mt.nodes.new('ShaderNodeVectorMath')
blend.operation = 'ADD'
for i in range(2):
    reader = mt.nodes.new('ShaderNodeNPR_ImageSample')
    mt.links.new(mi.outputs[i], reader.inputs[0])
    mt.links.new(reader.outputs[0], blend.inputs[i])
mo = mt.nodes.new('ShaderNodeOutputFilter')
mt.links.new(blend.outputs[0], mo.inputs[0])
mix = graph.nodes.new(node.bl_idname)
mix.material = merge
refresh_tree(graph)
for i in range(2):
    graph.links.new(node.outputs[i], mix.inputs[i])
graph.links.new(mix.outputs[0], stage.inputs[0])
near(center(render('both_outputs')), [.625, 3.75, 2.25])
graph.nodes.remove(mix)
graph.links.new(node.outputs[0], stage.inputs[0])

s.eevee.taa_samples = 1
s.eevee.use_taa_reprojection = False
gpu.init()
area = next(area for area in bpy.context.screen.areas if area.type == 'VIEW_3D')
region = next(region for region in area.regions if region.type == 'WINDOW')
space = area.spaces.active
space.shading.type = 'RENDERED'
space.overlay.show_overlays = False
viewport = gpu.types.GPUOffScreen(128, 96, format='RGBA16F')
try:
    for value in [.25, .5, .75]:
        node.inputs['Factor'].default_value = value
        for _ in range(4):
            bpy.context.view_layer.update()
            depsgraph = bpy.context.evaluated_depsgraph_get()
            projection = s.camera.calc_matrix_camera(depsgraph, x=128, y=96)
            viewport.draw_view3d(s, bpy.context.view_layer, space, region,
                                 s.camera.matrix_world.inverted(), projection,
                                 do_color_management=False, draw_background=True)
        pixel = np.array(viewport.texture_color.read()).reshape(96, 128, 4)[48, 64, :3]
        near(pixel, [value, 3, 1])
        print('VIEWPORT_VALUE', value, mat.shader_compile_timestamp, flush=True)
finally:
    viewport.free()

node.inputs['Count'].driver_add('default_value').driver.expression = 'frame + 2'
params.interface_items[2].name = 'Samples'
params.interface_items.move(2, 5)
refresh_tree(graph)
s.frame_set(4)
near(center(render('driver')), [.75, 6, 1])
copy = graph.copy()
assert copy.nodes[node.name].inputs['Samples'].identifier == node.inputs['Samples'].identifier
bpy.data.node_groups.remove(copy)
name = node.name
path = str(OUT / 'editable.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
bpy.context.scene.frame_set(5)
near(center(render('driver_reopen')), [.75, 7, 1])


def current():
    return bpy.context.scene.eevee.filter_graph.nodes[name]


bpy.ops.ed.undo_push(message='Before Filter Graph edit')
current().inputs['Factor'].default_value = .125
current().id_data.nodes.new('EeveeFilterGraphNodeCreateImage')
bpy.ops.ed.undo_push(message='After Filter Graph edit')
assert bpy.ops.ed.undo() == {'FINISHED'}
assert current().inputs['Factor'].default_value == .75
assert not any(n.bl_idname == 'EeveeFilterGraphNodeCreateImage' for n in current().id_data.nodes)
assert bpy.ops.ed.redo() == {'FINISHED'}
assert current().inputs['Factor'].default_value == .125
assert any(n.bl_idname == 'EeveeFilterGraphNodeCreateImage' for n in current().id_data.nodes)
near(center(render('redo')), [.125, 7, 1])

# Python link creation uses the same extend sockets as dragging in the editor.
node = current()
graph = node.id_data
tree = node.material.node_tree
params = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeFilterGraphInput')
math = tree.nodes.new('ShaderNodeMath')
tree.links.new(params.outputs[-1], math.inputs[0], handle_dynamic_sockets=True)
refresh_tree(tree)
assert params.interface_items[-1].socket_type == 'FLOAT'
assert node.inputs[-2].type == 'VALUE'
integer = graph.nodes.new('FunctionNodeInputInt')
graph.links.new(integer.outputs[0], node.inputs[-1], handle_dynamic_sockets=True)
refresh_tree(graph)
assert params.interface_items[-1].socket_type == 'INT'
assert node.inputs[-2].type == 'INT' and node.inputs[-2].is_linked
assert node.inputs[-2].identifier == params.outputs[-2].identifier
near(center(render('extended')), [.125, 7, 1])
print('FILTER_GRAPH_EDITING_OK', flush=True)
