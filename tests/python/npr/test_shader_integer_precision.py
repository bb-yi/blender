# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check integer socket precision and shader switch behavior."""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
source = glsl(tree, 'int exact_even() { return 16777216; }', 'exact_even')
source.interface_mode = 'LEGACY'
assert source.parse_status == 'READY', source.parse_message

subtract = tree.nodes.new('FunctionNodeIntegerMath')
subtract.operation = 'SUBTRACT'
subtract.inputs[0].default_value = 16777217
tree.links.new(source.outputs['Result'], subtract.inputs[1])
tree.links.new(subtract.outputs[0], emission.inputs['Color'])

near(center(render('integer_default_odd')), (1.0, 1.0, 1.0), 1e-5)
subtract.inputs[0].default_value = 16777218
near(center(render('integer_default_updated')), (2.0, 2.0, 2.0), 1e-5)

condition = glsl(tree, 'int choose(out bool enabled) { enabled = true; return 1; }', 'choose')
condition.interface_mode = 'LEGACY'
assert condition.parse_status == 'READY', condition.parse_message

integer_switch = tree.nodes.new('GeometryNodeSwitch')
integer_switch.input_type = 'INT'
integer_switch.inputs['False'].default_value = 16777216
integer_switch.inputs['True'].default_value = 16777217
tree.links.new(condition.outputs['enabled'], integer_switch.inputs['Switch'])
tree.links.new(integer_switch.outputs['Output'], subtract.inputs[1])
subtract.inputs[0].default_value = 16777218
near(center(render('integer_switch_glsl_true')), (1.0, 1.0, 1.0), 1e-5)

false_condition = glsl(
    tree, 'int choose_false(out bool enabled) { enabled = false; return 1; }', 'choose_false'
)
false_condition.interface_mode = 'LEGACY'
assert false_condition.parse_status == 'READY', false_condition.parse_message

false_switch = tree.nodes.new('GeometryNodeSwitch')
false_switch.input_type = 'INT'
false_switch.inputs['False'].default_value = 16777216
false_switch.inputs['True'].default_value = 16777217
tree.links.new(false_condition.outputs['enabled'], false_switch.inputs['Switch'])
tree.links.new(false_switch.outputs['Output'], subtract.inputs[1])
subtract.inputs[0].default_value = 16777217
near(center(render('integer_switch_false')), (1.0, 1.0, 1.0), 1e-5)

extreme_switch = tree.nodes.new('GeometryNodeSwitch')
extreme_switch.input_type = 'INT'
extreme_switch.inputs['False'].default_value = -2147483648
extreme_switch.inputs['True'].default_value = 2147483647
tree.links.new(condition.outputs['enabled'], extreme_switch.inputs['Switch'])

divide = tree.nodes.new('FunctionNodeIntegerMath')
divide.operation = 'DIVIDE'
divide.inputs[1].default_value = -2147483648
tree.links.new(extreme_switch.outputs['Output'], divide.inputs[0])
tree.links.new(divide.outputs[0], emission.inputs['Color'])
near(center(render('integer_switch_int_max')), (0.0, 0.0, 0.0), 1e-5)

tree.links.new(false_condition.outputs['enabled'], extreme_switch.inputs['Switch'])
near(center(render('integer_switch_int_min')), (1.0, 1.0, 1.0), 1e-5)

print('SHADER_INTEGER_PRECISION_OK', flush=True)
