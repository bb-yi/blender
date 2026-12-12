# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise type inference across group boundaries, editor clipboard and undo."""

import sys
from pathlib import Path

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
group = bpy.data.node_groups.new('Channel order', 'ShaderNodeTree')
group.interface.new_socket(name='Source', in_out='INPUT', socket_type='NodeSocketVector')
group.interface.new_socket(name='Result', in_out='OUTPUT', socket_type='NodeSocketVector')
entry = group.nodes.new('NodeGroupInput')
exit_node = group.nodes.new('NodeGroupOutput')
pick = group.nodes.new('ShaderNodeSwizzle')
pick.mask = 'yx'
pack = group.nodes.new('ShaderNodeAppend')
convert = group.nodes.new('ShaderNodeCast')
group.links.new(entry.outputs[0], pick.inputs[0])
group.links.new(pick.outputs[0], pack.inputs[0])
pack.inputs[1].default_value = 0.625
group.links.new(pack.outputs[0], convert.inputs[0])
group.links.new(convert.outputs[0], exit_node.inputs[0])
instance = tree.nodes.new('ShaderNodeGroup')
instance.node_tree = group
instance.inputs[0].default_value = (0.25, 0.5, 0.75)
tree.links.new(instance.outputs[0], emission.inputs[0])
near(center(render('group_folded')), (0.5, 0.25, 0.625))
source = glsl(tree, 'vec3 get_data() { return vec3(0.875, 0.125, 0.25); }', 'get_data')
tree.links.new(source.outputs[0], instance.inputs[0])
near(center(render('group_dynamic')), (0.125, 0.875, 0.625))

window = bpy.context.window or bpy.context.window_manager.windows[0]
area = window.screen.areas[0]
previous = area.type
area.type = 'NODE_EDITOR'
area.spaces.active.tree_type = 'ShaderNodeTree'
area.spaces.active.pin = True
area.spaces.active.node_tree = group
region = next(r for r in area.regions if r.type == 'WINDOW')
with bpy.context.temp_override(window=window, area=area, region=region):
    for node in group.nodes:
        node.select = node in (pick, pack, convert)
    group.nodes.active = convert
    before_names = set(group.nodes.keys())
    assert bpy.ops.node.clipboard_copy() == {'FINISHED'}
    assert bpy.ops.node.clipboard_paste() == {'FINISHED'}
    pasted = {n.bl_idname: n for n in group.nodes if n.name not in before_names}
    assert len(pasted) == 3
    copied_pick = pasted['ShaderNodeSwizzle']
    copied_pack = pasted['ShaderNodeAppend']
    copied_cast = pasted['ShaderNodeCast']
    assert copied_pick.mask == 'yx' and copied_pack.inputs[1].default_value == 0.625
    assert copied_pack.inputs[0].links[0].from_node == copied_pick
    assert copied_cast.inputs[0].links[0].from_node == copied_pack
    copied_pick.input_type = 'UVEC2'
    assert copied_pack.input_type_b == 'UINT' and copied_cast.input_type == 'UVEC3'
    copied_pick.mask = 'xyxy'
    assert 'four' in copied_pack.error_message and not copied_pack.inputs[0].links[0].is_valid
    copied_pick.mask = 'yx'
    assert not copied_pack.error_message and copied_pack.inputs[0].links[0].is_valid
    group.links.remove(copied_cast.inputs[0].links[0])
    assert copied_cast.input_type == 'UVEC3'
    group.links.new(entry.outputs[0], copied_cast.inputs[0])
    assert copied_cast.input_type == 'VEC3'
    copied_cast.mode = 'BITCAST'
    copied_cast.target_type = 'BOOL'
    assert 'Numeric' in copied_cast.error_message and not copied_cast.inputs[0].links[0].is_valid
    for node in pasted.values():
        group.nodes.remove(node)
area.type = previous

relay = glsl(tree, 'vec4 passthrough(vec4 v) { return v; }', 'passthrough')
relay.name = 'Relay'
relay.inputs[1].default_value = 0.75
tree.links.new(instance.outputs[0], relay.inputs[0])
tree.links.new(relay.outputs[1], emission.inputs[0])


def snapshot():
    current = bpy.data.materials['Probe'].node_tree
    return (current.nodes['Relay'].interface_mode, len(current.nodes), sorted(
        (link.from_node.name, link.from_socket.identifier, link.to_node.name, link.to_socket.identifier)
        for link in current.links))


before = snapshot()
bpy.ops.ed.undo_push(message='Legacy interface')
relay.interface_mode = 'NATIVE'
after = snapshot()
assert after[0] == 'NATIVE' and after[1] == before[1] + 2
bpy.ops.ed.undo_push(message='Native interface')
assert bpy.ops.ed.undo() == {'FINISHED'} and snapshot() == before
assert bpy.ops.ed.redo() == {'FINISHED'} and snapshot() == after
near(center(render('after_redo')), (0.75,) * 3)
tree = bpy.data.materials['Probe'].node_tree
relay = tree.nodes['Relay']
adapter = relay.inputs[0].links[0].from_node
adapter.inputs[1].driver_add('default_value').driver.expression = '0.25'
relay.interface_mode = 'LEGACY'
assert snapshot() == after
print('SHADER_NUMERIC_INTERACTIONS_OK', flush=True)
