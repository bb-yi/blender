# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check image operations using analytic signals on an odd non-square grid."""

from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import new_filter_graph, refresh_tree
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


def operation(name, source):
    n = graph.nodes.new('EeveeFilterGraphNode' + name)
    graph.links.new(source, n.inputs[0])
    return n


def result(n, label, socket=0):
    graph.links.new(n.outputs[socket], stage.inputs[0])
    values = render(label)
    assert values.shape == (h, w, 4)
    return values[:, :, :3]


point = (x == cx) & (y == cy)
impulse = image('Point', point)
step = image('Edge', x >= cx)
blur = operation('Blur', impulse)
blur.inputs['Radius'].default_value = 1
blur.mode = 'BOX'
box = result(blur, 'box')
near(box[cy, cx], [1 / 9, 0, 0])
near(box[cy + 1, cx + 1], [1 / 9, 0, 0])
assert abs(box[:, :, 0].sum() - 1) < .003
begin = graph.nodes.new('GeometryNodeRepeatInput')
end = graph.nodes.new('GeometryNodeRepeatOutput')
begin.pair_with_output(end)
graph.links.new(blur.outputs[0], begin.inputs[1])
loop = operation('Blur', begin.outputs[1])
loop.mode = 'BOX'
loop.inputs['Radius'].default_value = 1
graph.links.new(loop.outputs[0], end.inputs[0])
begin.inputs['Iterations'].default_value = 2
repeated = result(end, 'repeat_blur')
previous = blur
for _ in range(2):
    previous = operation('Blur', previous.outputs[0])
    previous.mode = 'BOX'
    previous.inputs['Radius'].default_value = 1
np.testing.assert_array_equal(repeated, result(previous, 'unrolled_blur'))
assert repeated[cy, cx, 0] < box[cy, cx, 0]
blur.mode = 'GAUSSIAN'
blur.inputs['Radius'].default_value = 3
gauss = result(blur, 'gaussian')[:, :, 0]
assert gauss[cy, cx] > gauss[cy, cx + 1] > gauss[cy, cx + 2] > 0
assert abs(gauss.sum() - 1) < .005
mixed = operation('Blur', blur.outputs[0])
mixed.inputs['Radius'].default_value = 2
mixed.mode = 'BOX'
combined = result(mixed, 'mixed_kernels')[:, :, 0]
near(combined[cy, cx], gauss[cy - 2:cy + 3, cx - 2:cx + 3].mean(), .0002)
assert abs(combined.sum() - 1) < .01

morph = operation('DilateErode', impulse)
morph.inputs['Distance'].default_value = 2
disk = result(morph, 'dilation')[:, :, 0]
near(disk, ((x - cx)**2 + (y - cy)**2 <= 4).astype(float))
morph.inputs['Distance'].default_value = -1
near(result(morph, 'erosion')[:, :, 0], np.zeros_like(x))
graph.links.new(image('Top edge', (x == cx) & (y == h - 1)), morph.inputs[0])
morph.inputs['Distance'].default_value = 2
near(result(morph, 'edge_disk')[:, :, 0], ((x - cx)**2 + (y - h + 1)**2 <= 4).astype(float))

bilateral = operation('BilateralBlur', step)
bilateral.inputs['Radius'].default_value = 1
bilateral.inputs['Threshold'].default_value = .1
near(result(bilateral, 'protected')[:, :, 0], (x >= cx).astype(float))
graph.links.new(image('Uniform guide', 1), bilateral.inputs['Guide'])
near(result(bilateral, 'unprotected')[cy, cx], [2 / 3, 0, 0])

