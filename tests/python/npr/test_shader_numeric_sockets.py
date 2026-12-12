# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify material socket identity, saved defaults and exact EEVEE numeric transport."""

from pathlib import Path
import sys

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, center, glsl, near, render, scene, socket


_, material, emission = scene()
tree = material.node_tree
compositor = bpy.data.node_groups.new('Compositor Interface', 'CompositorNodeTree')
vector = compositor.interface.new_socket(name='Vector', in_out='INPUT', socket_type='NodeSocketIntVector3D')
vector.dimensions = 4
assert vector.dimensions == 3
bpy.data.node_groups.remove(compositor)
group = bpy.data.node_groups.new('Numeric Interface', 'ShaderNodeTree')
values = {'uint': ('NodeSocketIntUnsigned', 16777217)}
for prefix, socket_type, value in (
        ('i', 'IntVector', (-16777217, 16777219, -9, 7)),
        ('u', 'IntVectorUnsigned', (16777217, 19, 23, 16777221)),
        ('b', 'BoolVector', (1, 0, 1, 0))):
    for dim in (2, 3, 4):
        values[f'{prefix}vec{dim}'] = (f'NodeSocket{socket_type}{dim}D', value[:dim])

for kind, (idname, default) in values.items():
    for direction in ('INPUT', 'OUTPUT'):
        base = 'NodeSocketInt' if kind == 'uint' else 'NodeSocketIntVector3D'
        item = group.interface.new_socket(name=kind, in_out=direction, socket_type=base)
        if kind != 'uint':
            item.dimensions = len(default)
        if kind[0] in 'ub':
            item.subtype = 'UNSIGNED' if kind[0] == 'u' else 'BOOL_VECTOR'
        assert item.bl_socket_idname == idname, (kind, item.bl_socket_idname, idname)
        # Fetch the refined RNA type after changing width and subtype.
        item = next(s for s in group.interface.items_tree if s.identifier == item.identifier)
        item.default_value = default

group_input = group.nodes.new('NodeGroupInput')
group_output = group.nodes.new('NodeGroupOutput')
for kind in values:
    group.links.new(group_input.outputs[kind], group_output.inputs[kind])
instance = tree.nodes.new('ShaderNodeGroup')
instance.node_tree = group
instance.name = 'Numeric Group'


def check_group(node):
    for kind, (idname, default) in values.items():
        assert node.inputs[kind].bl_idname == node.outputs[kind].bl_idname == idname, kind
        actual = node.inputs[kind].default_value
        if kind != 'uint':
            actual = tuple(actual)
        assert actual == default, (kind, actual, default)


check_group(instance)
meta = glsl(tree, '''/* @glsl_meta v1
u: default=16777217u
v: default=ivec4(-16777217, 1, 2, 3)
w: default=uvec2(16777219u)
b: default=bvec3(true, false, true)
*/
float defaults(uint u, ivec4 v, uvec2 w, bvec3 b) {
    return (u == 16777217u && v.x == -16777217 && w.y == 16777219u && b.z) ? 0.5 : 0.0;
}''', 'defaults')
assert meta.parse_status == 'READY', meta.error_message
assert meta.inputs['u'].default_value == 16777217
assert tuple(meta.inputs['v'].default_value) == (-16777217, 1, 2, 3)
assert tuple(meta.inputs['w'].default_value) == (16777219, 16777219)
assert tuple(meta.inputs['b'].default_value) == (1, 0, 1)
for kind in ('ivec3', 'uvec4', 'bvec4'):
    link = tree.links.new(instance.outputs[kind], meta.inputs['v'])
    bpy.context.view_layer.update()
    assert not link.is_valid, kind
    tree.links.remove(link)
tree.links.new(meta.outputs[0], emission.inputs['Color'])
near(center(render('numeric_defaults')), (0.5, 0.5, 0.5))
condition = glsl(tree, 'bool choose() { return true; }', 'choose')
checks = []
arguments = []
outputs = []
for index, (kind, (idname, default)) in enumerate(values.items()):
    name = 'pass_' + kind
    relay = glsl(tree, f'{kind} {name}({kind} v) {{ return v; }}', name)
    assert relay.parse_status == 'READY', (kind, relay.error_message)
    assert relay.inputs[0].bl_idname == relay.outputs[0].bl_idname == idname, kind
    tree.links.new(instance.outputs[kind], relay.inputs[0])
    switch = tree.nodes.new('GeometryNodeSwitch')
    switch.input_type = 'INT' if kind == 'uint' else 'INT_VECTOR'
    if kind != 'uint':
        switch.dimensions = f'{len(default)}D'
    switch.integer_type = {'u': 'UNSIGNED', 'i': 'SIGNED', 'b': 'BOOLEAN'}[kind[0]]
    assert switch.outputs[0].bl_idname == idname, (kind, switch.outputs[0].bl_idname)
    tree.links.new(condition.outputs[0], switch.inputs['Switch'])
    tree.links.new(relay.outputs[0], switch.inputs['True'])
    outputs.append(switch.outputs[0])
    arguments.append(f'{kind} v{index}')
    if kind == 'uint':
        checks.append(f'v{index} == 16777217u')
    else:
        literal = ', '.join(str(v) for v in default)
        checks.append(f'all(equal(v{index}, {kind}({literal})))')

high = glsl(tree, 'uint high_bit() { return 4294967295u; }', 'high_bit')
arguments.append('uint high_value')
checks.append('high_value == 4294967295u')
outputs.append(high.outputs[0])
source = f"float verify({', '.join(arguments)}) {{ return ({' && '.join(checks)}) ? 0.75 : 0.0; }}"
verify = glsl(tree, source, 'verify')
assert verify.parse_status == 'READY', verify.error_message
for output, target in zip(outputs, verify.inputs, strict=True):
    tree.links.new(output, target)
tree.links.new(verify.outputs[0], emission.inputs['Color'])
path = str(OUT / 'numeric.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
tree = bpy.data.materials['Probe'].node_tree
check_group(tree.nodes['Numeric Group'])
near(center(render('numeric_roundtrip')), (0.75, 0.75, 0.75))

_, material, emission = scene()
tree = material.node_tree
small = glsl(tree, 'mat2 small_matrix(mat4 m) { return mat2(m) * 3.0; }', 'small_matrix')
medium = glsl(tree, 'mat3 medium_matrix(mat2 m) { return mat3(m) * 2.0; }', 'medium_matrix')
tree.links.new(small.outputs[0], medium.inputs[0])
mix = tree.nodes.new('ShaderNodeMix')
mix.data_type = 'MATRIX'
socket(mix.inputs, 'Factor_Float').default_value = 0.25
tree.links.new(small.outputs[0], socket(mix.inputs, 'A_Matrix'))
tree.links.new(medium.outputs[0], socket(mix.inputs, 'B_Matrix'))
probe = glsl(tree, '''vec3 check_matrix(mat4 m) {
    return vec3(m[0][0] / 5.0, m[2][2] / 2.0, m[3][3] / 4.0);
}''', 'check_matrix')
tree.links.new(socket(mix.outputs, 'Result_Matrix'), probe.inputs[0])
tree.links.new(probe.outputs[0], emission.inputs['Color'])
near(center(render('matrix_mix')), (0.75, 0.625, 0.25))
print('SHADER_NUMERIC_SOCKETS_OK', flush=True)
