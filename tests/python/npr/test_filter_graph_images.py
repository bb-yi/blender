# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify channel counts, initialization, image references and explicit resizing on the GPU."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import new_filter_graph
from material_compat_test_utils import bpy, center, near, render, scene

s, _, _ = scene()
graph = new_filter_graph(s)
create = graph.nodes.new('EeveeFilterGraphNodeCreateImage')
create.size_mode = 'FIXED'
create.inputs['Width'].default_value = 31
create.inputs['Height'].default_value = 17
create.inputs['Value'].default_value = (.125, .25, .5, 1)
resize = graph.nodes.new('EeveeFilterGraphNodeResize')
resize.inputs['Width'].default_value = 13
resize.inputs['Height'].default_value = 21
graph.links.new(create.outputs['Image'], resize.inputs['Image'])
stage = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
stage.execution_stage = 'BEFORE_COMPOSITE'
stage.is_active_output = True
graph.links.new(resize.outputs[0], stage.inputs['Image'])
for channels, expected in [('R', [.125, 0, 0]), ('RG', [.125, .25, 0]), ('RGBA', [.125, .25, .5])]:
    for precision in ['16F', '32F']:
        create.format = channels + precision
        near(center(render('create_' + create.format)), expected)
texture = graph.nodes.new('EeveeFilterGraphNodeImageTexture')
graph.links.new(texture.outputs[0], resize.inputs['Image'])
for i, color in enumerate([(.25, .5, .75), (.5, .125, .25)]):
    image = bpy.data.images.new(f'Generated {i}', width=11, height=7, float_buffer=True)
    image.generated_color = (*color, 1)
    texture.image = image
    # Generated color is specified in sRGB. Compare against Blender's scene-linear pixels.
    expected = image.pixels[:3]
    near(expected, [((c + .055) / 1.055) ** 2.4 for c in color])
    near(center(render(f'external_{i}')), expected)
print('FILTER_GRAPH_IMAGES_OK', flush=True)
