"""Compare EEVEE Object Transform pixels with evaluated Blender object matrices."""

import math
from pathlib import Path
import sys

import bpy
from mathutils import Vector

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, center, near, render, scene


scene_data, material, emission = scene()
plane = bpy.context.object
tree = material.node_tree
node = tree.nodes.new('ShaderNodeObjectTransform')
assert node.object is None
assert [(output.name, output.bl_idname) for output in node.outputs] == [
    ('Location', 'NodeSocketVector'), ('Rotation', 'NodeSocketRotation'),
    ('Scale', 'NodeSocketVector'), ('Object to World', 'NodeSocketMatrix'),
    ('World to Object', 'NodeSocketMatrix'), ('Model View', 'NodeSocketMatrix'),
    ('Model View Projection', 'NodeSocketMatrix')]
point = tree.nodes.new('FunctionNodeTransformPoint')
probe = Vector((.125, .25, .375))
point.inputs['Vector'].default_value = probe
rotate = tree.nodes.new('FunctionNodeRotateVector')
rotate.inputs['Vector'].default_value = probe
tree.links.new(node.outputs['Rotation'], rotate.inputs['Rotation'])
encode = tree.nodes.new('ShaderNodeVectorMath')
encode.operation = 'ADD'
offset = Vector((3, 3, 3))
encode.inputs[1].default_value = offset
tree.links.new(encode.outputs[0], emission.inputs['Color'])


def check(label, output, expected):
    tree.links.new(output, encode.inputs[0])
    near(center(render(label)), tuple(expected + offset))


def check_transform(label, obj):
    matrix = obj.evaluated_get(bpy.context.evaluated_depsgraph_get()).matrix_world.copy()
    location, rotation, scale = matrix.decompose()
    check(label + '_location', node.outputs['Location'], location)
    check(label + '_scale', node.outputs['Scale'], scale)
    check(label + '_rotation', rotate.outputs['Vector'], rotation @ probe)
    tree.links.new(node.outputs['Object to World'], point.inputs['Transform'])
    check(label + '_forward', point.outputs['Vector'], matrix @ probe)
    tree.links.new(node.outputs['World to Object'], point.inputs['Transform'])
    check(label + '_inverse', point.outputs['Vector'], matrix.inverted() @ probe)


plane.location = (.125, .25, .375)
plane.rotation_euler.z = math.pi / 2
plane.scale = (1.5, .75, 2)
check_transform('instance', plane)
parent = bpy.data.objects.new('Parent', None)
target = bpy.data.objects.new('Target', None)
scene_data.collection.objects.link(parent)
scene_data.collection.objects.link(target)
target.parent = parent
target.location = (.125, .25, .5)
target.rotation_euler.x = .4
target.scale = (.75, 1.5, 2)
parent.rotation_euler.z = .25
parent.keyframe_insert('location', frame=1)
parent.location = (.25, .125, .5)
parent.keyframe_insert('location', frame=2)
node.object = target
scene_data.frame_set(1)
check_transform('target', target)
scene_data.frame_set(2)
check('animated', node.outputs['Location'], target.matrix_world.translation)
target.scale.x *= -1
check_transform('mirrored', target)
parent.scale = (1.25, 1.5, .75)
matrix = target.evaluated_get(bpy.context.evaluated_depsgraph_get()).matrix_world.copy()
tree.links.new(node.outputs['Object to World'], point.inputs['Transform'])
check('sheared', point.outputs['Vector'], matrix @ probe)
tree.links.new(node.outputs['World to Object'], point.inputs['Transform'])
check('sheared_inverse', point.outputs['Vector'], matrix.inverted() @ probe)
check('before_save', node.outputs['Location'], matrix.translation)
path = str(OUT / 'object_transform.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
tree = bpy.data.materials['Probe'].node_tree
node = next(item for item in tree.nodes if item.bl_idname == 'ShaderNodeObjectTransform')
assert node.object == bpy.data.objects['Target']
near(center(render('reopened')), tuple(node.object.matrix_world.translation + offset))
node.object = None
near(center(render('cleared')), (3.125, 3.25, 3.375))
print('SHADER_OBJECT_TRANSFORM_OK', flush=True)
