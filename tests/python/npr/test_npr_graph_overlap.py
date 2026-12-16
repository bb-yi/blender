# SPDX-License-Identifier: GPL-2.0-or-later
"""Check single compositing of overlapping extensions against the original background."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import make_graph, make_pass_tree, render, scene_setup


def band(material, intensity):
    graph, start, end = make_graph(material)
    previous = start
    for radius in (2, 4):
        extend = graph.nodes.new('NPRGraphNodeImageExtend')
        extend.inputs['Radius'].default_value = radius
        graph.links.new(previous.outputs[0], extend.inputs[0])
        previous = extend
    tree = make_pass_tree('Surface')
    color = tree.nodes.new('ShaderNodeRGB')
    color.outputs[0].default_value = (intensity, 0, 0, 1)
    output = tree.nodes['NPR Output']
    tree.links.new(color.outputs[0], output.inputs[0])
    output.inputs['Alpha'].default_value = .5
    node = graph.nodes.new('NPRGraphNodePass')
    node.node_tree = tree
    node.region = 'EXTENDED_ONLY'
    graph.links.new(previous.outputs[0], node.inputs[0])
    transfer = graph.nodes.new('NPRGraphNodePass')
    transfer.node_tree = make_pass_tree('Transfer RGBA')
    graph.links.new(node.outputs[0], transfer.inputs[0])
    graph.links.new(transfer.outputs[0], end.inputs[0])
    return output.inputs['Alpha'], transfer.node_tree


def main():
    material = scene_setup()
    left = bpy.context.object
    left.scale = (.25, .25, 1)
    left.location = (-.375, 0, .5)
    right = left.copy()
    right.data = left.data.copy()
    right.location = (.375, 0, 0)
    bpy.context.scene.collection.objects.link(right)
    right.data.materials[0] = material.copy()
    baseline = render()
    alpha, transfer = band(material, .75)
    band(right.data.materials[0], .25)
    for z, opacity, expected in [(.5, .5, .75), (-.5, .5, .25), (.5, 0, .25)]:
        left.location.z = z
        alpha.default_value = opacity
        pixels = render()
        for x in range(30, 34):
            index = 32 * 64 + x
            target = .5 * (expected + baseline[index])
            assert abs(pixels[index] - target) < .002, (z, opacity, x, pixels[index], target)
    # Inspect a pixel in the left band outside the competing right region.
    index = 32 * 64 + 9
    alpha.default_value = .5
    socket = transfer.nodes['NPR Output'].inputs['Alpha']
    for factor in (0, .5, 1):
        socket.default_value = factor
        value = render()[index]
        expected = .75 * .5 * factor + baseline[index] * (1 - .5 * factor)
        assert abs(value - expected) < .002, (factor, value, expected)
    override = transfer.nodes.new('ShaderNodeValue')
    override.outputs[0].default_value = .75
    transfer.links.new(override.outputs[0], socket)
    value = render()[index]
    expected = .75 * .75 + baseline[index] * .25
    assert abs(value - expected) < .002, (value, expected)
    print('NPR_GRAPH_OVERLAP_OK')


if __name__ == '__main__':
    main()
