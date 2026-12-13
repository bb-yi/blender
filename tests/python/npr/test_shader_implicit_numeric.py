# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify receiver-driven conversions for folded values and GPU links in EEVEE."""

from pathlib import Path
import sys

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
surface = emission.outputs[0].links[0].to_socket


def connect(source, target):
    link = tree.links.new(source, target)
    bpy.context.view_layer.update()
    assert link.is_valid, (source.bl_idname, target.bl_idname, target.node.name)


pair = tree.nodes.new('ShaderNodeAppend')
pair.input_type = pair.input_type_b = 'INT'
pair.inputs[0].default_value = 2
pair.inputs[1].default_value = 3
get = tree.nodes.new('FunctionNodeGetVectorComponent')
get.inputs['Index'].default_value = 1
separate = tree.nodes.new('ShaderNodeSeparateXYZ')
connect(pair.outputs[0], get.inputs[0])
connect(pair.outputs[0], separate.inputs[0])
combine = tree.nodes.new('ShaderNodeCombineXYZ')
for i, output in enumerate((get.outputs[0], separate.outputs['X'], separate.outputs['Z'])):
    connect(output, combine.inputs[i])
connect(combine.outputs[0], emission.inputs['Color'])
near(center(render('integer_pair_folded')), (3, 2, 0))

source = glsl(tree, '''int values(out uvec3 high, out bvec2 flag, out vec3 fractions) {
    high = uvec3(4294967295u, 16777217u, 2147483648u);
    flag = bvec2(true, false);
    fractions = vec3(-2.75, 0.0, 3.5);
    return -1;
}''', 'values')
assert source.parse_status == 'READY', source.error_message
integer, high, flag, fractions = source.outputs
connect(integer, pair.inputs[0])
# Shift the negative channel into the visible range before emission clamps it.
offset = tree.nodes.new('ShaderNodeMath')
offset.inputs[1].default_value = 1.5
connect(separate.outputs['X'], offset.inputs[0])
connect(offset.outputs[0], combine.inputs[1])
near(center(render('integer_pair_dynamic')), (3, 0.5, 0))

check = glsl(tree, '''vec3 verify(vec3 as_vec, ivec4 as_int, uvec2 as_uint, bvec4 as_flags,
                               vec4 from_bool, uint bits, uvec3 repeated, ivec2 truncated,
                               bvec3 nonzero, ivec4 from_pair, int first) {
    bool a = as_vec == vec3(-1, 3, 0) && as_int == ivec4(-1, 16777217, -2147483647-1, 0)
          && as_uint == uvec2(4294967295u, 16777217u) && first == -1;
    bool b = as_flags == bvec4(true, true, true, false) && from_bool == vec4(1, 0, 0, 0)
          && bits == 4294967295u && repeated == uvec3(4294967295u);
    bool c = truncated == ivec2(-2, 0) && nonzero == bvec3(true, false, true)
          && from_pair == ivec4(-1, 3, 0, 0);
    return vec3(a, b, c) * vec3(0.25, 0.5, 0.75);
}''', 'verify')
check.interface_mode = 'NATIVE'
assert check.parse_status == 'READY', check.error_message
for output, target in zip((pair.outputs[0], high, high, high, flag, integer, integer, fractions,
                           fractions, pair.outputs[0], high), check.inputs, strict=True):
    connect(output, target)
connect(check.outputs[0], emission.inputs['Color'])
near(center(render('integer_lanes')), (0.25, 0.5, 0.75))

rotation = tree.nodes.new('FunctionNodeEulerToRotation')
rotation.inputs[0].default_value = (0.125, 0.25, 0.5)
connect(rotation.outputs[0], surface)
near(center(render('rotation_folded_surface')), (0.125, 0.25, 0.5))
dynamic = glsl(tree, 'vec3 angles() { return vec3(0.25, 0.5, 0.75); }', 'angles')
connect(dynamic.outputs[0], rotation.inputs[0])
near(center(render('rotation_dynamic_surface')), (0.25, 0.5, 0.75))
connect(rotation.outputs[0], emission.inputs['Color'])
connect(emission.outputs[0], surface)
near(center(render('rotation_dynamic_color')), (0.25, 0.5, 0.75))
print('SHADER_IMPLICIT_NUMERIC_OK', flush=True)
