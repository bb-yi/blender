# SPDX-License-Identifier: GPL-2.0-or-later
"""Match a 12 px extension against the same silhouette made from real geometry."""
import os
from pathlib import Path

import bpy

from npr_capture_utils import capture_tree
from test_eevee_native_camera_fx_outputs import set_linear_location_animation

root = Path(os.environ.get('BLENDER_TEST_OUTPUT_DIR') or os.environ['TEMP'])
root.mkdir(exist_ok=True, parents=True)
unit = 40  # Pixels per world unit at the foreground depth.


def rect(name, width, height, y, z):
    bpy.ops.mesh.primitive_plane_add(size=2, location=(0, y / unit, z))
    obj = bpy.context.object
    obj.scale = (width / (unit * 2), height / (unit * 2), 1)
    obj.name = name
    mat = bpy.data.materials.new(name)
    obj.data.materials.append(mat)
    tree = mat.node_tree
    emit = tree.nodes.new('ShaderNodeEmission')
    emit.inputs[0].default_value = (0, 0, 0, 1)
    tree.links.new(emit.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    return obj, mat, tree, emit


def build():
    bpy.ops.object.select_all(action='SELECT')
    bpy.ops.object.delete()
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 320
    scene.render.resolution_y = 224
    scene.render.resolution_percentage = 100
    scene.render.film_transparent = False
    scene.render.use_compositing = False
    scene.render.use_motion_blur = False
    scene.render.motion_blur_shutter = .8
    scene.render.motion_blur_position = 'CENTER'
    scene.eevee.use_raytracing = False
    scene.eevee.use_shadows = False
    scene.eevee.use_outline = False
    scene.eevee.taa_samples = 32
    scene.view_settings.view_transform = 'Standard'
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    bpy.ops.object.camera_add(location=(0, 0, 6), rotation=(0, 0, 0))
    camera = bpy.context.object
    camera.data.lens = camera.data.sensor_width * 6 * unit / scene.render.resolution_x
    camera.data.sensor_fit = 'HORIZONTAL'
    scene.camera = camera
    rect('Back', 1400, 1000, 0, -6)
    extension, mat, _, _ = rect('Extend', 64, 56, 56, 0)
    tree = capture_tree(mat)
    grow = tree.nodes.new('ShaderNodeNPR_ImageExtend')
    grow.radius = 12
    tree.links.new(tree.nodes.new('ShaderNodeNPR_Input').outputs[0], grow.inputs[0])
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    tree.links.new(grow.outputs[0], info.inputs[0])
    color = tree.nodes.new('ShaderNodeCombineColor')
    tree.links.new(info.outputs['Is Extended'], color.inputs[0])
    tree.links.new(info.outputs['Is Surface'], color.inputs[1])
    tree.links.new(color.outputs[0], tree.nodes['NPR Output'].inputs[0])

    reference, _, tree, emit = rect('Real', 88, 80, -56, 0)
    sep = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(tree.nodes.new('ShaderNodeTexCoord').outputs['Generated'], sep.inputs[0])

    def op(kind, a, b=0):
        node = tree.nodes.new('ShaderNodeMath')
        node.operation = kind
        tree.links.new(a, node.inputs[0])
        node.inputs[1].default_value = b
        return node.outputs[0]

    x = op('ABSOLUTE', op('SUBTRACT', sep.outputs[0], .5))
    color = tree.nodes.new('ShaderNodeCombineColor')
    tree.links.new(op('GREATER_THAN', x, 32 / 88), color.inputs[0])
    tree.links.new(op('LESS_THAN', x, 32 / 88), color.inputs[1])
    tree.links.new(color.outputs[0], emit.inputs[0])
    return scene, camera, extension, reference


def move(which, scene, camera, extension, reference, speed=40):
    for obj in (camera, extension, reference):
        obj.animation_data_clear()
        obj.location.x = 0
        if (obj == camera) == (which == 'camera'):
            dx = speed * (1 if obj != camera else -1) * 12 / unit
            y, z = obj.location.yz
            set_linear_location_animation(obj, (-dx, y, z), (dx, y, z))
    scene.frame_set(13)
    bpy.context.view_layer.update()
