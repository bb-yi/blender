# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Connected and partially connected vec4 interfaces must survive repeated mode changes."""

import sys
from pathlib import Path

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
source = glsl(tree, 'vec3 source_xyz() { return vec3(0.25, 0.5, 0.75); }', 'source_xyz')
relay = glsl(tree, '''/* @glsl_meta v1
tint: subtype=color
*/
vec4 relay(vec4 v, vec4 tint, out vec4 extra) { extra = tint; return v; }''', 'relay')
relay.name = 'Relay'
relay.inputs[1].default_value = 0.875
relay.inputs[2].default_value = (0.5, 0.625, 0.125)
relay.inputs[3].default_value = 0.375
tree.links.new(source.outputs[0], relay.inputs[0])
probe = glsl(tree, '''vec3 check_vec4(vec3 xyz, float w, vec3 other, float alpha, float copy_w) {
    return vec3(xyz.x, min(w, copy_w), alpha + other.b);
}''', 'check_vec4')
for i in range(4):
    tree.links.new(relay.outputs[i], probe.inputs[i])
tree.links.new(relay.outputs[1], probe.inputs[4])
tree.links.new(probe.outputs[0], emission.inputs[0])


def check(label):
    bpy.context.view_layer.update()
    assert all(link.is_valid for link in tree.links)
    near(center(render(label)), (0.25, 0.875, 0.5))


check('legacy')
count = len(tree.nodes)
relay.interface_mode = 'NATIVE'
assert len(tree.nodes) == count + 5, [(n.name, n.bl_idname) for n in tree.nodes]
assert relay.inputs[0].links[0].from_node.inputs[1].default_value == 0.875
assert tuple(relay.inputs[1].default_value) == (0.5, 0.625, 0.125, 0.375)
assert probe.inputs[1].links[0].from_node == probe.inputs[4].links[0].from_node
check('native')
path = str(OUT / 'interfaces.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
tree = bpy.data.materials['Probe'].node_tree
relay = tree.nodes['Relay']
for _ in range(2):
    relay.interface_mode = 'LEGACY'
    assert len(tree.nodes) == count and relay.inputs[1].default_value == 0.875
    assert relay.inputs[3].default_value == 0.375
    relay.interface_mode = 'NATIVE'
    assert len(tree.nodes) == count + 5
relay.interface_mode = 'LEGACY'
check('restored')

native = glsl(tree, 'vec4 pass_native(vec4 v) { return v; }', 'pass_native')
native.interface_mode = 'NATIVE'
other = glsl(tree, 'vec4 other_native() { return vec4(1.0); }', 'other_native')
other.interface_mode = 'NATIVE'
reader = glsl(tree, 'float read_w(vec4 v) { return v.w; }', 'read_w')
reader.interface_mode = 'NATIVE'
tree.links.new(other.outputs[0], native.inputs[0])
tree.links.new(native.outputs[0], reader.inputs[0])
count = len(tree.nodes)
native.interface_mode = 'LEGACY'
assert len(tree.nodes) == count + 3
native.interface_mode = 'NATIVE'
assert len(tree.nodes) == count and reader.inputs[0].links[0].from_node == native
assert native.inputs[0].links[0].from_node == other
relay.inputs[1].keyframe_insert('default_value', frame=1)
links = len(tree.links)
relay.interface_mode = 'NATIVE'
assert relay.interface_mode == 'LEGACY' and len(tree.nodes) == count and len(tree.links) == links
print('SHADER_VEC4_MIGRATION_OK', flush=True)
