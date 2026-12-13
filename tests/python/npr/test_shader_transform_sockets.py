# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise native Matrix and Rotation sockets in a rendered shader group."""

import math
from pathlib import Path
import sys

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, near, render, scene


_, material, emission = scene()
tree = material.node_tree
group = bpy.data.node_groups.new('Transform Interface', 'ShaderNodeTree')
for direction in ('INPUT', 'OUTPUT'):
    group.interface.new_socket(name='Matrix', in_out=direction, socket_type='NodeSocketMatrix')
    group.interface.new_socket(name='Rotation', in_out=direction, socket_type='NodeSocketRotation')

group_input = group.nodes.new('NodeGroupInput')
group_output = group.nodes.new('NodeGroupOutput')
for name in ('Matrix', 'Rotation'):
    group.links.new(group_input.outputs[name], group_output.inputs[name])

instance = tree.nodes.new('ShaderNodeGroup')
instance.node_tree = group
point = tree.nodes.new('FunctionNodeTransformPoint')
point.inputs['Vector'].default_value = (0.25, 0, 0.5)
tree.links.new(instance.outputs['Matrix'], point.inputs['Transform'])
tree.links.new(point.outputs['Vector'], emission.inputs['Color'])
near(center(render('matrix_identity')), (0.25, 0, 0.5))

# A Color node provides a GPU link, so the transform cannot be entirely constant-folded.
vector = tree.nodes.new('ShaderNodeRGB')
vector.outputs['Color'].default_value = (0.25, 0, 0.5, 1)
tree.links.new(vector.outputs['Color'], point.inputs['Vector'])
near(center(render('matrix_gpu_identity')), (0.25, 0, 0.5))

translation = tree.nodes.new('ShaderNodeRGB')
translation.outputs['Color'].default_value = (0.125, 0.25, 0, 1)
combine = tree.nodes.new('FunctionNodeCombineTransform')
rotation_instance = tree.nodes.new('ShaderNodeGroup')
rotation_instance.node_tree = group
rotation_instance.inputs['Rotation'].default_value = (0, 0, math.pi / 2)
tree.links.new(rotation_instance.outputs['Rotation'], combine.inputs['Rotation'])
combine.inputs['Translation'].default_value = (0.125, 0.25, 0)
tree.links.new(combine.outputs['Transform'], instance.inputs['Matrix'])
near(center(render('matrix_folded_constant')), (0.125, 0.5, 0.5))

tree.links.new(translation.outputs['Color'], combine.inputs['Translation'])
near(center(render('matrix_rotation_translation')), (0.125, 0.5, 0.5))

rotation = tree.nodes.new('FunctionNodeEulerToRotation')
euler = tree.nodes.new('ShaderNodeRGB')
euler.outputs['Color'].default_value = (0, 0, math.pi / 2, 1)
tree.links.new(euler.outputs['Color'], rotation.inputs['Euler'])
tree.links.new(rotation.outputs['Rotation'], rotation_instance.inputs['Rotation'])
near(center(render('matrix_dynamic_rotation')), (0.125, 0.5, 0.5))

switch = tree.nodes.new('GeometryNodeSwitch')
switch.input_type = 'MATRIX'
condition = tree.nodes.new('ShaderNodeRGB')
tree.links.new(condition.outputs['Color'], switch.inputs['Switch'])
tree.links.new(instance.outputs['Matrix'], switch.inputs['True'])
tree.links.new(switch.outputs['Output'], point.inputs['Transform'])
condition.outputs['Color'].default_value = (0, 0, 0, 1)
near(center(render('matrix_switch_false')), (0.25, 0, 0.5))
condition.outputs['Color'].default_value = (1, 1, 1, 1)
near(center(render('matrix_switch_true')), (0.125, 0.5, 0.5))

# Converting a transform back to a rotation drops its translation.
rotate = tree.nodes.new('FunctionNodeRotateVector')
rotate.inputs['Vector'].default_value = (0.25, 0, 0.5)
tree.links.new(instance.outputs['Matrix'], rotate.inputs['Rotation'])
tree.links.new(rotate.outputs['Vector'], emission.inputs['Color'])
near(center(render('matrix_to_rotation')), (0, 0.25, 0.5))

# Rotation to Matrix preserves the rotation and introduces no translation.
tree.links.new(rotation_instance.outputs['Rotation'], point.inputs['Transform'])
tree.links.new(point.outputs['Vector'], emission.inputs['Color'])
near(center(render('rotation_to_matrix')), (0, 0.25, 0.5))

rotation_switch = tree.nodes.new('GeometryNodeSwitch')
rotation_switch.input_type = 'ROTATION'
tree.links.new(condition.outputs['Color'], rotation_switch.inputs['Switch'])
tree.links.new(rotation_instance.outputs['Rotation'], rotation_switch.inputs['True'])
tree.links.new(rotation_switch.outputs['Output'], rotate.inputs['Rotation'])
tree.links.new(rotate.outputs['Vector'], emission.inputs['Color'])
near(center(render('rotation_switch_true')), (0, 0.25, 0.5))
condition.outputs['Color'].default_value = (0, 0, 0, 1)
near(center(render('rotation_switch_false')), (0.25, 0, 0.5))

mix = tree.nodes.new('ShaderNodeMix')
mix.data_type = 'ROTATION'
inputs = {socket.identifier: socket for socket in mix.inputs}
outputs = {socket.identifier: socket for socket in mix.outputs}
inputs['Factor_Float'].default_value = 0.5
tree.links.new(rotation.outputs['Rotation'], inputs['B_Rotation'])
tree.links.new(outputs['Result_Rotation'], rotate.inputs['Rotation'])
diagonal = 0.25 * math.sqrt(0.5)
near(center(render('rotation_mix')), (diagonal, diagonal, 0.5))

print('SHADER_TRANSFORM_SOCKETS_OK', flush=True)
