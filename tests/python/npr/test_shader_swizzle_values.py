# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Swizzle selectors, typed value sockets and EEVEE evaluation after reloading."""

import sys
from pathlib import Path

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree


def swizzle(input_type, mask):
    node = tree.nodes.new('ShaderNodeSwizzle')
    node.input_type = input_type
    node.mask = mask
    assert not node.error_message, node.error_message
    return node


def connect(source, target):
    link = tree.links.new(source, target)
    bpy.context.view_layer.update()
    assert link.is_valid, (source, target)


fold = swizzle('COLOR', 'rgb')
assert fold.output_dimensions == '3' and fold.component_x == 'X'
fold.output_dimensions = '4'
assert fold.mask == 'rgba'
fold.component_w = 'VALUE'
assert fold.mask == 'rgb#'
assert [socket.enabled for socket in fold.inputs] == [True, False, False, False, True]
fold.inputs[0].default_value = (0.125, 0.25, 0.75, 1.0)
fold.inputs[4].default_value = 0.5
assert fold.inputs[4].keyframe_insert('default_value', frame=1)
fold.output_dimensions = '1'
assert fold.mask == 'r' and not fold.inputs[4].enabled
fold.output_dimensions = '4'
assert fold.mask == 'rgb#' and fold.inputs[4].default_value == 0.5
fold.component_w = 'ONE'
assert fold.mask == 'rgb1' and not fold.inputs[4].enabled
fold.mask = 'rgb#'
assert fold.component_w == 'VALUE' and fold.inputs[4].enabled

source = glsl(tree, '''vec3 swizzle_data(out float f, out uint u, out bool flag) {
    f = 1.25;
    u = 4294967295u;
    flag = true;
    return vec3(0.25, 0.5, 0.75);
}''', 'swizzle_data')
dynamic = swizzle('VEC3', 'x#z#')
dynamic.name = 'Value Lanes'
connect(source.outputs[0], dynamic.inputs[0])
dynamic.inputs[2].default_value = -0.5
connect(source.outputs[1], dynamic.inputs[4])
dynamic.output_dimensions = '2'
assert not dynamic.inputs[4].enabled
dynamic.output_dimensions = '4'
assert dynamic.mask == 'x#z#' and dynamic.inputs[4].links[0].from_socket == source.outputs[1]
assert dynamic.outputs[0].bl_idname == 'NodeSocketVector4D'

signed = swizzle('IVEC2', '##')
assert signed.inputs[1].bl_idname == 'NodeSocketInt'
signed.inputs[1].default_value = -16777217
signed.inputs[2].default_value = 16777217
unsigned = swizzle('UINT', '#')
assert unsigned.inputs[1].bl_idname == 'NodeSocketIntUnsigned'
connect(source.outputs[2], unsigned.inputs[1])
flags = swizzle('BVEC2', '0##1')
assert flags.inputs[2].bl_idname == 'NodeSocketBool'
connect(source.outputs[3], flags.inputs[2])
flags.inputs[3].default_value = False

probe = glsl(tree, '''vec3 swizzle_probe(vec4 color_data, vec4 lanes, ivec2 integers,
                                       uint high, bvec4 flags) {
    bool a = color_data == vec4(0.125, 0.25, 0.75, 0.5);
    bool b = lanes == vec4(0.25, -0.5, 0.75, 1.25);
    bool c = integers == ivec2(-16777217, 16777217) && high == 4294967295u
          && flags == bvec4(false, true, false, true);
    return vec3(a ? 0.25 : 0.0, b ? 0.5 : 0.0, c ? 0.75 : 0.0);
}''', 'swizzle_probe')
probe.interface_mode = 'NATIVE'
for i, node in enumerate((fold, dynamic, signed, unsigned, flags)):
    connect(node.outputs[0], probe.inputs[i])
connect(probe.outputs[0], emission.inputs[0])
name = material.name
path = str(OUT / 'swizzle-values.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
dynamic = bpy.data.materials[name].node_tree.nodes['Value Lanes']
assert dynamic.component_y == dynamic.component_w == 'VALUE'
assert dynamic.inputs[2].default_value == -0.5 and dynamic.inputs[4].is_linked
near(center(render('swizzle_values')), (0.25, 0.5, 0.75))
print('SHADER_SWIZZLE_VALUES_OK', flush=True)
