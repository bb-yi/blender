# SPDX-License-Identifier: GPL-2.0-or-later
"""Check material ownership, per-instance sockets and shared NPR asset persistence."""
import os
import tempfile

import bpy


def make_pass_tree(name):
    tree = bpy.data.node_groups.new(name, 'ShaderNodeTree')
    tree.interface.new_socket(name='Image', in_out='INPUT', socket_type='NodeSocketImage')
    tree.interface.new_socket(name='Offset', in_out='INPUT', socket_type='NodeSocketVector')
    source = tree.nodes.new('ShaderNodeNPR_PassInput')
    output = tree.nodes.new('ShaderNodeNPR_Output')
    tree.links.new(source.outputs['Image'], output.inputs['Color'])
    return tree


def make_graph(material):
    graph = bpy.data.node_groups.new('NPR Graph', 'NPRGraphNodeTree')
    material.node_tree.nodes['Material Output'].nprtree = graph
    assert material.node_tree.nodes['Material Output'].nprtree == graph
    start = graph.nodes.new('NPRGraphNodeInput')
    end = graph.nodes.new('NPRGraphNodeOutput')
    graph.links.new(start.outputs[0], end.inputs[0])
    return graph, start, end


def test_interface():
    material = bpy.data.materials.new('Graph Material')
    graph, start, end = make_graph(material)
    tree = make_pass_tree('Shared kernel')
    previous = start
    for name, offset in [('X', (1, 0, 0)), ('Y', (0, 1, 0))]:
        node = graph.nodes.new('NPRGraphNodePass')
        node.name = name
        node.node_tree = tree
        node.inputs['Offset'].default_value = offset
        graph.links.new(previous.outputs['Image'], node.inputs['Image'])
        previous = node
    graph.links.new(previous.outputs[0], end.inputs[0])
    x, y = graph.nodes['X'], graph.nodes['Y']
    offset = x.inputs['Offset']
    ref = tree.interface.new_socket(name='Other', in_out='INPUT', socket_type='NodeSocketImage')
    assert x.reference == 'AUTO' and x.resolution == 'INPUT'
    y.reference = ref.identifier
    y.resolution = 'SCREEN'
    path = offset.path_from_id('default_value')
    assert offset.keyframe_insert('default_value', index=0, frame=1)
    offset.default_value[0] = 3
    assert offset.keyframe_insert('default_value', index=0, frame=3)
    offset.default_value[0] = 1
    y.inputs['Offset'].driver_add('default_value', 1).driver.expression = 'frame'
    ref.name = 'Guide'
    tree.interface.items_tree['Offset'].name = 'Direction'
    tree.interface.move(tree.interface.items_tree['Direction'], 0)
    tree.interface.new_socket(name='Mask', in_out='OUTPUT', socket_type='NodeSocketImage')
    assert x.inputs['Direction'].path_from_id('default_value') == path, path
    assert graph.path_resolve(path)[0] == 1
    assert graph.nodes['Y'].outputs['Mask']
    assert tree.nodes['NPR Output'].inputs['Mask']
    assert graph.nodes['Y'].inputs['Image'].links[0].from_node == graph.nodes['X']
    bpy.context.object.data.materials.clear()
    bpy.context.object.data.materials.append(material)
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, 'graph.blend')
        bpy.ops.wm.save_as_mainfile(filepath=path)
        bpy.ops.wm.open_mainfile(filepath=path)
        graph = bpy.data.materials['Graph Material'].node_tree.nodes['Material Output'].nprtree
        x, y = graph.nodes['X'], graph.nodes['Y']
        assert x.node_tree == y.node_tree == bpy.data.node_groups['Shared kernel']
        assert tuple(x.inputs['Direction'].default_value) == (1, 0, 0)
        assert tuple(y.inputs['Direction'].default_value) == (0, 1, 0)
        assert y.inputs['Image'].links[0].from_node == x
        assert y.reference == y.inputs['Guide'].identifier and y.resolution == 'SCREEN'
        bpy.context.scene.frame_set(3)
        assert x.inputs['Direction'].default_value[0] == 3
        assert y.inputs['Direction'].default_value[1] == 3
    print('NPR_GRAPH_INTERFACE_OK')


if __name__ == '__main__':
    test_interface()
