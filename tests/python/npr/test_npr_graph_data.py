# SPDX-License-Identifier: GPL-2.0-or-later
"""Raw scalar and XY intermediate images must retain signed HDR data independently of alpha."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import make_graph, make_pass_tree, render, scene_setup


def main():
    material = scene_setup()
    graph, start, end = make_graph(material)
    producer = graph.nodes.new('NPRGraphNodePass')
    producer.node_tree = tree = make_pass_tree('Numeric image')
    output = tree.nodes['NPR Output']
    assert output.image_format == 'COLOR'
    output.inputs['Alpha'].default_value = 0
    value = tree.nodes.new('ShaderNodeCombineXYZ')
    for socket, number in zip(value.inputs, (-.75, 2.5, .625)):
        socket.default_value = number
    tree.links.new(value.outputs[0], output.inputs['Color'])
    graph.links.new(start.outputs[0], producer.inputs[0])
    consumer = graph.nodes.new('NPRGraphNodePass')
    consumer.node_tree = read = make_pass_tree('Read numeric image')
    source = next(n for n in read.nodes if n.bl_idname == 'ShaderNodeNPR_PassInput')
    sample = read.nodes.new('ShaderNodeNPR_ImageSample')
    read.links.new(source.outputs['Image'], sample.inputs[0])
    split = read.nodes.new('ShaderNodeSeparateXYZ')
    read.links.new(sample.outputs['Color'], split.inputs[0])
    # Encode the signed result before it reaches the final scene radiance clamp.
    bias = read.nodes.new('ShaderNodeMath')
    bias.operation = 'ADD'
    bias.inputs[1].default_value = 1
    read.links.new(bias.outputs[0], read.nodes['NPR Output'].inputs['Color'])
    graph.links.new(producer.outputs[0], consumer.inputs[0])
    graph.links.new(consumer.outputs[0], end.inputs[0])
    for kind, expected in [('VALUE', (-.75, 0, 0)), ('VECTOR_2D', (-.75, 2.5, 0)), ('COLOR', (0, 0, 0))]:
        output.image_format = kind
        for axis, reference in enumerate(expected):
            read.links.new(split.outputs[axis], bias.inputs[0])
            pixels = render()
            error = max(abs(v - 1 - reference) for v in pixels)
            print(kind, axis, pixels[2080], error, flush=True)
            assert error < .003, (kind, axis, pixels[2080], reference, error)
    print('NPR_GRAPH_DATA_OK')


if __name__ == '__main__':
    main()
