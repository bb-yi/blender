# SPDX-License-Identifier: GPL-2.0-or-later
"""Check geometry dispatch and measure local passes through EEVEE GPU queries."""
import json
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import make_graph, make_pass_tree, render, scene_setup


def descendants(node):
    yield node
    for child in node['children']:
        yield from descendants(child)


def profile(stage):
    settings = bpy.context.scene.eevee
    frame, = json.loads(settings.performance_profiler_latest_frame)
    nodes = list(descendants(frame['views'][0]['tree']))
    matches = [node for node in nodes if node['stage'] == stage]
    assert matches, (stage, [node['stage'] for node in nodes if 'Deferred' in node['stage']])
    assert all(node['gpu_calls'] and node['gpu_ms'] is not None for node in matches), matches
    return sum(node['gpu_ms'] for node in matches)


def main():
    material = scene_setup()
    scene = bpy.context.scene
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True
    direct = bpy.data.node_groups.new('Geometry', 'ShaderNodeTree')
    rgb = direct.nodes.new('ShaderNodeRGB')
    rgb.outputs[0].default_value = (.375, .25, 0, 1)
    direct.links.new(rgb.outputs[0], direct.nodes.new('ShaderNodeNPR_Output').inputs[0])
    material.node_tree.nodes['Material Output'].nprtree = direct
    before = render()
    assert before[2080] == .375
    assert bpy.ops.node.npr_graph_new() == {'FINISHED'}
    graph = material.node_tree.nodes['Material Output'].nprtree
    assert render() == before
    print('Geometry', profile('Deferred.NPR'), flush=True)
    graph, start, end = make_graph(material)
    tree = make_pass_tree('Transfer')
    previous = start
    for i in range(1, 33):
        node = graph.nodes.new('NPRGraphNodePass')
        node.node_tree = tree
        graph.links.new(previous.outputs[0], node.inputs[0])
        previous = node
        if i in (2, 8, 32):
            graph.links.new(node.outputs[0], end.inputs[0])
            result = render()
            assert result[2080] == 1 and sum(result) == 1
            print('NPR_GRAPH_PROFILE', i, profile('Deferred.NPRGraph'), flush=True)
    print('NPR_GRAPH_PROFILE_OK')


if __name__ == '__main__':
    main()
