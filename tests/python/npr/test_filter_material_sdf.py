# SPDX-License-Identifier: GPL-2.0-or-later
"""Check signed pixel distance in a Filter Material against the saved graph operation."""

from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, OUT, render, scene

s, _, _ = scene()
mat = bpy.data.materials.new('Distance')
mat.eevee_domain = 'FILTER'
t = mat.node_tree
t.nodes.clear()
src = t.nodes.new('ShaderNodeFilterGraphInput')
src.interface_items.new('Bias').socket_type = 'FLOAT'
src.interface_items.new('Mask').socket_type = 'IMAGE'
refresh_tree(t)
sdf = t.nodes.new('ShaderNodeFilterSDF')
assert [i.type for i in sdf.inputs] == ['IMAGE']
assert [o.type for o in sdf.outputs] == ['VALUE']
t.links.new(src.outputs['Mask'], sdf.inputs['Image'])
add = t.nodes.new('ShaderNodeMath')
t.links.new(sdf.outputs['SDF'], add.inputs[0])
t.links.new(src.outputs['Bias'], add.inputs[1])
out = t.nodes.new('ShaderNodeOutputFilter')
out.inputs['Alpha'].default_value = 1
t.links.new(add.outputs[0], out.inputs['Color'])
g, p, stage = attach_filter_material(mat, scene_socket='Color Image')
p.inputs['Bias'].default_value = 96
tex = g.nodes.new('EeveeFilterGraphNodeImageTexture')
g.links.new(tex.outputs[0], p.inputs['Mask'])
im = bpy.data.images.new('Mask', width=64, height=48, float_buffer=True)
y, x = np.mgrid[:48, :64]
pixels = np.zeros((48, 64, 4), dtype=np.float32)
pixels[:, :, 0] = (abs(x - 32) <= 10) & (abs(y - 24) <= 8)
pixels[:, :, 3] = 1
im.pixels.foreach_set(pixels.ravel())
im.update()
im.pack()
tex.image = im
distance = render('material')[:, :, 0] - 96
np.testing.assert_allclose(distance[24, [32, 42, 55]], [-8, 0, 13], atol=.08)
path = str(OUT / 'Material-SDF.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
np.testing.assert_array_equal(render('reopen')[:, :, 0] - 96, distance)
g = bpy.context.scene.eevee.filter_graph
p = next(n for n in g.nodes if n.bl_idname == 'EeveeFilterGraphNodeFilterMaterial')
t = p.material.node_tree
old = g.nodes.new('EeveeFilterGraphNodeMaskToSDF')
g.links.new(p.inputs['Mask'].links[0].from_socket, old.inputs['Mask'])
g.links.new(old.outputs['Distance'], p.inputs['Mask'])
sdf = next(n for n in t.nodes if n.bl_idname == 'ShaderNodeFilterSDF')
sample = t.nodes.new('ShaderNodeNPR_ImageSample')
t.links.new(sdf.inputs[0].links[0].from_socket, sample.inputs[0])
red = t.nodes.new('ShaderNodeSeparateXYZ')
t.links.new(sample.outputs[0], red.inputs[0])
t.links.new(red.outputs[0], sdf.outputs[0].links[0].to_socket)
np.testing.assert_array_equal(render('legacy')[:, :, 0] - 96, distance)
print('FILTER_MATERIAL_SDF_OK', flush=True)
