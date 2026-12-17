# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check two simultaneous image states, per-iteration gain and bounded pool use."""

import sys
from pathlib import Path
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import OUT, background_child, bpy, center, near, render, scene


def make_graph():
    s, _, emission = scene()
    emission.inputs['Color'].default_value = (.125, .25, .5, 1)
    mat = bpy.data.materials.new('Increase red')
    mat.eevee_domain = 'FILTER'
    tree = mat.node_tree
    tree.nodes.clear()
    params = tree.nodes.new('ShaderNodeFilterGraphInput')
    params.interface_items.new('Gain').socket_type = 'FLOAT'
    refresh_tree(tree)
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    tree.links.new(params.outputs['Image'], sample.inputs['Image'])
    add = tree.nodes.new('ShaderNodeVectorMath')
    add.operation = 'ADD'
    xyz = tree.nodes.new('ShaderNodeCombineXYZ')
    tree.links.new(params.outputs['Gain'], xyz.inputs[0])
    tree.links.new(sample.outputs[0], add.inputs[0])
    tree.links.new(xyz.outputs[0], add.inputs[1])
    output = tree.nodes.new('ShaderNodeOutputFilter')
    output.inputs['Alpha'].default_value = 1
    tree.links.new(add.outputs[0], output.inputs['Color'])
    graph, first, stage = attach_filter_material(mat, scene_socket='Color Image')
    src = first.inputs['Image'].links[0].from_socket
    begin = graph.nodes.new('GeometryNodeRepeatInput')
    end = graph.nodes.new('GeometryNodeRepeatOutput')
    begin.pair_with_output(end)
    end.repeat_items.clear()
    for kind, name in [('IMAGE', 'A'), ('IMAGE', 'B'), ('FLOAT', 'Gain')]:
        end.repeat_items.new(kind, name)
    refresh_tree(graph)
    second = graph.nodes.new(first.bl_idname)
    second.material = mat
    refresh_tree(graph)
    graph.links.new(src, begin.inputs['A'])
    graph.links.new(src, begin.inputs['B'])
    begin.inputs['Gain'].default_value = 1 / 256
    graph.links.new(begin.outputs['A'], first.inputs['Image'])
    graph.links.new(begin.outputs['Gain'], first.inputs['Gain'])
    graph.links.new(first.outputs[0], second.inputs['Image'])
    increment = graph.nodes.new('ShaderNodeMath')
    increment.operation = 'MULTIPLY'
    increment.inputs[1].default_value = 1 / 4096
    graph.links.new(begin.outputs['Iteration'], increment.inputs[0])
    graph.links.new(increment.outputs[0], second.inputs['Gain'])
    gain = graph.nodes.new('ShaderNodeMath')
    gain.operation = 'ADD'
    gain.inputs[1].default_value = 1 / 4096
    graph.links.new(begin.outputs['Gain'], gain.inputs[0])
    graph.links.new(gain.outputs[0], end.inputs['Gain'])
    # B holds the previous iteration's A, including when A changes in the same iteration.
    graph.links.new(begin.outputs['A'], end.inputs['B'])
    graph.links.new(second.outputs[0], end.inputs['A'])
    graph.links.new(end.outputs['A'], stage.inputs[0])
    return graph, begin, end, stage


def expected(n):
    return [.125 + n / 256 + n * (n - 1) / 4096, .25, .5]


if '--child' not in sys.argv:
    log = background_child(Path(__file__).resolve(), ['--child'],
                           ['--log', 'eevee.filter_graph', '--log-level', 'debug'])
    (OUT / 'repeat.log').write_text(log, encoding='utf-8')
    counts = [log.split(f'REPEAT_{n}_BEGIN')[1].split(f'REPEAT_{n}_END')[0].count(
        'Texture allocation:') for n in (16, 64)]
    print('REPEAT_ALLOCATIONS', counts, flush=True)
    assert 0 < counts[0] == counts[1] <= 8, counts
    print('FILTER_GRAPH_REPEAT_OK', flush=True)
