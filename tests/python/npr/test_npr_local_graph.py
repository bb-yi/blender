# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise local NPR pass coordinates, coverage, and opacity on an off-centre plane."""

import os
import sys
import tempfile

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_group_render import configure_scene, make_camera, render_image


def pixel(image, x, y):
    pixels, width, height = image
    assert 0 <= x < width and 0 <= y < height
    offset = 4 * (y * width + x)
    return pixels[offset:offset + 4]


def check(image, x, y, expected):
    actual = pixel(image, x, y)
    assert max(abs(a - b) for a, b in zip(actual, expected)) < 0.015, (x, y, actual, expected)


def test_local_graph():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.world = bpy.data.worlds.new('World')
    configure_scene()
    scene.render.film_transparent = True
    scene.render.resolution_x = 128
    scene.render.resolution_y = 96
    make_camera()
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 8
    bpy.ops.mesh.primitive_plane_add(size=2, location=(1.5, -0.5, 0))
    plane = bpy.context.object
    mat = bpy.data.materials.new('Local')
    mat.use_nodes = True
    plane.data.materials.append(mat)
    tree = bpy.data.node_groups.new('Local NPR', 'ShaderNodeTree')
    output = tree.nodes.new('ShaderNodeNPR_Output')
    color = tree.nodes.new('ShaderNodeRGB')
    color.outputs[0].default_value = (0.8, 0.2, 0.4, 1)
    tree.links.new(color.outputs[0], output.inputs['Color'])
    mat.node_tree.nodes.get('Material Output').nprtree = tree
    base = render_image()
    check(base, 88, 40, (0.8, 0.2, 0.4, 1))
    check(base, 107, 40, (0, 0, 0, 0))
    print('NPR_LOCAL_BASELINE_OK', flush=True)

    extend = tree.nodes.new('ShaderNodeNPR_ImageExtend')
    extend.radius = 6
    extend.inputs['Opacity'].default_value = 0.5
    tree.links.new(extend.outputs['Image'], output.inputs['Passes'])
    result = render_image()
    check(result, 88, 40, (0.8, 0.2, 0.4, 1))
    check(result, 107, 40, (0.4, 0.1, 0.2, 0.5))
    check(result, 111, 40, (0, 0, 0, 0))
    check(result, 108, 60, (0, 0, 0, 0))
    print('NPR_LOCAL_EXTEND_OK', flush=True)

    # A radius-one binomial kernel reads the previous pass at -1, 0 and +1.
    previous = extend
    for axis in ('X', 'Y'):
        blur = tree.nodes.new('ShaderNodeNPR_ImageBlur')
        blur.axis = axis
        blur.radius = 1
        tree.links.new(previous.outputs['Image'], blur.inputs['Image'])
        tree.links.new(blur.outputs['Image'], output.inputs['Passes'])
        result = render_image()
        check(result, 109, 40, (0.3, 0.075, 0.15, 0.375))
        check(result, 88, 61, (0.4, 0.1, 0.2, 0.5) if axis == 'X' else (0.3, 0.075, 0.15, 0.375))
        check(result, 111, 40, (0, 0, 0, 0))
        previous = blur
    print('NPR_LOCAL_XY_OK', flush=True)

    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, 'passes.blend')
        bpy.ops.wm.save_as_mainfile(filepath=path)
        bpy.ops.wm.open_mainfile(filepath=path)
        loaded = render_image()
        assert loaded[1:] == result[1:]
        assert max(abs(a - b) for a, b in zip(loaded[0], result[0])) < 0.001
    print('NPR_LOCAL_RELOAD_OK', flush=True)

    tree = bpy.data.node_groups['Local NPR']
    extend = tree.nodes['Image Extend']
    output = tree.nodes['NPR Output']
    tree.links.new(extend.outputs['Image'], output.inputs['Passes'])
    plane = bpy.data.objects['Plane']
    mat = plane.data.materials[0]
    other = mat.copy()
    other_tree = tree.copy()
    other.node_tree.nodes['Material Output'].nprtree = other_tree
    other_tree.links.remove(other_tree.nodes['NPR Output'].inputs['Passes'].links[0])
    other_color = next(node for node in other_tree.nodes if node.bl_idname == 'ShaderNodeRGB')
    other_color.outputs[0].default_value = (0.1, 0.7, 0.3, 1)
    bpy.ops.mesh.primitive_plane_add(size=0.25, location=(2.75, -0.5, 1))
    bpy.context.object.data.materials.append(other)
    extend.radius = 0
    baseline = render_image()
    check(baseline, 107, 40, (0.1, 0.7, 0.3, 1))
    extend.radius = 6
    blocked = render_image()
    check(blocked, 107, 40, pixel(baseline, 107, 40))
    check(blocked, 107, 46, (0.4, 0.1, 0.2, 0.5))
    print('NPR_LOCAL_OCCLUSION_OK', flush=True)

    split = bpy.data.meshes.new('Two slots')
    split.from_pydata([(x, y, 0) for y in (-1, 1) for x in (-1, 0, 1)], [],
                      [(0, 1, 4, 3), (1, 2, 5, 4)])
    split.materials.append(other)
    split.materials.append(mat)
    split.polygons[1].material_index = 1
    plane.data = split
    result = render_image()
    check(result, 80, 40, (0.1, 0.7, 0.3, 1))
    check(result, 107, 46, (0.4, 0.1, 0.2, 0.5))
    check(result, 68, 40, (0, 0, 0, 0))
    second = other_tree.nodes['Image Extend']
    second.radius = 2
    other_tree.links.new(second.outputs['Image'], other_tree.nodes['NPR Output'].inputs['Passes'])
    result = render_image()
    check(result, 70, 40, (0.05, 0.35, 0.15, 0.5))
    check(result, 68, 40, (0, 0, 0, 0))
    check(result, 107, 46, (0.4, 0.1, 0.2, 0.5))
    check(result, 87, 40, (0.1, 0.7, 0.3, 1))
    check(result, 88, 40, (0.8, 0.2, 0.4, 1))
    print('NPR_LOCAL_SLOTS_OK', flush=True)


if __name__ == '__main__':
    test_local_graph()
