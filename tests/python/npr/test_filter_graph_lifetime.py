# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""A chain needs two work textures, plus the branch retained for the final merge."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import OUT, background_child, bpy, center, near, render, scene

if '--child' not in sys.argv:
    log = background_child(Path(__file__).resolve(), ['--child'],
                           ['--log', 'eevee.filter_graph', '--log-level', 'debug'])
    (OUT / 'lifetime.log').write_text(log, encoding='utf-8')
    allocations = log.count('Texture allocation:')
    print('GRAPH_ALLOCATIONS', allocations, flush=True)
    assert 0 < allocations <= 5, allocations
else:
    s, _, emission = scene()
    emission.inputs['Color'].default_value = (.125, .25, .5, 1)
    mat = bpy.data.materials.new('Increment')
    mat.eevee_domain = 'FILTER'
    tree = mat.node_tree
    tree.nodes.clear()
    params = tree.nodes.new('ShaderNodeFilterGraphInput')
    params.interface_items.new('Branch')
    refresh_tree(tree)
    add = tree.nodes.new('ShaderNodeVectorMath')
    add.operation = 'ADD'
    for i in range(2):
        sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
        tree.links.new(params.outputs[i], sample.inputs[0])
        tree.links.new(sample.outputs[0], add.inputs[i])
    step = tree.nodes.new('ShaderNodeVectorMath')
    step.operation = 'ADD'
    step.inputs[1].default_value = (1 / 64, 0, 0)
    tree.links.new(add.outputs[0], step.inputs[0])
    output = tree.nodes.new('ShaderNodeOutputFilter')
    output.inputs['Alpha'].default_value = 1
    tree.links.new(step.outputs[0], output.inputs['Color'])
    graph, first, stage = attach_filter_material(mat, scene_socket='Color Image')
    last = first
    for i in range(15):
        node = graph.nodes.new(first.bl_idname)
        node.material = mat
        refresh_tree(graph)
        graph.links.new(last.outputs[0], node.inputs['Image'])
        last = node
    graph.links.new(first.outputs[0], last.inputs['Branch'])
    graph.links.new(last.outputs[0], stage.inputs[0])
    near(center(render('merge')), [.25 + 17 / 64, .5, 1])
