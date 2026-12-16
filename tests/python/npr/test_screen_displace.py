# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Render actual NPR output. Check both sides of a silhouette against a translated linear EXR."""

from pathlib import Path
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, near, render, scene


def fixture(*, reset=True):
    s, mat, emission = scene(reset=reset)
    s.render.resolution_x, s.render.resolution_y = 160, 96
    s.render.image_settings.color_mode = 'RGBA'
    s.render.film_transparent = True
    s.render.use_compositing = False
    s.eevee.use_outline = False
    s.eevee.use_taa_reprojection = False
    s.eevee.taa_samples = 1
    s.camera.data.ortho_scale = 160
    plane = bpy.context.object
    plane.scale = (16, 12, 1)
    emission.inputs['Color'].default_value = (0.8, 0.1, 0.05, 1)
    tree = bpy.data.node_groups.new('Screen displacement', 'ShaderNodeTree')
    source = tree.nodes.new('ShaderNodeNPR_Input').outputs['Combined Color']
    target = tree.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    tree.links.new(source, target)
    mat.node_tree.nodes['Material Output'].nprtree = tree
    assert mat.node_tree.nodes['Material Output'].nprtree == tree
    return s, plane, tree, source, target


def translated(actual, reference, x, y):
    expected = np.roll(reference, (y, x), (0, 1))
    diff = np.abs(actual - expected).max(axis=2)
    assert diff.max() < .005, (x, y, diff.max(), np.unravel_index(diff.argmax(), diff.shape),
                              np.count_nonzero(diff > .005))


def connect(tree, source, target, delta=(8, 0, 0)):
    node = tree.nodes.new('ShaderNodeNPR_ScreenDisplace')
    if source is not None:
        tree.links.new(source, node.inputs['Image'])
    node.inputs['Displacement'].default_value = delta
    tree.links.new(node.outputs['Color'], target)
    return node


def test_translation():
    s, plane, tree, source, target = fixture()
    base = render('original')
    near(base[48, 80], (.8, .1, .05, 1))
    near(base[48, 116], (0, 0, 0, 0))
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'PIXEL'
    tree.links.new(source, sample.inputs['Image'])
    offset = tree.nodes.new('ShaderNodeCombineXYZ')
    offset.inputs['X'].default_value = -8
    tree.links.new(offset.outputs[0], sample.inputs['Offset'])
    tree.links.new(sample.outputs['Color'], target)
    clipped = render('image_sample')
    near(clipped[48, 116], (0, 0, 0, 0))
    print('NPR_IMAGE_SAMPLE_CLIPPED', clipped[48, 116].tolist(), flush=True)
    node = tree.nodes.new('ShaderNodeNPR_ScreenDisplace')
    assert node.space == 'PIXEL' and node.max_distance == 16
    assert node.affect_silhouette and node.depth_occlusion
    tree.links.new(node.outputs['Color'], target)
    translated(render('default'), base, 0, 0)
    tree.links.new(source, node.inputs['Image'])
    node.inputs['Displacement'].default_value = (8, 0, 0)
    translated(render('right'), base, 8, 0)
    node.inputs['Scale'].default_value = -1
    translated(render('left'), base, -8, 0)
    node.inputs['Scale'].default_value = 1
    node.inputs['Displacement'].default_value = (0, 40, 0)
    translated(render('clamp'), base, 0, 16)
    node.inputs['Mask'].default_value = 0
    translated(render('disabled'), base, 0, 0)
    node.space = 'UV'
    node.inputs['Displacement'].default_value = (.1, 0, 0)
    node.inputs['Mask'].default_value = .5
    translated(render('uv'), base, 8, 0)
    node.affect_silhouette = False
    translated(render('interior_only'), base, 0, 0)
    node.affect_silhouette = True
    node.max_distance = 32
    node.inputs['Scale'].keyframe_insert(data_path='default_value', frame=1)
    path = str(OUT / 'screen_displace.blend')
    bpy.ops.wm.save_as_mainfile(filepath=path)
    bpy.ops.wm.open_mainfile(filepath=path)
    node = bpy.data.node_groups['Screen displacement'].nodes['Screen Displace']
    assert node.max_distance == 32 and node.space == 'UV' and node.inputs['Image'].is_linked
    translated(render('reopened'), base, 8, 0)