else:
    graph, begin, end, stage = make_graph()
    results = {}
    for n in (0, 1, 2, 3, 16, 64):
        begin.inputs['Iterations'].default_value = n
        print(f'REPEAT_{n}_BEGIN', flush=True)
        results[n] = render(f'repeat_{n}')
        if n <= 16:
            near(center(results[n]), expected(n))
        print(f'REPEAT_{n}_END', flush=True)
    graph.links.new(end.outputs['B'], stage.inputs[0])
    results[63] = render('previous')
    begin.inputs['Iterations'].default_value = 0
    begin.inputs['Iterations'].keyframe_insert('default_value', frame=1)
    begin.inputs['Iterations'].default_value = 3
    begin.inputs['Iterations'].keyframe_insert('default_value', frame=4)
    bpy.context.scene.frame_set(1)
    near(center(render('repeat_zero')), expected(0))
    bpy.context.scene.frame_set(4)
    path = str(OUT / 'repeat.blend')
    bpy.ops.wm.save_as_mainfile(filepath=path)
    bpy.ops.wm.open_mainfile(filepath=path)
    near(center(render('repeat_reloaded')), expected(2))
    # Accumulated half-float rounding depends on the GPU backend. Compare the entire
    # image to the same 128 draws with explicit links and per-instance gains.
    graph = bpy.context.scene.eevee.filter_graph
    stage = next(n for n in graph.nodes if n.bl_idname == 'EeveeFilterGraphNodeStageOutput')
    src = next(n for n in graph.nodes if n.bl_idname == 'EeveeFilterGraphNodeSceneColor')
    previous = src.outputs['Color Image']
    for i in range(64):
        for gain in (1 / 256 + i / 4096, i / 4096):
            node = graph.nodes.new('EeveeFilterGraphNodeFilterMaterial')
            node.material = bpy.data.materials['Increase red']
            node.inputs['Gain'].default_value = gain
            graph.links.new(previous, node.inputs['Image'])
            previous = node.outputs[0]
        if i + 1 in results:
            graph.links.new(previous, stage.inputs[0])
            reference = render(f'unrolled_{i + 1}')
            np.testing.assert_array_equal(results[i + 1], reference)

    # Extend uses a separate read-only mask and preserves a uniform feedback image.
    graph.nodes.clear()
    canvas = graph.nodes.new('EeveeFilterGraphNodeCreateImage')
    canvas.format = 'RGBA32F'
    canvas.inputs['Value'].default_value = (.25, .5, .75, 1)
    begin = graph.nodes.new('GeometryNodeRepeatInput')
    end = graph.nodes.new('GeometryNodeRepeatOutput')
    begin.pair_with_output(end)
    graph.links.new(canvas.outputs[0], begin.inputs[1])
    extend = graph.nodes.new('EeveeFilterGraphNodeExtend')
    graph.links.new(begin.outputs[1], extend.inputs['Image'])
    graph.links.new(canvas.outputs[0], extend.inputs['Mask'])
    graph.links.new(extend.outputs[0], end.inputs[0])
    stage = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
    stage.execution_stage = 'BEFORE_COMPOSITE'
    stage.is_active_output = True
    graph.links.new(end.outputs[0], stage.inputs[0])
    for n in (0, 1, 3):
        begin.inputs['Iterations'].default_value = n
        near(center(render(f'native_body_{n}')), [.25, .5, .75])

    # Swap two numeric states, one of each type, with no GPU work in the loop.
    end.repeat_items.clear()
    for kind, label in [('INT', 'Count'), ('FLOAT', 'Gain'), ('BOOLEAN', 'Flag'),
                        ('VECTOR', 'Vector'), ('RGBA', 'Color')]:
        end.repeat_items.new(kind, label)
    refresh_tree(graph)
    begin.inputs['Iterations'].default_value = 1024
    begin.inputs['Count'].default_value = 1
    begin.inputs['Gain'].default_value = .25
    begin.inputs['Flag'].default_value = True
    begin.inputs['Vector'].default_value = (.125, .25, .375)
    begin.inputs['Color'].default_value = (.25, .5, .75, 1)
    for label in ('Count', 'Gain', 'Flag'):
        graph.links.new(begin.outputs[label], end.inputs[label])
    graph.links.new(begin.outputs['Vector'], end.inputs['Color'])
    graph.links.new(begin.outputs['Color'], end.inputs['Vector'])
    graph.links.new(end.outputs['Color'], canvas.inputs['Value'])
    canvas.format = 'RGBA16F'
    graph.links.new(canvas.outputs[0], stage.inputs[0])
    near(center(render('numeric_1024')), [.25, .5, .75])
    begin.inputs['Iterations'].default_value = 3
    near(center(render('numeric_3')), [.125, .25, .375])
