# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check NPR Screen Margin on linear, premultiplied EEVEE render pixels."""

from pathlib import Path
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_screen_displace import fixture, translated
from material_compat_test_utils import OUT, glsl, near, render
from test_image_sample_linear import warp


def test_translation():
    scene, plane, tree, source, target = fixture()
    original = render('original')
    sample, offset = warp(tree, source, target)
    output = target.node
    clipped = render('clipped')
    near(clipped[48, 116], (0, 0, 0, 0))
    print('MARGIN_BASELINE', bpy.app.build_hash, clipped[48, 116].tolist(), flush=True)
    output.screen_margin = 16
    translated(render('right'), original, 8, 0)
    offset.inputs['X'].default_value = 8
    translated(render('left'), original, -8, 0)
    sample.interpolation = 'LINEAR'
    for fraction in (.25, .5, .75):
        offset.inputs['X'].default_value = -fraction
        expected = (1 - fraction) * original + fraction * np.roll(original, 1, 1)
        near(render(f'linear_{fraction}'), expected)
    path = str(OUT / 'Warp.blend')
    bpy.ops.wm.save_as_mainfile(filepath=path)
    bpy.ops.wm.open_mainfile(filepath=path)
    near(render('reloaded'), expected)


def solid(tree, color, radius):
    rgb = tree.nodes.new('ShaderNodeRGB')
    rgb.outputs[0].default_value = color
    output = tree.nodes['NPR Output']
    output.screen_margin = radius
    tree.links.new(rgb.outputs[0], output.inputs['Color'])
    rgb.location, output.location = (-240, 0), (40, 0)
    return output


def test_ownership():
    scene, a, tree, source, target = fixture()
    a.scale.x = 8
    a.location = (-24, 0, .5)
    a.name = 'A - Red'
    red = solid(tree, (1, 0, 0, 1), 16)
    tree.name = 'A - Red'
    source.node.location = (-500, 0)

    def duplicate(name, x, z, color, radius):
        obj = a.copy()
        obj.name = name
        obj.data = a.data.copy()
        scene.collection.objects.link(obj)
        obj.location = (x, 0, z)
        mat = obj.active_material = a.active_material.copy()
        other = bpy.data.node_groups.new(name, 'ShaderNodeTree')
        other.nodes.new('ShaderNodeNPR_Output')
        solid(other, color, radius)
        mat.node_tree.nodes['Material Output'].nprtree = other
        assert obj.active_material.node_tree.nodes['Material Output'].nprtree == other
        return obj

    b = duplicate('B - Blue', 24, 0, (0, 0, 1, 1), 16)
    bg = duplicate('White NPR background', 0, -2, (1, 1, 1, 1), 0)
    bg.scale = (45, 30, 1)
    for mask in (0, .25, .5, 1):
        red.inputs['Exterior Mask'].default_value = mask
        pixels = render(f'over_{mask}')
        near(pixels[48, 72:88], (1, 1 - mask, 1 - mask, 1))
        near(pixels[48, 50], (1, 0, 0, 1))
        near(pixels[48, 121], (0, 0, 1, 1))
        if mask == .5:
            bpy.ops.wm.save_as_mainfile(filepath=str(OUT / 'Ownership.blend'))
    a.location.z = -.5
    near(render('reversed')[48, 80], (0, 0, 1, 1))
    a.location.z = 0
    a.rotation_euler.x = .05
    b.rotation_euler.x = -.05
    crossing = render('crossing')
    near(crossing[60, 80], (1, 0, 0, 1))
    near(crossing[36, 80], (0, 0, 1, 1))
    fg = duplicate('Foreground', 0, 2, (0, 1, 0, 1), 0)
    fg.scale.x = 1
    near(render('occluded')[48, 80], (0, 1, 0, 1))


def test_distance():
    scene, plane, tree, source, target = fixture()
    output = solid(tree, (1, 0, 0, 1), 8)
    scale = tree.nodes.new('ShaderNodeMath')
    scale.operation = 'DIVIDE'
    scale.inputs[1].default_value = 8
    tree.links.new(source.node.outputs['Exterior Distance'], scale.inputs[0])
    tree.links.new(scale.outputs[0], output.inputs['Exterior Mask'])
    pixels = render('distance_mask')
    for x, y, d in [(111, 71, 8), (112, 71, 1), (114, 75, 5), (119, 71, 8), (120, 71, 0)]:
        near(pixels[y, x], (d / 8, 0, 0, d / 8))
    alpha = tree.nodes.new('ShaderNodeSetAlpha')
    tree.links.new(target.links[0].from_socket, alpha.inputs['Color'])
    alpha.inputs['Alpha'].default_value = .5
    tree.links.new(alpha.outputs[0], target)
    near(render('half_alpha')[48, 115], (.25, 0, 0, .25))


