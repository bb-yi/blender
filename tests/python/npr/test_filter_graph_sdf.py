# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare Filter Graph signed distances with a brute force eight-neighbor reference."""

from pathlib import Path
import sys
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material
from material_compat_test_utils import bpy, render, scene, near, center

s, _, _ = scene()
target = bpy.context.object
target.scale = (.21, .21, 1)
material = bpy.data.materials.new('Sample distance')
material.eevee_domain = 'FILTER'
tree = material.node_tree
tree.nodes.clear()
params = tree.nodes.new('ShaderNodeFilterGraphInput')
output = tree.nodes.new('ShaderNodeOutputFilter')
output.inputs['Alpha'].default_value = 1
graph, node, stage = attach_filter_material(material)
sdf = graph.nodes.new('EeveeFilterGraphNodeMaskToSDF')
sample = tree.nodes.new('ShaderNodeFilterSDFSample')
tree.links.new(params.outputs['Image'], sample.inputs['SDF'])
# Encode signed values into positive output to avoid clamping by the film.
encode = tree.nodes.new('ShaderNodeMath')
encode.operation = 'ADD'
encode.inputs[1].default_value = 96
tree.links.new(sample.outputs['Distance'], encode.inputs[0])
tree.links.new(encode.outputs[0], output.inputs['Color'])
texture = graph.nodes.new('EeveeFilterGraphNodeImageTexture')
graph.links.new(texture.outputs[0], sdf.inputs['Mask'])
graph.links.new(sdf.outputs['SDF'], node.inputs['Image'])
w, h = 64, 48
y, x = np.mgrid[:h, :w]
r = (x - 32)**2 + (y - 24)**2
rect = (abs(x - 32) <= 10) & (abs(y - 24) <= 8)
errors = {}
for name, mask in [('rect', rect), ('circle', r < 180), ('ring', (r < 200) & (r >= 25)),
                   ('point', r == 0), ('empty', r < 0), ('full', r >= 0), ('edge', x < 13)]:
    image = bpy.data.images.new(name, width=w, height=h, float_buffer=True)
    pixels = np.ones((h, w, 4), dtype=np.float32)
    pixels[:, :, 0] = mask
    image.pixels.foreach_set(pixels.ravel())
    image.update()
    texture.image = image
    boundary = mask & ~np.lib.stride_tricks.sliding_window_view(
        np.pad(mask, 1, mode='edge'), (3, 3)).all(axis=(-2, -1))
    distance = np.full_like(x, np.hypot(w, h), dtype=float)
    for py, px in np.argwhere(boundary):
        distance = np.minimum(distance, np.hypot(x - px, y - py))
    expected = np.where(mask, -distance, distance)
    result = render(name)[:, :, 0] - 96
    error = np.abs(result - expected).max()
    print('SDF_ERROR', name, error, flush=True)
    errors[name] = error
    if name == 'rect':
        reference = bpy.data.node_groups.new('Compositor SDF', 'CompositorNodeTree')
        s.compositing_node_group = reference
        s.render.compositor_device = 'GPU'
        reference.interface.new_socket(name='Image', in_out='OUTPUT', socket_type='NodeSocketColor')
        src = reference.nodes.new('CompositorNodeImage')
        src.image = bpy.data.images.new('Reference Mask', width=w, height=h, float_buffer=True)
        src.image.pixels.foreach_set(np.repeat(mask.astype(np.float32).ravel(), 4))
        src.image.update()
        distance_node = reference.nodes.new('CompositorNodeMaskToSDF')
        reference.links.new(src.outputs['Alpha'], distance_node.inputs['Mask'])
        final = reference.nodes.new('NodeGroupOutput')
        reference.links.new(distance_node.outputs['SDF'], final.inputs['Image'])
        compositor = render('compositor_sdf')[:, :, 0]
        np.testing.assert_allclose(result, compositor, atol=.08, rtol=0)
        s.compositing_node_group = None
        for key, ref in [('Nearest Pixel', (42, 24, 0)), ('Nearest UV', (42.5 / w, 24.5 / h, 0))]:
            graph.links.new(sdf.outputs[key], stage.inputs[0])
            near(render(key.replace(' ', '_'))[24, 55, :3], ref)
        graph.links.new(node.outputs[0], stage.inputs[0])
        for key, ref in [('Normal', (1, 0, 0)), ('Tangent', (0, 1, 0))]:
            tree.links.new(sample.outputs[key], output.inputs['Color'])
            near(render(key)[24, 55, :3], ref)
        tree.links.new(encode.outputs[0], output.inputs['Color'])
mask = graph.nodes.new('ShaderNodeFilterObjectMask')
mask.object = target
graph.links.new(mask.outputs['Mask'], stage.inputs[0])
assert not bpy.context.view_layer.use_pass_cryptomatte_object
result = render('object')
near(center(result), [1, 0, 0])
near(result[0, 0, :3], [0, 0, 0])
target.location.x = 1.5
near(center(render('moved')), [0, 0, 0])
target.location.x = 0
mask.mode = 'COLLECTION'
mask.collection = target.users_collection[0]
near(center(render('collection')), [1, 0, 0])
mask.mode = 'OBJECT_LIST'
area = next(a for a in bpy.context.screen.areas if a.type == 'VIEW_3D')
area.type = 'NODE_EDITOR'
try:
    space = area.spaces.active
    space.tree_type = graph.bl_idname
    space.pin = True
    space.node_tree = graph
    graph.nodes.active = mask
    mask.select = True
    region = next(r for r in area.regions if r.type == 'WINDOW')
    with bpy.context.temp_override(area=area, region=region):
        assert bpy.ops.node.filter_mask_item_add() == {'FINISHED'}
        mask.object_items[0].object = target
finally:
    area.type = 'VIEW_3D'
near(center(render('object_list')), [1, 0, 0])
graph.links.new(mask.outputs['Mask'], sdf.inputs['Mask'])
graph.links.new(sdf.outputs['SDF'], node.inputs['Image'])
graph.links.new(node.outputs[0], stage.inputs[0])
assert center(render('object_distance'))[0] < 96

# Odd coordinates above 2048 expose accidental half-float conversion in the sampling path.
wide = bpy.data.images.new('4K boundary', width=4096, height=5, float_buffer=True)
pixels = np.zeros((5, 4096, 4), dtype=np.float32)
pixels[:, :, 3] = 1
pixels[:, 3073, 0] = .625
wide.pixels.foreach_set(pixels.ravel())
wide.update()
texture.image = wide
graph.links.new(texture.outputs[0], sdf.inputs['Mask'])
graph.links.new(sdf.outputs['Nearest Pixel'], node.inputs['Image'])
fetch = tree.nodes.new('ShaderNodeNPR_ImageSample')
fetch.offset_type = 'FETCH'
tree.links.new(params.outputs[0], fetch.inputs[0])
separate = tree.nodes.new('ShaderNodeSeparateXYZ')
tree.links.new(fetch.outputs[0], separate.inputs[0])
tree.links.new(separate.outputs[0], encode.inputs[0])
encode.inputs[1].default_value = -3072
near(center(render('exact_pixel')), [1] * 3)
sdf.inputs['Threshold'].default_value = .75
encode.inputs[1].default_value = 2
near(center(render('invalid_pixel')), [1] * 3)
assert max(errors.values()) < .25, errors
print('FILTER_GRAPH_SDF_OK', flush=True)
