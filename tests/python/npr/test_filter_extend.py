# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check masked color extension on an odd non-square grid."""

from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import new_filter_graph
from material_compat_test_utils import OUT, bpy, near, render, scene

s, _, _ = scene()
w, h = 35, 23
s.render.resolution_x, s.render.resolution_y = w, h
graph = new_filter_graph(s)
stage = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
stage.execution_stage = 'BEFORE_COMPOSITE'
stage.is_active_output = True
y, x = np.mgrid[:h, :w]
cx, cy = w // 2, h // 2


def image(name, r, g=0, b=0):
    pixels = np.empty((h, w, 4), dtype=np.float32)
    for i, value in enumerate([r, g, b, 1]):
        pixels[:, :, i] = value
    data = bpy.data.images.new(name, width=w, height=h, float_buffer=True)
    data.pixels.foreach_set(pixels.ravel())
    data.update()
    data.pack()
    texture = graph.nodes.new('EeveeFilterGraphNodeImageTexture')
    texture.image = data
    return texture.outputs[0]


def result(n, label, socket=0):
    graph.links.new(n.outputs[socket], stage.inputs[0])
    values = render(label)
    assert values.shape == (h, w, 4)
    return values[:, :, :3]


point = (x == cx) & (y == cy)
impulse = image('Point', point)
extend = graph.nodes.new('EeveeFilterGraphNodeExtend')
graph.links.new(image('Pigment', point * .25, point * .5, point * .75), extend.inputs['Image'])
graph.links.new(impulse, extend.inputs['Mask'])
extend.inputs['Distance'].default_value = 3
values = result(extend, 'extended')
near(values[cy, cx + 3], [.25, .5, .75])
near(values[cy, cx + 4], [0, 0, 0])
graph.links.new(image('Empty', 0), extend.inputs['Mask'])
near(result(extend, 'empty'), np.zeros_like(values) + point[:, :, None] * [.25, .5, .75])
graph.links.new(impulse, extend.inputs['Mask'])
path = str(OUT / 'extend.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
near(render('reopened')[:, :, :3], values)
print('FILTER_EXTEND_OK', flush=True)
