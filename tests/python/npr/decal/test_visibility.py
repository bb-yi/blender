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
    cutout = front_mat.node_tree.nodes.new('ShaderNodeTexChecker')
    cutout.inputs['Scale'].default_value = 8
    front_mat.node_tree.links.new(cutout.outputs['Fac'], front_alpha)
    compare('cutout', 0.5, 1.0)
    z, _, _ = capture('cutout-depth')
    assert 0.3 < (z < 6.5).mean() < 0.7
    front_mat.node_tree.nodes.remove(cutout)
    front_mat.surface_render_method = 'BLENDED'
    front_alpha.default_value = 0.5
    compare('forward', 1.0, 1.0)
    front_alpha.default_value = 1.0
    compare('forward-solid', 1.0, 1.0)

    front_mat.surface_render_method = 'DITHERED'
    rear.hide_render = True
    tree = front_mat.node_tree
    mask = tree.nodes.new('ShaderNodeMixShader')
    mask.inputs[0].default_value = 0.5
    tree.links.new(tree.nodes.new('ShaderNodeBsdfTransparent').outputs[0], mask.inputs[1])
    tree.links.new(tree.nodes['Principled BSDF'].outputs[0], mask.inputs[2])
    tree.links.new(mask.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    compare('transparent-closure', 0.5, 0.5)
    scene.eevee.taa_render_samples = 8
    for frame in (1, 7):
        scene.frame_set(frame)
        front.location.x = frame * 0.08
        decal.hide_render = True
        z0, rgb0, a0 = capture(f'multi-{frame}-off')
        decal.hide_render = False
        z, rgb, a = capture(f'multi-{frame}-on')
        np.testing.assert_array_equal(z, z0)
        np.testing.assert_array_equal(a, a0)
        assert 0.35 < a.mean() < 0.65
        np.testing.assert_allclose(rgb[..., 0], rgb0[..., 1] * 0.25, atol=0.008)
        np.testing.assert_allclose(rgb[..., 1], rgb0[..., 1] * 0.75, atol=0.008)

print('Decal visibility passed', gpu.platform.backend_type_get())
