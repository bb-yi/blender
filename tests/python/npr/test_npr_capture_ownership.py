# SPDX-License-Identifier: GPL-2.0-or-later
"""Check per-material coverage of linked meshes after object and camera changes."""
import math
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import capture_tree, render, scene_setup
from test_npr_capture_sources import rectangles


def main():
    material = scene_setup()
    bpy.context.scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    obj = bpy.context.object
    mesh = obj.data
    rectangles(obj, [(10, 12, 18, 22, 0), (18, 12, 26, 22, 0), (32, 12, 39, 22, 0)])
    material.node_tree.links.remove(material.node_tree.nodes['Emission'].inputs['Color'].links[0])
    for index, energy in enumerate((.125, .375, .625)):
        if index:
            mesh.materials.append(material.copy())
        emission = mesh.materials[index].node_tree.nodes['Emission']
        emission.inputs['Color'].default_value = (energy, 0, 0, 1)
        mesh.polygons[index].material_index = index
    tree = capture_tree(material, 3)
    mesh.materials[1].node_tree.nodes['Material Output'].nprtree = tree
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    mix = tree.nodes.new('ShaderNodeMixRGB')
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    tree.links.new(tree.nodes['Image Extend'].outputs[0], sample.inputs[0])
    tree.links.new(info.outputs['Is Extended'], mix.inputs[0])
    tree.links.new(sample.outputs[0], mix.inputs[1])
    tree.links.new(info.outputs['Distance'], mix.inputs[2])
    tree.links.new(mix.outputs[0], tree.nodes['NPR Output'].inputs[0])
    linked = obj.copy()
    bpy.context.scene.collection.objects.link(linked)
    linked.location.y = 24 / 32
    for camera_x, instance_x in ((0, 0), (4, 9), (11, -3)):
        bpy.context.scene.camera.location.x = camera_x / 32
        linked.location.x = instance_x / 32
        result = render()
        for i, value in enumerate(result):
            y = i // 64
            x = i % 64 + camera_x
            if y >= 29:
                y -= 24
                x -= instance_x
            distance = math.hypot(max(10 - x, x - 25, 0), max(12 - y, y - 21, 0))
            expected = 0
            if distance == 0:
                expected = .125 if x < 18 else .375
            elif distance <= 3:
                expected = distance
            elif 32 <= x < 39 and 12 <= y < 22:
                expected = .625
            assert abs(value - expected) < .005, (camera_x, instance_x, i % 64, i // 64, value, expected)
    print('NPR_CAPTURE_OWNERSHIP_OK')


if __name__ == '__main__':
    main()
