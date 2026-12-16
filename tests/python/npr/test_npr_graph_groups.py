# SPDX-License-Identifier: GPL-2.0-or-later
"""Each call of a graph group supplies its own pass parameters and extension radius."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import check, kernel, make_graph, make_pass_tree, render, scene_setup


def main():
    material = scene_setup()
    graph, start, end = make_graph(material)
    group = bpy.data.node_groups.new('Shared stage', 'NPRGraphNodeTree')
    for name, kind in [('Image', 'Image'), ('Offset', 'Vector'), ('Radius', 'Int')]:
        group.interface.new_socket(name=name, in_out='INPUT', socket_type='NodeSocket' + kind)
    group.interface.new_socket(name='Image', in_out='OUTPUT', socket_type='NodeSocketImage')
    source = group.nodes.new('NodeGroupInput')
    target = group.nodes.new('NodeGroupOutput')
    extend = group.nodes.new('NPRGraphNodeImageExtend')
    group.links.new(source.outputs['Image'], extend.inputs['Image'])
    group.links.new(source.outputs['Radius'], extend.inputs['Radius'])
    stage = group.nodes.new('NPRGraphNodePass')
    stage.node_tree = kernel()
    group.links.new(extend.outputs['Image'], stage.inputs['Image'])
    reroute = group.nodes.new('NodeReroute')
    group.links.new(source.outputs['Offset'], reroute.inputs[0])
    group.links.new(reroute.outputs[0], stage.inputs['Offset'])
    group.links.new(stage.outputs['Image'], target.inputs['Image'])

    previous = start
    for axis in [(1, 0, 0), (0, 1, 0)]:
        node = graph.nodes.new('NPRGraphNodeGroup')
        node.node_tree = group
        node.inputs['Offset'].default_value = axis
        node.inputs['Radius'].default_value = 0
        graph.links.new(previous.outputs['Image'], node.inputs['Image'])
        previous = node
    graph.links.new(previous.outputs[0], end.inputs[0])
    check('Grouped XY', render(), [[.0625, .125, .0625], [.125, .25, .125], [.0625, .125, .0625]])
    previous.mute = True
    check('Muted Y', render(), [[0, 0, 0], [.25, .5, .25], [0, 0, 0]])
    previous.mute = False
    previous.inputs['Offset'].default_value = (0, 0, 0)
    check('Zero Y', render(), [[0, 0, 0], [.25, .5, .25], [0, 0, 0]])

    bpy.context.object.scale = (.25, .25, 1)
    band_slice = slice(32 * 64 + 40, 32 * 64 + 45)
    background = render()[band_slice]
    tree = make_pass_tree('Band')
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    tree.links.new(info.outputs['Is Extended'], tree.nodes['NPR Output'].inputs['Color'])
    stage.node_tree = tree
    for radius in (3, 1, 0):
        previous.inputs['Radius'].default_value = radius
        pixels = render()
        band = pixels[band_slice]
        assert band == [1] * radius + background[radius:], (radius, band, background)
    print('NPR_GRAPH_GROUPS_OK')


if __name__ == '__main__':
    main()
