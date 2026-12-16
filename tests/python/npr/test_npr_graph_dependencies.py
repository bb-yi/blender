# SPDX-License-Identifier: GPL-2.0-or-later
"""Render fan-out, a GLSL merge, pruned outputs, resolution changes and a local rectangle."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import check, kernel, make_graph, make_pass_tree, render, scene_setup


def merge_tree():
    tree = make_pass_tree('Merge')
    tree.interface.new_socket(name='Other', in_out='INPUT', socket_type='NodeSocketImage')
    source = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeNPR_PassInput')
    script = bpy.data.texts.new('merge.glsl')
    script.write('vec4 combine_inputs(vec4 a, vec4 b) { return 0.25 * a + 0.75 * b; }')
    fn = tree.nodes.new('ShaderNodeGLSLFunction')
    fn.script = script
    fn.function_name = 'combine_inputs'
    tree.interface_update(bpy.context)
    bpy.context.view_layer.update()
    for socket, argument in [('Image', 'a'), ('Other', 'b')]:
        sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
        tree.links.new(source.outputs[socket], sample.inputs[0])
        tree.links.new(sample.outputs[0], fn.inputs[argument])
    tree.links.new(fn.outputs['Result'], tree.nodes['NPR Output'].inputs['Color'])
    return tree


def main():
    material = scene_setup()
    graph, start, end = make_graph(material)

    def add(tree, image):
        node = graph.nodes.new('NPRGraphNodePass')
        node.node_tree = tree
        graph.links.new(image, node.inputs['Image'])
        return node

    shared = make_pass_tree('Split')
    shared.interface.new_socket(name='Secondary', in_out='OUTPUT', socket_type='NodeSocketImage')
    source = next(n for n in shared.nodes if n.bl_idname == 'ShaderNodeNPR_PassInput')
    sample = shared.nodes.new('ShaderNodeNPR_ImageSample')
    shared.links.new(source.outputs[0], sample.inputs[0])
    scale = shared.nodes.new('ShaderNodeVectorMath')
    scale.operation = 'SCALE'
    scale.inputs['Scale'].default_value = .5
    shared.links.new(sample.outputs[0], scale.inputs[0])
    shared.links.new(scale.outputs[0], shared.nodes['NPR Output'].inputs['Secondary'])
    split = add(shared, start.outputs[0])
    graph.links.new(split.outputs['Secondary'], end.inputs[0])
    check('Pruned primary', render(), [[0, 0, 0], [0, .5, 0], [0, 0, 0]])
    taps = kernel()
    x = add(taps, split.outputs[0])
    y = add(taps, split.outputs['Secondary'])
    x.inputs['Offset'].default_value = (1, 0, 0)
    y.inputs['Offset'].default_value = (0, 1, 0)
    merge = add(merge_tree(), x.outputs[0])
    graph.links.new(y.outputs[0], merge.inputs['Other'])
    graph.links.new(merge.outputs[0], end.inputs[0])
    check('Merge', render(), [[0, .09375, 0], [.0625, .3125, .0625], [0, .09375, 0]])
    # A second producer can retain its own sampling grid. Compare against independent
    # renders of each branch, with no merge or intermediate resampling step.
    y.scale = .5
    graph.links.new(x.outputs[0], end.inputs[0])
    horizontal = render()
    graph.links.new(y.outputs[0], end.inputs[0])
    vertical = render()
    graph.links.new(merge.outputs[0], end.inputs[0])
    mixed = render()
    error = max(abs(.25 * a + .75 * b - c) for a, b, c in zip(horizontal, vertical, mixed, strict=True))
    assert error < .002, error
    y.scale = 1
    # Three independent allocations, including a nonzero layer in the split image.
    tree = merge.node_tree
    tree.interface.new_socket(name='Third', in_out='INPUT', socket_type='NodeSocketImage')
    inputs = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeNPR_PassInput')
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    tree.links.new(inputs.outputs['Third'], sample.inputs[0])
    add_color = tree.nodes.new('ShaderNodeVectorMath')
    add_color.operation = 'ADD'
    color = tree.nodes['NPR Output'].inputs['Color']
    tree.links.new(color.links[0].from_socket, add_color.inputs[0])
    tree.links.new(sample.outputs[0], add_color.inputs[1])
    tree.links.new(add_color.outputs[0], color)
    graph.links.new(split.outputs['Secondary'], merge.inputs['Third'])
    check('Three producers', render(), [[0, .09375, 0], [.0625, .8125, .0625], [0, .09375, 0]])
    # The reference is half size, but both other branches and the final pass are full size.
    # Packing those branches onto the reference grid would blur the one-pixel impulse.
    x.scale = .5
    merge.scale = 2
    graph.links.new(x.outputs[0], end.inputs[0])
    horizontal = render()
    graph.links.new(y.outputs[0], end.inputs[0])
    vertical = render()
    graph.links.new(split.outputs['Secondary'], end.inputs[0])
    third = render()
    graph.links.new(merge.outputs[0], end.inputs[0])
    mixed = render()
    error = max(abs(.25 * a + .75 * b + c - v)
                for a, b, c, v in zip(horizontal, vertical, third, mixed, strict=True))
    print('Three grids', error, flush=True)
    assert error < .002, error
    x.scale = merge.scale = 1
    merge.region = 'EXTENDED_ONLY'
    merge.reference = merge.inputs['Other'].identifier
    check('Reference layer', render(), [[0, .125, 0], [0, .25, 0], [0, .125, 0]])
    merge.reference = 'AUTO'
    check('First layer', render(), [[0, 0, 0], [.25, .5, .25], [0, 0, 0]])
    graph.links.new(split.outputs[0], end.inputs[0])
    split.scale = .5
    response = render()
    assert abs(sum(response) - 1) < .005, sum(response)
    assert abs(response[2080] - .140625) < .005, response[2080]
    split.scale = 1
    plane = bpy.context.object
    plane.scale = (.5, .5, 1)
    plane.location.x = -.25
    plane.location.y = .125
    tex = next(n for n in material.node_tree.nodes if n.bl_idname == 'ShaderNodeTexImage')
    tex.image.scale(32, 32)
    pixels = [0, 0, 0, 1] * 1024
    pixels[2112:2115] = [1, 1, 1]
    tex.image.pixels[:] = pixels
    output = material.node_tree.nodes['Material Output']
    output.nprtree = None
    baseline = render()
    output.nprtree = graph
    local = render()
    assert local[36*64+24] == 1 and local == baseline, max(abs(a-b) for a, b in zip(local, baseline))
    print('NPR_GRAPH_DEPENDENCIES_OK')


if __name__ == '__main__':
    main()
