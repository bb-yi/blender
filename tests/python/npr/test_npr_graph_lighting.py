# SPDX-License-Identifier: GPL-2.0-or-later
"""Match local NPR lighting inputs to geometry shading, including propagated surface sources."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import make_graph, make_pass_tree, render, scene_setup


def main():
    mat = scene_setup()
    scene = bpy.context.scene
    scene.eevee.clamp_surface_indirect = 10
    scene.world.node_tree.nodes['Background'].inputs['Color'].default_value = (.6, .3, .2, 1)
    plane = bpy.context.object
    plane.scale = (.5, .5, 1)
    bpy.ops.object.light_add(type='SUN', location=(0, 0, 3))
    bpy.context.object.data.energy = 2
    output = mat.node_tree.nodes['Material Output']
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (.65, .25, .15, 1)
    bsdf.inputs['Roughness'].default_value = .45
    mat.node_tree.links.new(bsdf.outputs[0], output.inputs['Surface'])
    graph, start, end = make_graph(mat)
    extend = graph.nodes.new('NPRGraphNodeImageExtend')
    extend.inputs['Radius'].default_value = 3
    graph.links.new(start.outputs[0], extend.inputs['Image'])
    tree = make_pass_tree('Light components')
    npr = tree.nodes.new('ShaderNodeNPR_Input')
    stage = graph.nodes.new('NPRGraphNodePass')
    stage.node_tree = tree
    graph.links.new(extend.outputs[0], stage.inputs['Image'])
    graph.links.new(stage.outputs[0], end.inputs[0])
    for name in ('Diffuse Color', 'Diffuse Direct', 'Diffuse Indirect',
                 'Specular Color', 'Specular Direct', 'Specular Indirect'):
        tree.links.new(npr.outputs[name], tree.nodes['NPR Output'].inputs['Color'])
        output.nprtree = tree
        reference = render()
        output.nprtree = graph
        local = render()
        for y in range(16, 48):
            for x in range(13, 51):
                value = local[y * 64 + x]
                expected = reference[y * 64 + min(max(x, 16), 47)]
                assert abs(value - expected) <= .002 * max(1, expected), (name, x, y, value, expected)
        peak = max(reference[y * 64 + x] for y in range(16, 48) for x in range(16, 48))
        print(name, peak, flush=True)
        assert peak > .001, (name, peak)
    print('NPR_GRAPH_LIGHTING_OK')


if __name__ == '__main__':
    main()
