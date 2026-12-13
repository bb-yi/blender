# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare folded and GPU Cast results inside GLSL, before any display conversion."""

import sys
from pathlib import Path

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
source = glsl(tree, '''vec4 limits(out float nan_value, out bvec3 flags, out uint high) {
    nan_value = uintBitsToFloat(0x7fc00000u);
    flags = bvec3(true, false, true);
    high = 2147483648u;
    return vec4(-3.75, 3.75, -1e30, 1e30);
}''', 'limits')
source.interface_mode = 'NATIVE'
vec, nan, flags, high = source.outputs


def cast(target, value, bitcast=False):
    node = tree.nodes.new('ShaderNodeCast')
    node.target_type = target
    node.mode = 'BITCAST' if bitcast else 'NUMERIC'
    if isinstance(value, bpy.types.NodeSocket):
        tree.links.new(value, node.inputs[0])
    else:
        node.input_type, default = value
        node.inputs[0].default_value = default
    return node.outputs[0]


probe = glsl(tree, '''vec3 check_limits(ivec4 si, uvec4 ui, int ni, uint nu, vec3 mask,
                                       int sign_bit, uint max_u, ivec4 folded, uvec4 folded_u,
                                       uint bits, float restored, int folded_nan, bvec3 round_trip) {
    bool a = si == ivec4(-3, 3, -2147483647 - 1, 2147483647)
          && ui == uvec4(0u, 3u, 0u, 4294967295u) && ni == 0 && nu == 0u;
    bool b = mask == vec3(1, 0, 1) && sign_bit == (-2147483647 - 1) && max_u == 4294967295u
          && round_trip == bvec3(true, false, true);
    bool c = folded == si && folded_u == ui && bits == 1065353216u && restored == 1.0
          && folded_nan == 0;
    return vec3(a ? 0.25 : 0.0, b ? 0.5 : 0.0, c ? 0.75 : 0.0);
}''', 'check_limits')
assert probe.parse_status == 'READY', probe.error_message
default = ('VEC4', (-3.75, 3.75, -1e30, 1e30))
bits = cast('UINT', ('FLOAT', 1.0), True)
folded_nan = cast('FLOAT', ('INT', 0x7fc00000), True)
outputs = [cast('INT', vec), cast('UINT', vec), cast('INT', nan), cast('UINT', nan),
           cast('FLOAT', flags), cast('INT', high), cast('UINT', ('INT', -1)),
           cast('INT', default), cast('UINT', default), bits, cast('FLOAT', bits, True),
           cast('INT', folded_nan), cast('BOOL', cast('INT', flags))]
for output, socket in zip(outputs, probe.inputs, strict=True):
    tree.links.new(output, socket)
tree.links.new(probe.outputs[0], emission.inputs[0])
bpy.context.view_layer.update()
assert all(link.is_valid for link in tree.links)
near(center(render('cast_boundaries')), (0.25, 0.5, 0.75))
print('SHADER_CAST_BOUNDARIES_OK', flush=True)