def test_edges():
    s, plane, tree, source, target = fixture()
    mat = plane.active_material
    plane.hide_render = True
    bpy.ops.mesh.primitive_torus_add(major_radius=24, minor_radius=6, major_segments=64, minor_segments=16)
    ring = bpy.context.object
    ring.scale.z = .05
    ring.data.materials.append(mat)
    base = render('ring')
    near(base[48, 80], (0, 0, 0, 0))
    near(base[48, 104], (.8, .1, .05, 1))
    node = connect(tree, source, target, (6, -8, 0))
    translated(render('ring_shifted'), base, 6, -8)
    node.inputs['Displacement'].default_value = (30, 40, 0)
    node.max_distance = 10
    translated(render('diagonal_clamp'), base, 6, 8)

    s, plane, tree, source, target = fixture()
    other = plane.active_material.copy()
    other.node_tree.nodes['Material Output'].nprtree = None
    other.node_tree.nodes['Emission'].inputs['Color'].default_value = (.1, .6, .2, 1)
    bpy.ops.mesh.primitive_plane_add(size=2, location=(35, 0, 1))
    foreground = bpy.context.object
    foreground.scale = (2, 12, 1)
    foreground.data.materials.append(other)
    original = render('foreground')
    node = connect(tree, source, target)
    protected = render('protected')
    green = original[..., 1] > .5
    assert green.sum() == 4 * 24 and np.array_equal(protected[green], original[green])
    near(protected[48, 118], (.8, .1, .05, 1))
    node.depth_occlusion = False
    near(render('overdraw')[48, 115], (.8, .1, .05, 1))
    foreground.location = (0, 0, -1)
    foreground.scale = (80, 48, 1)
    node.depth_occlusion = True
    filled = render('background')
    near(filled[48, 50], (.1, .6, .2, 1))
    near(filled[48, 116], (.8, .1, .05, 1))


def test_materials_and_instances():
    s, plane, tree, source, target = fixture()
    other = plane.active_material.copy()
    other.node_tree.nodes['Emission'].inputs['Color'].default_value = (.15, .25, .7, 1)
    plane.data.materials.append(other)
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.subdivide(number_cuts=1)
    bpy.ops.object.mode_set(mode='OBJECT')
    for face in plane.data.polygons:
        face.material_index = int(face.center.x > 0)
    base = render('two_materials')
    near(base[48, 82], (.15, .25, .7, 1))
    node = connect(tree, source, target)
    translated(render('material_transition'), base, 8, 0)
    node.affect_silhouette = False
    inside = render('material_interior')
    near(inside[48, 82], (.8, .1, .05, 1))
    near(inside[..., 3], base[..., 3])
    # Adjacent linked duplicates share mesh and material slots but retain separate identities.
    plane.location.x = -32
    duplicate = plane.copy()
    s.collection.objects.link(duplicate)
    duplicate.location.x = 32
    separate = render('instances')
    near(separate[48, 82], (.8, .1, .05, 1))
    near(separate[48, 78], (.15, .25, .7, 1))


def test_groups():
    s, plane, tree, source, target = fixture()
    base = render('group_original')
    group = bpy.data.node_groups.new('Displace group', 'ShaderNodeTree')
    group.interface.new_socket(name='Color', in_out='OUTPUT', socket_type='NodeSocketColor')
    output = group.nodes.new('NodeGroupOutput')
    rgb = group.nodes.new('ShaderNodeRGB')
    rgb.outputs[0].default_value = (.8, .1, .05, 1)
    node = connect(group, rgb.outputs[0], output.inputs[0])
    wrapper = tree.nodes.new('ShaderNodeGroup')
    wrapper.node_tree = group
    reroute = tree.nodes.new('NodeReroute')
    tree.links.new(wrapper.outputs[0], reroute.inputs[0])
    tree.links.new(reroute.outputs[0], target)
    translated(render('group_relay'), base, 8, 0)
    adjust = tree.nodes.new('ShaderNodeGamma')
    bad = tree.links.new(reroute.outputs[0], adjust.inputs['Color'])
    chained = group.nodes.new('ShaderNodeNPR_ScreenDisplace')
    serial = group.links.new(node.outputs[0], chained.inputs['Image'])
    bpy.context.view_layer.update()
    assert not bad.is_valid and not serial.is_valid


if __name__ == '__main__':
    test_translation()
    test_edges()
    test_materials_and_instances()
    test_groups()
    print('NPR_SCREEN_DISPLACE_OK', flush=True)
