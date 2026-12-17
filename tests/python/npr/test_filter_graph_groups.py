# SPDX-License-Identifier: GPL-2.0-or-later
"""Group editing, nested image and value interfaces, shared passes and feedback."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import OUT, bpy, center, near, render, scene

s, _, emission = scene()
emission.inputs['Color'].default_value = (1, 1, 1, 1)
mat = bpy.data.materials.new('Gain')
mat.eevee_domain = 'FILTER'
tree = mat.node_tree
tree.nodes.clear()
source = tree.nodes.new('ShaderNodeFilterGraphInput')
source.interface_items.new('Gain').socket_type = 'FLOAT'
refresh_tree(tree)
sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
tree.links.new(source.outputs['Image'], sample.inputs['Image'])
scale = tree.nodes.new('ShaderNodeVectorMath')
scale.operation = 'SCALE'
tree.links.new(sample.outputs[0], scale.inputs[0])
tree.links.new(source.outputs['Gain'], scale.inputs['Scale'])
output = tree.nodes.new('ShaderNodeOutputFilter')
tree.links.new(scale.outputs[0], output.inputs['Color'])
output.inputs['Alpha'].default_value = 1

graph, effect, stage = attach_filter_material(mat, scene_socket='Color Image')
effect.inputs['Gain'].default_value = .5
resize = graph.nodes.new('EeveeFilterGraphNodeResize')
resize.inputs['Width'].default_value = 32
resize.inputs['Height'].default_value = 24
graph.links.new(effect.outputs[0], resize.inputs[0])
graph.links.new(resize.outputs[0], stage.inputs[0])
near(center(render('flat')), [.5] * 3)
area = next(a for a in bpy.context.screen.areas if a.type == 'VIEW_3D')
area.type = 'NODE_EDITOR'
space = area.spaces.active
space.tree_type = graph.bl_idname
space.pin = True
space.node_tree = graph
region = next(r for r in area.regions if r.type == 'WINDOW')
with bpy.context.temp_override(area=area, region=region):
    bpy.ops.node.select_all(action='DESELECT')
    effect.select = resize.select = True
    graph.nodes.active = effect
    pass_kind = effect.bl_idname
    assert bpy.ops.node.group_make.poll(), 'Ctrl+G is unavailable in the Filter Graph'
    assert bpy.ops.node.group_make() == {'FINISHED'}
    group = graph.nodes.active
    assert group.bl_idname == 'EeveeFilterGraphNodeGroup'
    inner = group.node_tree
    assert space.edit_tree == inner
    inner.nodes.active = next(n for n in inner.nodes if n.bl_idname == pass_kind)
    assert bpy.ops.node.group_edit() == {'FINISHED'}
    assert space.edit_tree == mat.node_tree
    assert bpy.ops.node.group_edit(exit=True) == {'FINISHED'}
    assert space.edit_tree == inner
    assert bpy.ops.node.group_edit(exit=True) == {'FINISHED'}
    assert space.edit_tree == graph
    near(center(render('grouped')), [.5] * 3)
    assert bpy.ops.node.group_edit() == {'FINISHED'}
    assert space.edit_tree == inner
    assert bpy.ops.node.group_edit(exit=True) == {'FINISHED'}
    bpy.ops.node.select_all(action='DESELECT')
    group.select = True
    assert bpy.ops.node.group_ungroup() == {'FINISHED'}
    assert all(n.type != 'GROUP' for n in graph.nodes)
    near(center(render('ungrouped')), [.5] * 3)
    bpy.ops.node.select_all(action='DESELECT')
    single = next(n for n in graph.nodes if n.bl_idname == pass_kind)
    graph.nodes.active = single
    single.select = True
    assert bpy.ops.node.group_make() == {'FINISHED'}
    assert bpy.ops.node.group_edit(exit=True) == {'FINISHED'}
    assert graph.nodes.active.inputs['Gain'].default_value == .5
    near(center(render('single')), [.5] * 3)
    assert bpy.ops.node.add_empty_group() == {'FINISHED'}
    assert graph.nodes.active.node_tree.bl_idname == graph.bl_idname
print('FILTER_GROUP_EDITOR_OK', flush=True)


def instance(parent, child):
    node = parent.nodes.new('EeveeFilterGraphNodeGroup')
    node.node_tree = child
    return node


def group_tree(name):
    t = bpy.data.node_groups.new(name, graph.bl_idname)
    for direction in ('INPUT', 'OUTPUT'):
        for label, kind in (('Image', 'Image'), ('Gain', 'Float')):
            t.interface.new_socket(name=label, in_out=direction, socket_type='NodeSocket' + kind)
    return t, t.nodes.new('NodeGroupInput'), t.nodes.new('NodeGroupOutput')


inner, start, end = group_tree('Single step')
step = inner.nodes.new('EeveeFilterGraphNodeFilterMaterial')
step.material = mat
refresh_tree(inner)
inner.links.new(start.outputs['Image'], step.inputs['Image'])
inner.links.new(start.outputs['Gain'], step.inputs['Gain'])
inner.links.new(step.outputs['Image'], end.inputs['Image'])
inner.links.new(start.outputs['Gain'], end.inputs['Gain'])

outer, start, end = group_tree('Feedback')
outer.interface.new_socket(name='Count', in_out='INPUT', socket_type='NodeSocketInt')
begin = outer.nodes.new('GeometryNodeRepeatInput')
finish = outer.nodes.new('GeometryNodeRepeatOutput')
begin.pair_with_output(finish)
outer.links.new(start.outputs['Count'], begin.inputs['Iterations'])
outer.links.new(start.outputs['Image'], begin.inputs[1])
body = instance(outer, inner)
outer.links.new(begin.outputs[1], body.inputs['Image'])
outer.links.new(start.outputs['Gain'], body.inputs['Gain'])
outer.links.new(body.outputs['Image'], finish.inputs[0])
outer.links.new(finish.outputs[0], end.inputs['Image'])
outer.links.new(start.outputs['Gain'], end.inputs['Gain'])

graph.nodes.clear()
source = graph.nodes.new('EeveeFilterGraphNodeSceneColor')
first = instance(graph, outer)
second = instance(graph, outer)
stage = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
stage.execution_stage = 'BEFORE_COMPOSITE'
stage.is_active_output = True
graph.links.new(source.outputs['Color Image'], first.inputs['Image'])
graph.links.new(first.outputs['Image'], second.inputs['Image'])
graph.links.new(second.outputs['Image'], stage.inputs['Image'])
first.inputs['Gain'].default_value = .5
first.inputs['Count'].default_value = 2
second.inputs['Gain'].default_value = .25
second.inputs['Count'].default_value = 1
near(center(render('instances')), [.0625] * 3)
params = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeFilterGraphInput')
params.interface_items[1].name = 'Amplitude'
refresh_tree(tree)
assert step.inputs['Amplitude'].is_linked
second.mute = True
near(center(render('muted')), [.25] * 3)
second.mute = False
graph.links.new(first.outputs['Gain'], second.inputs['Gain'])
near(center(render('shared_value')), [.125] * 3)
first.inputs['Gain'].keyframe_insert('default_value', frame=1)
first.inputs['Gain'].default_value = .25
first.inputs['Gain'].keyframe_insert('default_value', frame=3)
s.frame_set(1)
path = str(OUT / 'groups.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
near(center(render('reopened')), [.125] * 3)
bpy.context.scene.frame_set(3)
near(center(render('animated')), [.015625] * 3)
bpy.data.materials['Gain'].eevee_domain = 'SURFACE'
assert not next(n for n in bpy.data.node_groups['Single step'].nodes if n.bl_idname == pass_kind).material
print('FILTER_GRAPH_GROUPS_OK', flush=True)
