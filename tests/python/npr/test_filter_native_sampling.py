# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Fetch source pixels from two different grids in one Filter Pass."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, center, near, render, scene

s, _, _ = scene()
material = bpy.data.materials.new('Source pixels')
material.eevee_domain = 'FILTER'
tree = material.node_tree
tree.nodes.clear()
params = tree.nodes.new('ShaderNodeFilterGraphInput')
params.interface_items.new('Other')
refresh_tree(tree)
output = tree.nodes.new('ShaderNodeOutputFilter')
output.inputs['Alpha'].default_value = 1
add = tree.nodes.new('ShaderNodeVectorMath')
add.operation = 'ADD'
tree.links.new(add.outputs[0], output.inputs['Color'])
graph, node, stage = attach_filter_material(material)
for i, (w, h, x, y) in enumerate([(31, 19, 20, 9), (99, 67, 71, 43)]):
    image = bpy.data.images.new(f'Grid {i}', width=w, height=h, float_buffer=True)
    pixels = [0.0] * (4 * w * h)
    pixels[4 * (x + w * y) + i] = .75
    image.pixels[:] = pixels
    image.update()
    texture = graph.nodes.new('EeveeFilterGraphNodeImageTexture')
    texture.image = image
    graph.links.new(texture.outputs[0], node.inputs[i])
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'UV'
    coord = tree.nodes.new('ShaderNodeCombineXYZ')
    coord.inputs[0].default_value = (x + .5) / w
    coord.inputs[1].default_value = (y + .5) / h
    tree.links.new(coord.outputs[0], sample.inputs[1])
    tree.links.new(params.outputs[i], sample.inputs[0])
    tree.links.new(sample.outputs[0], add.inputs[i])
near(center(render('fetch')), [.75, .75, 0])

# Exceed the number of direct sampler bindings. The last two grids have different
# extents and use exact coordinates above the half-float integer range.
for i in range(4):
    params.interface_items.new(f'Grid {i + 2}')
refresh_tree(tree)
refresh_tree(graph)
for i in range(2, 6):
    w, h = 3075 + i * 5, 5 + i
    image = bpy.data.images.new(f'Grid {i}', width=w, height=h, float_buffer=True)
    pixels = [0.0] * (4 * w * h)
    x, y = 3073, h - 1
    pixels[4 * (x + w * y) + 2] = .125
    pixels[4 * (x + w * y) + 3] = 1
    image.pixels[:] = pixels
    image.update()
    texture = graph.nodes.new('EeveeFilterGraphNodeImageTexture')
    texture.image = image
    graph.links.new(texture.outputs[0], node.inputs[i])
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'UV'
    coord = tree.nodes.new('ShaderNodeCombineXYZ')
    coord.inputs[0].default_value = (x + .5) / w
    coord.inputs[1].default_value = (y + .5) / h
    tree.links.new(coord.outputs[0], sample.inputs[1])
    tree.links.new(params.outputs[i], sample.inputs[0])
    more = tree.nodes.new('ShaderNodeVectorMath')
    more.operation = 'ADD'
    tree.links.new(add.outputs[0], more.inputs[0])
    tree.links.new(sample.outputs[0], more.inputs[1])
    add = more
tree.links.new(add.outputs[0], output.inputs['Color'])
near(center(render('packed_grids')), [.75, .75, .5])
print('FILTER_NATIVE_SAMPLING_OK', flush=True)
