# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Type inference, constant folding and dynamic EEVEE numeric operations."""

import sys
from pathlib import Path

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree


def connect(src, node, index=0):
    link = tree.links.new(src, node.inputs[index])
    bpy.context.view_layer.update()
    return link


def swizzle(src, mask):
    node = tree.nodes.new('ShaderNodeSwizzle')
    node.mask = mask
    connect(src, node)
    return node.outputs[0]


def append(a, b):
    node = tree.nodes.new('ShaderNodeAppend')
    connect(a, node)
    connect(b, node, 1)
    return node.outputs[0]


def cast(src, target, mode='NUMERIC'):
    node = tree.nodes.new('ShaderNodeCast')
    node.target_type = target
    node.mode = mode
    connect(src, node)
    return node.outputs[0]


sw = tree.nodes.new('ShaderNodeSwizzle')
assert sw.mask == 'xyz' and sw.input_type == 'VEC3'
for mask in ('', 'w', '12345', 'xzq'):
    sw.mask = mask
    assert sw.error_message, mask
sw.mask = 'xyz1'
assert not sw.error_message and sw.outputs[0].bl_idname == 'NodeSocketVector4D'
ap = tree.nodes.new('ShaderNodeAppend')
assert ap.outputs[0].bl_idname == 'NodeSocketVector2D'
for prefix, scalar, base, vector in (
        ('', 'FLOAT', 'Float', 'Vector'), ('I', 'INT', 'Int', 'IntVector'),
        ('U', 'UINT', 'IntUnsigned', 'IntVectorUnsigned'), ('B', 'BOOL', 'Bool', 'BoolVector')):
    for width in range(1, 5):
        sw.input_type = scalar if width == 1 else f'{prefix}VEC{width}'
        for size in range(1, 5):
            sw.mask = 'x' * size
            expected = base if size == 1 else vector + ('' if size == 3 and not prefix else f'{size}D')
            assert sw.outputs[0].bl_idname == 'NodeSocket' + expected, (prefix, size)
        for width_b in range(1, 5 - width):
            ap.input_type = sw.input_type
            ap.input_type_b = scalar if width_b == 1 else f'{prefix}VEC{width_b}'
            assert not ap.error_message and len(ap.outputs[0].default_value) == width + width_b

source = glsl(tree, '''uvec4 source_data(out vec4 payload, out bvec3 flags, out int index) {
    payload = vec4(0.125, 0.25, 0.75, 1.0);
    flags = bvec3(true, false, true);
    index = -1;
    return uvec4(4294967295u, 2147483648u, 16777217u, 5u);
}''', 'source_data')
source.interface_mode = 'NATIVE'
u, v, b, i = source.outputs
reroute = tree.nodes.new('NodeReroute')
connect(u, reroute)
s = swizzle(reroute.outputs[0], 'zyx')
assert s.bl_idname == 'NodeSocketIntVectorUnsigned3D', s.bl_idname
downstream = cast(s, 'INT').node
reorder = s.node
reorder.mask = 'yx'
assert downstream.outputs[0].bl_idname == 'NodeSocketIntVector2D'
reorder.mask = 'zyx'
s = reorder.outputs[0]
assert downstream.outputs[0].bl_idname == 'NodeSocketIntVector3D'
tree.links.remove(downstream.inputs[0].links[0])
assert downstream.input_type == 'UVEC3'
bad = tree.nodes.new('ShaderNodeAppend')
connect(i, bad)
assert bad.inputs[1].bl_idname == 'NodeSocketInt'
connect(swizzle(u, 'x'), bad, 1)
assert 'Cast' in bad.error_message
assert not all(socket.links[0].is_valid for socket in bad.inputs)
tree.nodes.remove(bad)
color = tree.nodes.new('ShaderNodeRGB')
color.outputs[0].default_value = (0.125, 0.25, 0.5, 0.875)
fold = tree.nodes.new('ShaderNodeSwizzle')
fold.inputs[0].default_value = (0.25, 0.5, 0.75)
fold.mask = 'zyx1'
probe = glsl(tree, '''vec3 check_ops(uvec4 packed_data, vec4 pair, vec4 replicated, bvec4 flags,
                                    uint bits, float restored, uint high, bool enabled, ivec4 ints,
                                    vec4 rgba, vec4 folded) {
    bool a = packed_data == uvec4(16777217u, 2147483648u, 4294967295u, 5u)
          && pair == vec4(0.25, 0.125, 0.75, 1.0) && replicated == vec4(0.125, 0.125, 0.25, 0.25);
    bool b = flags == bvec4(true, false, true, false) && bits == 1065353216u
          && restored == 1.0 && high == 4294967295u && enabled && ints == ivec4(0, 0, 0, 1);
    bool c = rgba == vec4(0.125, 0.25, 0.5, 0.875) && folded == vec4(0.75, 0.5, 0.25, 1);
    return vec3(a ? 0.25 : 0.0, b ? 0.5 : 0.0, c ? 0.75 : 0.0);
}''', 'check_ops')
probe.interface_mode = 'NATIVE'
assert probe.parse_status == 'READY', probe.error_message
bits = cast(swizzle(v, 'w'), 'UINT', 'BITCAST')
outputs = [append(s, swizzle(u, 'w')), append(swizzle(v, 'yx'), swizzle(v, 'zw')),
           swizzle(v, 'xxyy'), append(swizzle(b, 'xy'), swizzle(b, 'z0')), bits,
           cast(bits, 'FLOAT', 'BITCAST'), cast(i, 'UINT'), cast(i, 'BOOL'), cast(v, 'INT'),
           swizzle(color.outputs[0], 'rgba'), fold.outputs[0]]
for index, output in enumerate(outputs):
    assert connect(output, probe, index).is_valid, index
connect(probe.outputs[0], emission)
path = str(OUT / 'numeric-ops.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
near(center(render('numeric_ops')), (0.25, 0.5, 0.75))
print('SHADER_NUMERIC_OPS_OK', flush=True)
