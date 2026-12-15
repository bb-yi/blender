# SPDX-License-Identifier: GPL-2.0-or-later
"""Image Extend changes the domain only. Compare the shaded band with Euclidean distance."""
import math
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import make_graph, make_pass_tree, render, scene_setup


def main():
    material = scene_setup()
    bpy.context.object.scale = (.25, .25, 1)
    before = render()
    graph, start, end = make_graph(material)
    extend = graph.nodes.new('NPRGraphNodeImageExtend')
    graph.links.new(start.outputs[0], extend.inputs[0])
    graph.links.new(extend.outputs[0], end.inputs[0])
    for radius in (0, 4):
        extend.inputs['Radius'].default_value = radius
        assert before == render(), 'Image Extend must preserve the rendered image'
    tree = make_pass_tree('Distance')
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    tree.links.new(info.outputs['Distance'], tree.nodes['NPR Output'].inputs['Color'])
    node = graph.nodes.new('NPRGraphNodePass')
    node.node_tree = tree
    node.region = 'EXTENDED_ONLY'
    graph.links.new(extend.outputs[0], node.inputs[0])
    graph.links.new(node.outputs[0], end.inputs[0])
    for radius in (4, 2, 0):
        extend.inputs['Radius'].default_value = radius
        result = render()
        for index, value in enumerate(result):
            x, y = index % 64, index // 64
            distance = math.hypot(max(24-x, x-39, 0), max(24-y, y-39, 0))
            expected = distance if 0 < distance <= radius else before[index]
            assert abs(value - expected) < .005, (x, y, value, expected)
    print('NPR_GRAPH_REGION_OK')


if __name__ == '__main__':
    main()