gradient = operation('Gradient', image('Ramp', x / 64, x / 64, x / 64))
near(result(gradient, 'gradient', 'Gradient')[cy, cx], [1 / 64, 0, 0], .0002)
near(result(gradient, 'magnitude', 'Magnitude')[cy, cx, 0], 1 / 64, .0002)
gradient.mode = 'CENTRAL'
near(result(gradient, 'central', 'Gradient')[cy, cx], [1 / 64, 0, 0], .0002)
graph.links.new(image('Descending', 1 - x / 64, 1 - x / 64, 1 - x / 64), gradient.inputs[0])
# Encode signed components before the film clamps negative output.
mat = bpy.data.materials.new('Signed XY')
mat.eevee_domain = 'FILTER'
t = mat.node_tree
t.nodes.clear()
params = t.nodes.new('ShaderNodeFilterGraphInput')
sample = t.nodes.new('ShaderNodeNPR_ImageSample')
t.links.new(params.outputs[0], sample.inputs[0])
add = t.nodes.new('ShaderNodeVectorMath')
add.operation = 'ADD'
add.inputs[1].default_value = (.5, .5, 0)
t.links.new(sample.outputs[0], add.inputs[0])
out = t.nodes.new('ShaderNodeOutputFilter')
t.links.new(add.outputs[0], out.inputs[0])
encode = graph.nodes.new('EeveeFilterGraphNodeFilterMaterial')
encode.material = mat
refresh_tree(graph)
graph.links.new(gradient.outputs['Gradient'], encode.inputs[0])
near(result(encode, 'negative')[cy, cx], [.5 - 1 / 64, .5, 0], .0002)
tensor = operation('StructureTensor', step)
direction = result(tensor, 'direction', 'Direction')
assert abs(direction[cy, cx, 1]) > .99 and abs(direction[cy, cx, 0]) < .01
assert result(tensor, 'coherence', 'Coherence')[cy, cx, 0] > .99

directional = operation('DirectionalBlur', impulse)
directional.inputs['Distance'].default_value = 4
directional.inputs['Samples'].default_value = 5
stripe = result(directional, 'horizontal')[:, :, 0]
assert stripe[cy, cx + 2] > .1 and stripe[cy + 2, cx] == 0
graph.links.new(tensor.outputs['Direction'], directional.inputs['Field'])
stripe = result(directional, 'vertical')[:, :, 0]
assert stripe[cy + 1, cx] > .1 and stripe[cy, cx + 2] == 0

kuwahara = operation('Kuwahara', step)
kuwahara.inputs['Radius'].default_value = 2
for mode in ['CLASSIC', 'ANISOTROPIC']:
    kuwahara.mode = mode
    values = result(kuwahara, mode)
    near(values[cy, 4], [0, 0, 0])
    near(values[cy, w - 5], [1, 0, 0])
    assert values[cy, cx, 0] > .6
kuwahara.inputs['Smoothing'].default_value = 6
control = graph.nodes.new('FunctionNodeInputInt')
control.integer = 2
graph.links.new(control.outputs[0], kuwahara.inputs['Smoothing'])
kuwahara.mode = 'CLASSIC'
assert not kuwahara.inputs[2].enabled
kuwahara.mode = 'ANISOTROPIC'
assert kuwahara.inputs['Smoothing'].default_value == 6
assert kuwahara.inputs['Smoothing'].links[0].from_node == control

warp = operation('Warp', impulse)
graph.links.new(image('Offset', 3, 0), warp.inputs['Field'])
near(result(warp, 'displaced')[cy, cx + 3], [1, 0, 0])
warp.inputs['Scale'].default_value = -1
near(result(warp, 'reverse')[cy, cx - 3], [1, 0, 0])
warp.mode = 'UV'
graph.links.new(image('UV', (cx + .5) / w, (cy + .5) / h), warp.inputs['Field'])
near(result(warp, 'mapped')[:, :, 0], np.ones_like(x))
graph.links.new(image('Invalid UV', -1, -1), warp.inputs['Field'])
near(result(warp, 'invalid')[:, :, 0], np.zeros_like(x))
warp.mode = 'DISPLACE'
assert warp.inputs['Scale'].default_value == -1

extend = operation('Extend', image('Pigment', point * .25, point * .5, point * .75))
graph.links.new(impulse, extend.inputs['Mask'])
extend.inputs['Distance'].default_value = 3
values = result(extend, 'extended')
near(values[cy, cx + 3], [.25, .5, .75])
near(values[cy, cx + 4], [0, 0, 0])
graph.links.new(image('Empty', 0), extend.inputs['Mask'])
near(result(extend, 'empty'), np.zeros_like(values) + point[:, :, None] * [.25, .5, .75])
graph.links.new(impulse, extend.inputs['Mask'])
path = str(OUT / 'algorithms.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
near(render('reopened')[:, :, :3], values)
print('FILTER_ALGORITHMS_OK', flush=True)
