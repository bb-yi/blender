# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the real per-sample layer counts, including dead links and a single split component."""
import os
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import new_filter_graph
from material_compat_test_utils import OUT, background_child, bpy, render, scene

if '--measure' not in sys.argv:
    os.environ['BLENDER_FILTER_PROFILE'] = '1'
    log = background_child(Path(__file__).resolve(), ['--measure'])
    (OUT / 'demand.log').write_text(log, encoding='utf-8')
    counts = re.findall(r'FILTER_CHANNELS .*?split=(\w+) color=(\d+) value=(\d+)', log)
    samples = [tuple(map(int, entry)) for entry in counts]
    assert samples == [(0, 0, 0), (0, 0, 0), (0, 1, 0), (1, 1, 0), (0, 0, 0)], samples
    print('FILTER_CHANNEL_DEMAND_OK', samples)
else:
    s, _, _ = scene()
    layer = bpy.context.view_layer
    layer.use_pass_z = False
    graph = new_filter_graph(s)
    src = graph.nodes.new('EeveeFilterGraphNodeSceneColor')
    out = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
    out.execution_stage = 'BEFORE_COMPOSITE'
    out.is_active_output = True
    render('empty')
    dead = graph.nodes.new('EeveeFilterGraphNodeExtend')
    graph.links.new(src.outputs['Specular Indirect'], dead.inputs['Image'])
    graph.links.new(src.outputs['Shadow'], dead.inputs['Mask'])
    for channel in ['Color Image', 'Emission', 'Diffuse Direct', 'Color Image']:
        graph.links.new(src.outputs[channel], out.inputs['Image'])
        render(channel)
