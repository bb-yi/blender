# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Append and render the numeric material library. Muting the override must change the pattern."""

import os
from pathlib import Path
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import render, scene


library = Path(os.environ.get('NPR_NUMERIC_LIBRARY', Path(__file__).parent / 'assets' / 'shader_node_types.blend'))
settings, _, _ = scene()
settings.render.resolution_x = settings.render.resolution_y = 240
settings.camera.data.ortho_scale = 4.0
plane = bpy.context.object
with bpy.data.libraries.load(str(library)) as (src, dst):
    dst.materials = src.materials

expected = {
    'RGBA · Channel Weave': {'ShaderNodeAppend', 'ShaderNodeSwizzle'},
    'UInt · Mosaic Hash': {'ShaderNodeCast', 'ShaderNodeAppend'},
    'Closure · Orbital Sampler': {'NodeClosureInput', 'NodeClosureOutput'},
}
assert {m.name for m in dst.materials} == set(expected) | {'Material'}
for mat in dst.materials:
    tree = mat.node_tree
    assert all(link.is_valid for link in tree.links), mat.name
    for n in tree.nodes:
        if n.bl_idname == 'ShaderNodeGLSLFunction':
            assert n.parse_status == 'READY', (mat.name, n.error_message)
    if mat.name == 'Material':
        assert len(tree.nodes) == 49 and len(tree.links) == 14
        continue
    assert mat.asset_data and expected[mat.name].issubset({n.bl_idname for n in tree.nodes})
    plane.data.materials[0] = mat
    label = mat.name.split(' ')[0]
    pixels = render(label)[:, :, :3]
    assert pixels.std(axis=(0, 1)).max() > 0.1, (label, pixels.mean(axis=(0, 1)))
    if label == 'Closure':
        entry = tree.nodes['Sample domain']
        assert [s.bl_idname for s in entry.outputs[:3]] == [
            'NodeSocketVector4D', 'NodeSocketMatrix', 'NodeSocketIntUnsigned']
        tree.nodes['Return RGBA'].outputs[0].links[0].is_muted = True
        fallback = render('fallback')[:, :, :3]
        assert np.abs(fallback - pixels).mean() > 0.1
        assert np.max(fallback[:, :, 0]) < 0.07
    print('NUMERIC_EXAMPLE', label, pixels.mean(axis=(0, 1)), flush=True)
print('SHADER_NUMERIC_EXAMPLES_OK', flush=True)
