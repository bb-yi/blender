# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Resolve exact 4K boundary coordinates into source colors alongside two native grids."""

from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import OUT, bpy, glsl, near, scene

s, _, emission = scene()
s.render.resolution_x, s.render.resolution_y = 3840, 2160
emission.inputs[0].default_value = (.25, .5, .75, 1)
source = bpy.data.materials.new('Pixel columns')
source.eevee_domain = 'FILTER'
tree = source.node_tree
tree.nodes.clear()
info = tree.nodes.new('ShaderNodeFilterPassInfo')
columns = glsl(tree, """
vec4 columns(vec3 p) {
  return vec4(p.x == 3073.0 ? 1.0 : 0.0, p.x == 3073.0 ? 0.625 : 0.0, 0.0, 1.0);
}
""", 'columns')
tree.links.new(info.outputs['Pixel'], columns.inputs['p'])
out = tree.nodes.new('ShaderNodeOutputFilter')
tree.links.new(columns.outputs[0], out.inputs[0])
graph, producer, stage = attach_filter_material(source)
producer.format = 'RG16F'
sdf = graph.nodes.new('EeveeFilterGraphNodeMaskToSDF')
graph.links.new(producer.outputs[0], sdf.inputs['Mask'])

mat = bpy.data.materials.new('Nearest color')
mat.eevee_domain = 'FILTER'
tree = mat.node_tree
tree.nodes.clear()
params = tree.nodes.new('ShaderNodeFilterGraphInput')
for name in ['Nearest', 'Noise', 'Paper', 'Scene']:
    params.interface_items.new(name)
refresh_tree(tree)
decode = graph.nodes.new(producer.bl_idname)
decode.material = mat
decode.sampling_mode = 'NATIVE'
refresh_tree(graph)
graph.links.new(producer.outputs[0], decode.inputs[0])
graph.links.new(sdf.outputs['Nearest Pixel'], decode.inputs['Nearest'])
scene_input = graph.nodes.new('EeveeFilterGraphNodeSceneColor')
graph.links.new(scene_input.outputs[0], decode.inputs['Scene'])
graph.links.new(decode.outputs[0], stage.inputs[0])


def sample(name, coord=None):
    node = tree.nodes.new('ShaderNodeNPR_ImageSample')
    node.offset_type = 'FETCH' if coord else 'PIXEL'
    tree.links.new(params.outputs[name], node.inputs[0])
    if coord:
        tree.links.new(coord, node.inputs[1])
    return node.outputs[0]


expected = [.625]
colors = {'nearestColor': sample('Image', sample('Nearest')), 'stageColor': sample('Scene')}
rng = np.random.default_rng(839)
for label, size in [('Noise', 256), ('Paper', 1024)]:
    values = rng.standard_normal((size, size))
    if label == 'Noise':
        # Blue noise spectrum from the magnitude of spatial frequency.
        f = np.fft.fftfreq(size)
        scale = np.hypot(f[:, None], f[None, :])
        values = np.fft.ifft2(np.fft.fft2(values) * scale).real
    values = np.clip(.5 + values / 6, 0, 1)
    pixels = np.ones((size, size, 4), dtype=np.float32)
    pixels[:, :, 0] = values
    image = bpy.data.images.new(label, width=size, height=size, float_buffer=True)
    image.pixels.foreach_set(pixels.ravel())
    image.update()
    texture = graph.nodes.new('EeveeFilterGraphNodeImageTexture')
    texture.image = image
    graph.links.new(texture.outputs[0], decode.inputs[label])
    coord = tree.nodes.new('ShaderNodeCombineXYZ')
    x, y = size - 7, size - 21
    coord.inputs[0].default_value, coord.inputs[1].default_value = x, y
    colors[label.lower() + 'Value'] = sample(label, coord.outputs[0])
    expected.append(values[y, x])
expected[2] *= .75
combine = glsl(tree, """
vec4 decode(vec4 nearestColor, vec4 stageColor, vec4 noiseValue, vec4 paperValue) {
  return vec4(nearestColor.g, noiseValue.r, paperValue.r * stageColor.b, 1.0);
}
""", 'decode')
for key, value in colors.items():
    tree.links.new(value, combine.inputs[key])
output = tree.nodes.new('ShaderNodeOutputFilter')
tree.links.new(combine.outputs[0], output.inputs[0])
s.render.filepath = str(OUT / 'boundary_4k.exr')
bpy.ops.render.render(write_still=True)
result = bpy.data.images.load(s.render.filepath, check_existing=False)
assert tuple(result.size) == (3840, 2160)
for x, y in [(1, 1), (1501, 1225), (3073, 48), (3838, 2158)]:
    idx = (y * 3840 + x) * 4
    near(result.pixels[idx:idx + 3], expected)
print('FILTER_4K_OK', expected, flush=True)
