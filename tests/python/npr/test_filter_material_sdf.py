# SPDX-License-Identifier: GPL-2.0-or-later
"""Check signed pixel distance in a Filter Material through disconnected inputs and file reload."""

from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import bpy, OUT, render, scene, near, center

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
combine = t.nodes.new('ShaderNodeCombineXYZ')
for i in (0, 1):
    t.links.new(sdf.outputs[0], combine.inputs[i])
t.links.new(combine.outputs[0], out.inputs['Color'])
t.links.remove(sdf.inputs[0].links[0])
near(center(render('empty_sdf_fanout')), [0, 0, 0])
t.links.new(src.outputs['Mask'], sdf.inputs['Image'])
t.links.new(add.outputs[0], out.inputs['Color'])
t.nodes.remove(combine)
distance = render('material')[:, :, 0] - 96
np.testing.assert_allclose(distance[24, [32, 42, 55]], [-8, 0, 13], atol=.08)
path = str(OUT / 'Material-SDF.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
np.testing.assert_array_equal(render('reopen')[:, :, 0] - 96, distance)
print('FILTER_MATERIAL_SDF_OK', flush=True)
