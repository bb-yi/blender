# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check the public sampling interface and Render Info at a non-square pass size."""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material
from material_compat_test_utils import bpy, center, near, render, scene

scene()
mat = bpy.data.materials.new('Grid')
mat.eevee_domain = 'FILTER'
t = mat.node_tree
t.nodes.clear()
sample = t.nodes.new('ShaderNodeNPR_ImageSample')
assert set(sample.bl_rna.properties['offset_type'].enum_items.keys()) == {'VIEW', 'PIXEL', 'UV'}
assert not hasattr(bpy.types, 'ShaderNodeFilterPassInfo')
assert not hasattr(bpy.types, 'ShaderNodeFilterSDFSample')
info = t.nodes.new('ShaderNodeRenderInfo')
out = t.nodes.new('ShaderNodeOutputFilter')
t.links.new(info.outputs['Pixel Size'], out.inputs[0])
graph, node, stage = attach_filter_material(mat)
assert not hasattr(node, 'sampling_mode')
for kind in ('Blur', 'Kuwahara', 'Gradient', 'Warp', 'BilateralBlur', 'DirectionalBlur',
             'DilateErode', 'StructureTensor', 'MaskToSDF'):
    assert not hasattr(bpy.types, 'EeveeFilterGraphNode' + kind)
assert hasattr(bpy.types, 'EeveeFilterGraphNodeExtend')
assert hasattr(bpy.types, 'ShaderNodeFilterSDF')
node.resolution_basis = 'FIXED'
node.resolution_width = 31
node.resolution_height = 19
near(center(render('pixel_size')), [1 / 31, 1 / 19, 0], .0002)
t.links.new(info.outputs['Buffer UV'], out.inputs[0])
near(center(render('buffer_uv')), [32.5 / 64, 24.5 / 48, 0], .002)
print('FILTER_SIMPLIFIED_OK', flush=True)
