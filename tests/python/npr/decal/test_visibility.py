# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare decal contribution only on samples surviving the native EEVEE prepass."""

from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import setup_scene, make_plane, render


def surface(name, color):
    mat = bpy.data.materials.new(name)
    mat.surface_render_method = 'DITHERED'
    shader = mat.node_tree.nodes['Principled BSDF']
    shader.inputs['Base Color'].default_value = (*color, 1)
    shader.inputs['Specular IOR Level'].default_value = 0
    return mat, shader.inputs['Alpha']


scene = setup_scene()
scene.render.resolution_x = scene.render.resolution_y = 128
scene.render.film_transparent = True
bpy.ops.object.light_add(type='SUN', location=(0, 0, 4))
bpy.context.object.data.energy = 3
bpy.context.object.data.use_shadow = False
front_mat, front_alpha = surface('Green front', (0, 1, 0))
rear_mat, _ = surface('Blue rear', (0, 0, 1))
paint, paint_alpha = surface('Red decal', (1, 0, 0))
front = make_plane('Front', front_mat, 0, 6)
rear = make_plane('Rear', rear_mat, -1, 6)
decal = bpy.data.objects.new('Projector', None)
scene.collection.objects.link(decal)
decal.empty_display_type = 'DECAL'
decal.decal_material = paint


def capture(label):
    passes = render(scene, directory, label)
    return (next(iter(passes['Depth'].values())),
            np.stack([passes['Combined'][c] for c in 'RGB'], axis=-1), passes['Combined']['A'])


def compare(label, alpha, factor, deep=False):
    decal.decal_size = (5, 5, 3 if deep else 0.25)
    paint_alpha.default_value = alpha
    decal.decal_opacity = factor
    decal.hide_render = True
    z0, original, a0 = capture(label + '-off')
    decal.hide_render = False
    z, result, a = capture(label)
    np.testing.assert_array_equal(z, z0)
    np.testing.assert_array_equal(a, a0)
    if front_mat.surface_render_method == 'BLENDED':
        np.testing.assert_allclose(result, original, atol=0.005)
        return
    visible = z < 6.5
    if scene.eevee.taa_render_samples == 1 and front_alpha.default_value == 0.5:
        assert 0.35 < visible.mean() < 0.65
    receive = visible | ((z < 7.5) & deep & rear.receives_decals)
    weight = alpha * factor * receive
    expected = original * (1 - weight[..., None])
    expected[..., 0] += weight * original.sum(axis=-1)
    np.testing.assert_allclose(result, expected, atol=0.008, err_msg=label)


with tempfile.TemporaryDirectory() as folder:
    directory = Path(folder)
    compare('opaque', 0.5, 1.0)
    front_alpha.default_value = 0.5
    compare('dither', 1.0, 1.0)
    compare('paint-alpha', 0.5, 1.0)
    compare('quarter', 0.5, 0.5)
    compare('invisible-paint', 0.0, 1.0)
    compare('rear', 0.5, 1.0, True)
    rear.receives_decals = False
    compare('rear-disabled', 1.0, 1.0, True)
    rear.hide_render = True
    compare('transparent-film', 0.5, 1.0)
    front_alpha.default_value = 0.0
    compare('empty', 1.0, 1.0)
    rear.hide_render = False
    front_mat.surface_render_method = 'BLENDED'
    front_alpha.default_value = 0.5
    compare('forward', 1.0, 1.0)
    front_alpha.default_value = 1.0
    compare('forward-solid', 1.0, 1.0)

print('Decal visibility passed', gpu.platform.backend_type_get())
