# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Native GLSL vec4 interfaces, including simultaneous users of the same source."""

import sys
from pathlib import Path

import bpy

sys.path[:0] = [str(Path(__file__).resolve().parents[i]) for i in (0, 1)]
from bl_node_glsl_function import refresh_glsl_node_with_operator, reset_glsl_node_defaults_with_operator
from material_compat_test_utils import OUT, center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
legacy = glsl(tree, '''/* @glsl_meta v1
value: default=vec4(0.125, 0.25, 0.5, 0.75)
tint: default=vec4(0.25, 0.5, 0.75, 0.625) subtype=color
*/
vec4 native_probe(vec4 value, vec4 tint, out vec4 second, out float alpha) {
  second = value.wzyx;
  alpha = tint.a;
  return value;
}''', 'native_probe')
assert legacy.interface_mode == 'LEGACY' and len(legacy.inputs) == 4
native = tree.nodes.new('ShaderNodeGLSLFunction')
native.interface_mode = 'NATIVE'
native.script = legacy.script
native.function_name = legacy.function_name
native.name = 'Native'
bpy.context.view_layer.update()
assert native.parse_status == 'READY', native.error_message
assert [s.bl_idname for s in native.inputs] == ['NodeSocketVector4D', 'NodeSocketColor']
assert [s.bl_idname for s in native.outputs] == ['NodeSocketVector4D', 'NodeSocketVector4D', 'NodeSocketFloat']
assert tuple(native.inputs[0].default_value) == (0.125, 0.25, 0.5, 0.75)
assert tuple(native.inputs[1].default_value) == (0.25, 0.5, 0.75, 0.625)
assert len(legacy.inputs) == 4 and len(legacy.outputs) == 5
native.inputs[0].default_value[3] = 0.875
native.inputs[1].default_value[3] = 0.375
assert refresh_glsl_node_with_operator(native, tree) == {'FINISHED'}
assert native.inputs[0].default_value[3] == 0.875 and native.inputs[1].default_value[3] == 0.375
assert reset_glsl_node_defaults_with_operator(native, tree) == {'FINISHED'}
assert tuple(native.inputs[0].default_value) == (0.125, 0.25, 0.5, 0.75)
assert tuple(native.inputs[1].default_value) == (0.25, 0.5, 0.75, 0.625)
native.inputs[0].default_value[3] = 0.875
probe = glsl(tree, '''vec3 check_native(vec4 v, vec4 other, float alpha) {
  return vec3(v.w, other.x, alpha);
}''', 'check_native')
probe.interface_mode = 'NATIVE'
for src, dst in zip(native.outputs, probe.inputs, strict=True):
    tree.links.new(src, dst)
tree.links.new(probe.outputs[0], emission.inputs['Color'])
path = str(OUT / 'native.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
tree = bpy.data.materials['Probe'].node_tree
native = tree.nodes['Native']
assert len(native.inputs) == 2 and native.inputs[0].default_value[3] == 0.875
near(center(render('native')), (0.875, 0.875, 0.625))
color = glsl(tree, '''/* @glsl_meta v2
return: subtype=color
pixel: subtype=color
*/
vec4 rgba_output(out vec4 pixel) { pixel = vec4(0.25); return vec4(0.875); }
''', 'rgba_output')
assert color.parse_status == 'READY', color.error_message
assert len(color.outputs) == 4
color.interface_mode = 'NATIVE'
assert [s.bl_idname for s in color.outputs] == ['NodeSocketColor', 'NodeSocketColor']
alpha = glsl(tree, 'vec3 check_color(vec4 a, vec4 b) { return vec3(a.a, b.a, a.r); }', 'check_color')
alpha.interface_mode = 'NATIVE'
for src, dst in zip(color.outputs, alpha.inputs, strict=True):
    tree.links.new(src, dst)
tree.links.new(alpha.outputs[0], tree.nodes['Emission'].inputs[0])
near(center(render('native_color_outputs')), (0.875, 0.25, 0.875))
print('SHADER_VEC4_OK', flush=True)
