# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Measure EEVEE bevel profiles and isolation across touching objects on a padded Hi-Z buffer."""

from pathlib import Path
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import near, render, scene


sc, material, emission = scene()
sc.render.resolution_x = 230
sc.render.resolution_y = 130
sc.camera.data.ortho_scale = 4.6
bpy.data.objects.remove(bpy.context.object, do_unlink=True)

# Two 90-degree ridges, each aligned with the boundary between two pixel columns.
# The left ridge is one object, the right one consists of two touching objects.
def ridge(x, sides):
    mesh = bpy.data.meshes.new('Ridge')
    vertices = [(x + dx, y, -abs(dx)) for dx in (-1, 0, 1) for y in (-2, 2)]
    mesh.from_pydata(vertices, [], [(2*i, 2*i+2, 2*i+3, 2*i+1) for i in sides])
    mesh.update()
    mesh.materials.append(material)
    sc.collection.objects.link(bpy.data.objects.new('Ridge', mesh))


ridge(-1, (0, 1))
ridge(1, (0,))
ridge(1, (1,))

tree = material.node_tree
bevel = tree.nodes.new('ShaderNodeBevel')
remap = tree.nodes.new('ShaderNodeVectorMath')
remap.operation = 'MULTIPLY_ADD'
remap.inputs[1].default_value = (0.5,) * 3
remap.inputs[2].default_value = (0.5,) * 3
tree.links.new(bevel.outputs['Normal'], remap.inputs[0])
tree.links.new(remap.outputs[0], emission.inputs['Color'])
default_samples = bevel.samples
sc.eevee.taa_render_samples = 32
bevel.samples = 32


def profile(label, radius):
    bevel.inputs['Radius'].default_value = radius
    pixels = render(label)[25:-25, :, :3]
    return pixels * 2 - 1


baseline = profile('bevel_zero', 0.0)
near(baseline[:, 60, :], (-2**-0.5, 0, 2**-0.5), .01)
near(baseline[:, 70, :], (2**-0.5, 0, 2**-0.5), .01)
soft = profile('bevel_soft', 0.32)


def check_ridge(image, column):
    # The bisector should face the camera, with a smooth, symmetric transition on both sides.
    left = image[:, column-13:column, 2][:, ::-1]
    right = image[:, column:column+13, 2]
    profile = (left + right).mean(axis=0) * 0.5
    print('BEVEL_Z', column, profile.round(3).tolist(), flush=True)
    assert profile[0] > .92 and profile[4] > .77, profile
    assert profile[0] > profile[5] > profile[12] + .025, profile
    assert np.max(np.abs((left - right).mean(axis=0))) < .06
    assert np.max(np.std(left, axis=0)) < .035


check_ridge(soft, 65)
near(soft[:, 140:190], baseline[:, 140:190], .015)
near(soft[:, 85:115], baseline[:, 85:115], .015)
assert not bevel.hard_bevel and not bevel.include_other_objects
bevel.hard_bevel = True
hard = profile('bevel_hard', 0.32)
check_ridge(hard, 65)
near(hard[:, 140:190], baseline[:, 140:190], .015)
assert np.max(np.abs(hard[:, 55:75] - soft[:, 55:75])) > .04
bevel.include_other_objects = True
contact = profile('bevel_contact', 0.32)
check_ridge(contact, 165)
near(contact[:, 45:85], hard[:, 45:85], .015)

# Zoom in on the left ridge. A fixed kernel produces coherent steps across whole columns.
sc.camera.location.x = -1
sc.camera.data.ortho_scale = 0.92
bevel.include_other_objects = False
for hard_mode in (False, True):
    bevel.hard_bevel = hard_mode
    mode = 'hard' if hard_mode else 'soft'
    sc.eevee.taa_render_samples = 1
    bevel.samples = 16
    low = profile(mode + '_16', .32)[:, 119:155, 0]
    bevel.samples = 128
    high = profile(mode + '_128', .32)[:, 119:155, 0]
    bevel.samples = 16
    sc.eevee.taa_render_samples = 32
    accumulated = profile(mode + '_accumulated', .32)[:, 119:155, 0]
    noise = np.std(low, axis=0).mean()
    assert noise > .02, (mode, noise)
    assert np.std(high, axis=0).mean() < noise * .65, mode
    assert np.std(accumulated, axis=0).mean() < noise * .35, mode
    curve = accumulated.mean(axis=0)
    assert curve[-1] - curve[0] > .25, (mode, curve)
    assert np.max(np.abs(np.diff(curve))) < .045, (mode, curve)

assert default_samples == 32, default_samples
