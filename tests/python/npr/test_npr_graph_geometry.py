# SPDX-License-Identifier: GPL-2.0-or-later
"""A converted NPR material keeps its geometry shader when local processing follows it."""
import json
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import make_pass_tree, render, scene_setup
from test_npr_graph_profile import descendants
from test_npr_graph_dependencies import merge_tree


def main():
    mat = scene_setup()
    obj = bpy.context.object
    obj.scale = (.5, .5, 1)
    scene = bpy.context.scene
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True
    original = render()
    tree = bpy.data.node_groups.new('Geometry color', 'ShaderNodeTree')
    rgb = tree.nodes.new('ShaderNodeRGB')
    rgb.outputs[0].default_value = (.375, .25, 0, 1)
    displace = tree.nodes.new('ShaderNodeNPR_ScreenDisplace')
    tree.links.new(rgb.outputs[0], displace.inputs['Image'])
    tree.links.new(displace.outputs[0], tree.nodes.new('ShaderNodeNPR_Output').inputs['Color'])
    output = mat.node_tree.nodes['Material Output']
    output.nprtree = tree
    baseline = render()
    assert baseline[2080] == .375 and original != baseline
    assert bpy.ops.node.npr_graph_new() == {'FINISHED'}
    graph = output.nprtree
    first = graph.nodes.active
    end = graph.nodes['NPR Graph Output']
    assert render() == baseline
    extend = graph.nodes.new('NPRGraphNodeImageExtend')
    extend.inputs['Radius'].default_value = 3
    graph.links.new(first.outputs[0], extend.inputs['Image'])
    graph.links.new(extend.outputs[0], end.inputs[0])
    extended = render()
    assert extended == baseline, ('extend', extended[2080], baseline[2080])
    local = graph.nodes.new('NPRGraphNodePass')
    local.node_tree = make_pass_tree('Read first pass')
    graph.links.new(extend.outputs[0], local.inputs['Image'])
    graph.links.new(local.outputs[0], end.inputs[0])
    assert render() == baseline
    frame, = json.loads(scene.eevee.performance_profiler_latest_frame)
    stages = [n['stage'] for n in descendants(frame['views'][0]['tree'])]
    assert 'Deferred.NPR' in stages and 'Deferred.NPRGraph' in stages, stages
    # The snapshot must stay distinct from the first pass, even after the geometry draw.
    local.region = 'GEOMETRY'
    scene_input = local.node_tree.nodes.new('ShaderNodeNPR_Input')
    local.node_tree.links.new(scene_input.outputs['Combined Color'], local.node_tree.nodes['NPR Output'].inputs[0])
    assert render() == original
    graph.links.new(first.outputs[0], end.inputs[0])
    assert render() == baseline
    frame, = json.loads(scene.eevee.performance_profiler_latest_frame)
    assert not any(n['stage'] == 'Deferred.NPRGraph' for n in descendants(frame['views'][0]['tree']))
    # Fan out the converted geometry shader into two local producers, then join them.
    branch = graph.nodes.new('NPRGraphNodePass')
    branch.node_tree = make_pass_tree('Transfer geometry')
    graph.links.new(first.outputs[0], branch.inputs['Image'])
    merge = graph.nodes.new('NPRGraphNodePass')
    merge.node_tree = merge_tree()
    graph.links.new(branch.outputs[0], merge.inputs['Image'])
    graph.links.new(local.outputs[0], merge.inputs['Other'])
    graph.links.new(merge.outputs[0], end.inputs[0])
    joined = render()
    for i, pixel in enumerate(joined):
        expected = .25 * baseline[i] + .75 * original[i]
        assert abs(pixel - expected) < .002, ('geometry fan-out', i, pixel, expected)
    # A direct Graph Input branch must still point at the pre-NPR snapshot.
    start = graph.nodes['NPR Graph Input']
    graph.links.new(start.outputs[0], merge.inputs['Other'])
    assert render() == joined
    group = bpy.data.node_groups.new('Grouped geometry', 'NPRGraphNodeTree')
    group.interface.new_socket(name='Image', in_out='OUTPUT', socket_type='NodeSocketImage')
    inner = group.nodes.new('NPRGraphNodePass')
    inner.node_tree = tree
    group.links.new(inner.outputs[0], group.nodes.new('NodeGroupOutput').inputs['Image'])
    call = graph.nodes.new('NPRGraphNodeGroup')
    call.node_tree = group
    graph.links.new(call.outputs[0], branch.inputs['Image'])
    assert render() == joined
    graph.links.new(call.outputs[0], end.inputs[0])
    assert render() == baseline
    print('NPR_GRAPH_GEOMETRY_OK')


if __name__ == '__main__':
    main()
