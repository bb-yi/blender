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
from material_compat_test_utils import OUT, near, render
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


if __name__ == '__main__':
    test_translation()
    test_ownership()
    test_distance()
    test_instances()
    print('NPR_SCREEN_MARGIN_OK', flush=True)
