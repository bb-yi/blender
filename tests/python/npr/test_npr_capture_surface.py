# SPDX-License-Identifier: GPL-2.0-or-later
"""Local passes read interpolated mesh data at the original surface, including after extension."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import capture_tree, render, scene_setup, use_region_as_alpha


def main():
    mat = scene_setup()
    plane = bpy.context.object
    plane.scale = (.25, .25, 1)
    mesh = plane.data
    weight = mesh.attributes.new('Weight', 'FLOAT', 'POINT')
    for v, point in zip(mesh.vertices, weight.data):
        point.value = (v.co.y + 1) / 2
    tree = capture_tree(mat, 3)
    use_region_as_alpha(tree)
    uv = tree.nodes.new('ShaderNodeUVMap')
    uv.uv_map = mesh.uv_layers.active.name
    attribute = tree.nodes.new('ShaderNodeAttribute')
    attribute.attribute_name = 'Weight'
    add = tree.nodes.new('ShaderNodeVectorMath')
    add.operation = 'ADD'
    tree.links.new(uv.outputs[0], add.inputs[0])
    tree.links.new(attribute.outputs['Fac'], add.inputs[1])
    tree.links.new(add.outputs[0], tree.nodes['NPR Output'].inputs[0])
    for x_offset in (0, 5):
        plane.location.x = x_offset / 32
        pixels = render()
        for y in range(21, 43):
            for x in range(21, 43):
                sx, sy = min(39, max(x, 24)), min(39, max(y, 24))
                if (sx - x)**2 + (sy - y)**2 > 9:
                    continue
                expected = (sx + sy - 47) / 16
                value = pixels[y * 64 + x + x_offset]
                assert abs(value - expected) < .005, (x, y, x_offset, value, expected)
    geometry = tree.nodes.new('ShaderNodeNewGeometry')
    coordinates = tree.nodes.new('ShaderNodeTexCoord')
    separate = tree.nodes.new('ShaderNodeSeparateXYZ')
    for source, axis, expected in [(geometry.outputs['Position'], 0, 12.5 / 32),
                                    (coordinates.outputs['Object'], 0, 7.5 / 8),
                                    (geometry.outputs['Normal'], 2, 1)]:
        tree.links.new(source, separate.inputs[0])
        tree.links.new(separate.outputs[axis], tree.nodes['NPR Output'].inputs[0])
        pixels = render()
        for x in (44, 45, 46, 47):
            value = pixels[32 * 64 + x]
            assert abs(value - expected) < .005, (source.name, x, value, expected)
    print('NPR_CAPTURE_SURFACE_OK')


if __name__ == '__main__':
    main()