def test_instances():
    scene, plane, tree, source, target = fixture()
    plane.hide_render = True
    bpy.ops.mesh.primitive_torus_add(major_radius=20, minor_radius=6, major_segments=64)
    ring = bpy.context.object
    ring.scale.z = .05
    ring.data.materials.append(plane.active_material)
    ring.location.x = -37
    duplicate = ring.copy()
    scene.collection.objects.link(duplicate)
    duplicate.location.x = 34
    original = render('rings')
    sample, offset = warp(tree, source, target)
    target.node.screen_margin = 10
    translated(render('rings_shifted'), original, 8, 0)
    for frame in range(2, 5):
        scene.frame_set(frame)
        scene.camera.location.x = frame
        translated(render(f'camera_{frame}'), original, 8 - frame, 0)


def test_distant_sample():
    scene, plane, tree, source, target = fixture()
    plane.location.x = 22
    plane.scale.x = 12
    remote = plane.copy()
    remote.data = plane.data.copy()
    remote.location.x = -54
    remote.active_material = plane.active_material.copy()
    remote.active_material.node_tree.nodes['Material Output'].nprtree = None
    scene.collection.objects.link(remote)
    sample, offset = warp(tree, source, target)
    target.node.screen_margin = 8
    offset.inputs['X'].default_value = -100
    near(render('distant')[48, 130], (.8, .1, .05, 1))
    sample.offset_type = 'UV'
    sample.interpolation = 'LINEAR'
    offset.inputs['X'].default_value = 50 / 160
    offset.inputs['Y'].default_value = .5
    near(render('absolute_uv')[48, 130], (.4, .05, .025, .5))


def test_material_boundary():
    scene, plane, tree, source, target = fixture()
    other = plane.active_material.copy()
    plane.data.materials.append(other)
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.subdivide(number_cuts=1)
    bpy.ops.object.mode_set(mode='OBJECT')
    for face in plane.data.polygons:
        face.material_index = int(face.center.x > 0)
    second = bpy.data.node_groups.new('Second material', 'ShaderNodeTree')
    second.nodes.new('ShaderNodeNPR_Output')
    solid(second, (0, 0, 1, 1), 4)
    other.node_tree.nodes['Material Output'].nprtree = second
    solid(tree, (1, 0, 0, 1), 16)
    pixels = render('material_boundary')
    near(pixels[48, 32:80], (1, 0, 0, 1))
    near(pixels[48, 80:116], (0, 0, 1, 1))
    near(pixels[48, 116], (0, 0, 0, 0))
    near(pixels[73, 80], (0, 0, 1, 1))


def test_mask_dependencies():
    scene, plane, tree, source, target = fixture()
    output = solid(tree, (1, 0, 0, 1), 8)
    group = bpy.data.node_groups.new('Falloff', 'ShaderNodeTree')
    group.interface.new_socket(name='Distance', in_out='INPUT', socket_type='NodeSocketFloat')
    group.interface.new_socket(name='Mask', in_out='OUTPUT', socket_type='NodeSocketFloat')
    start = group.nodes.new('NodeGroupInput')
    end = group.nodes.new('NodeGroupOutput')
    loop = group.nodes.new('GeometryNodeRepeatOutput')
    loop.repeat_items.clear()
    loop.repeat_items.new('FLOAT', 'Weight')
    entry = group.nodes.new('GeometryNodeRepeatInput')
    entry.pair_with_output(loop)
    entry.inputs['Iterations'].default_value = 2
    group.links.new(start.outputs[0], entry.inputs['Weight'])
    half = glsl(group, 'float halve(float x) { return x * 0.5; }', 'halve')
    group.links.new(entry.outputs['Weight'], half.inputs['x'])
    group.links.new(half.outputs[0], loop.inputs['Weight'])
    group.links.new(loop.outputs['Weight'], end.inputs[0])
    wrapper = tree.nodes.new('ShaderNodeGroup')
    wrapper.node_tree = group
    reroute = tree.nodes.new('NodeReroute')
    tree.links.new(source.node.outputs['Exterior Distance'], wrapper.inputs[0])
    tree.links.new(wrapper.outputs[0], reroute.inputs[0])
    tree.links.new(reroute.outputs[0], output.inputs['Exterior Mask'])
    pixels = render('group_repeat_mask')
    near(pixels[48, 111], (1, 0, 0, 1))
    for x in range(112, 116):
        weight = (x - 111) / 4
        near(pixels[48, x], (weight, 0, 0, weight))


if __name__ == '__main__':
    test_translation()
    test_ownership()
    test_distance()
    test_instances()
    test_distant_sample()
    test_material_boundary()
    test_mask_dependencies()
    print('NPR_SCREEN_MARGIN_OK', flush=True)
