# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""A mode switch must keep the implicit conversions applied by the previous input sockets."""

import sys
from pathlib import Path

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
color = tree.nodes.new('ShaderNodeRGB')
color.outputs[0].default_value = (0.25, 0.5, 0.125, 0.75)
scalar = tree.nodes.new('ShaderNodeValue')
scalar.outputs[0].default_value = 0.375
relay = glsl(tree, '''vec3 capture(vec4 a, vec4 b) {
    return vec3(a.y, a.w, b.z);
}''', 'capture')
tree.links.new(color.outputs[0], relay.inputs[0])
tree.links.new(scalar.outputs[0], relay.inputs[2])
relay.inputs[1].default_value = 0.875
tree.links.new(relay.outputs[0], emission.inputs[0])
count = len(tree.nodes)
near(center(render('implicit_before')), (0.5, 0.875, 0.375))
relay.interface_mode = 'NATIVE'
for socket in relay.inputs:
    pack = socket.links[0].from_node
    assert not pack.error_message, pack.error_message
    assert pack.input_type == 'VEC3' and pack.input_type_b == 'FLOAT'
near(center(render('implicit_after')), (0.5, 0.875, 0.375))
relay.interface_mode = 'LEGACY'
assert len(tree.nodes) == count and relay.inputs[1].default_value == 0.875
assert relay.inputs[0].links[0].from_node == color and relay.inputs[2].links[0].from_node == scalar

source = glsl(tree, 'vec3 coords() { return vec3(0.25, 0.5, 0.75); }', 'coords')
native = glsl(tree, 'vec3 read_native(vec4 v) { return v.xzw; }', 'read_native')
native.interface_mode = 'NATIVE'
tree.links.new(source.outputs[0], native.inputs[0])
tree.links.new(native.outputs[0], emission.inputs[0])
before = center(render('native_before'))
count = len(tree.nodes)
native.interface_mode = 'LEGACY'
assert len(tree.nodes) == count + 2
assert all(link.is_valid for link in tree.links)
near(center(render('native_after')), before)
native.interface_mode = 'NATIVE'
assert len(tree.nodes) == count and native.inputs[0].links[0].from_node == source
print('SHADER_VEC4_CONVERSION_OK', flush=True)
