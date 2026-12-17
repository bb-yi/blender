# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Conflicting feedback must be rejected before allocating a pass target."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material
from material_compat_test_utils import OUT, background_child, bpy, center, near, render, scene

if '--invalid-child' not in sys.argv:
    log = background_child(Path(__file__).resolve(), ['--invalid-child'],
                           ['--log', 'eevee.filter_graph', '--log-level', 'debug'])
    (OUT / 'validation.log').write_text(log, encoding='utf-8')
    assert 'feedback' in log, log
    assert 'cannot be nested' in log, log
    assert 'outside the Repeat Zone' in log, log
    assert 'Texture allocation:' not in log, log
    print('FILTER_REPEAT_VALIDATION_OK', flush=True)
else:
    s, _, _ = scene()
    mat = bpy.data.materials.new('Invalid feedback')
    mat.eevee_domain = 'FILTER'
    tree = mat.node_tree
    tree.nodes.clear()
    inputs = tree.nodes.new('ShaderNodeFilterGraphInput')
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    output = tree.nodes.new('ShaderNodeOutputFilter')
    tree.links.new(inputs.outputs[0], sample.inputs[0])
    tree.links.new(sample.outputs[0], output.inputs[0])
    graph, body, stage = attach_filter_material(mat, scene_socket='Color Image')
    source = body.inputs[0].links[0].from_socket
    begin = graph.nodes.new('GeometryNodeRepeatInput')
    end = graph.nodes.new('GeometryNodeRepeatOutput')
    begin.pair_with_output(end)
    graph.links.new(source, begin.inputs[1])
    graph.links.new(begin.outputs[1], body.inputs[0])
    graph.links.new(body.outputs[0], end.inputs[0])
    graph.links.new(end.outputs[0], stage.inputs[0])
    body.resolution_scale = .5
    near(center(render('wrong_size')), [0, 0, 0])
    body.resolution_scale = 1
    body.format = 'R16F'
    near(center(render('wrong_format')), [0, 0, 0])
    body.format = 'RGBA16F'
    graph.links.new(body.outputs[0], stage.inputs[0])
    near(center(render('escape')), [0, 0, 0])
    graph.links.new(end.outputs[0], stage.inputs[0])
    nested_input = graph.nodes.new('GeometryNodeRepeatInput')
    nested_output = graph.nodes.new('GeometryNodeRepeatOutput')
    nested_input.pair_with_output(nested_output)
    graph.links.new(begin.outputs[1], nested_input.inputs[1])
    graph.links.new(nested_input.outputs[1], body.inputs[0])
    graph.links.new(body.outputs[0], nested_output.inputs[0])
    graph.links.new(nested_output.outputs[0], end.inputs[0])
    near(center(render('nested')), [0, 0, 0])
