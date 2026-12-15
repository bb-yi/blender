# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check unique ownership at intersections and successive extensions in shared groups."""

import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_group_render import configure_scene, make_camera, render_image
from test_npr_local_graph import check


def setup():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.world = bpy.data.worlds.new('World')
    configure_scene()
    scene.render.film_transparent = True
    scene.render.resolution_x, scene.render.resolution_y = 128, 96
    make_camera()
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 8


def plane(name, x, z, color):
    bpy.ops.mesh.primitive_plane_add(size=2, location=(x, 0, z))
    obj = bpy.context.object
    mat = bpy.data.materials.new(name)
    obj.data.materials.append(mat)
    tree = bpy.data.node_groups.new(name, 'ShaderNodeTree')
    out = tree.nodes.new('ShaderNodeNPR_Output')
    rgb = tree.nodes.new('ShaderNodeRGB')
    rgb.outputs[0].default_value = color
    tree.links.new(rgb.outputs[0], out.inputs['Color'])
    mat.node_tree.nodes['Material Output'].nprtree = tree
    extend = tree.nodes.new('ShaderNodeNPR_ImageExtend')
    extend.radius = 10
    extend.inputs['Opacity'].default_value = 0.5
    tree.links.new(extend.outputs[0], out.inputs['Passes'])
    return obj, tree


def test_overlap():
    setup()
    left, _ = plane('Red', -1.25, 1, (1, 0, 0, 1))
    right, _ = plane('Blue', 1.25, 0, (0, 0, 1, 1))
    for front, gap, edge in [(1, (0.5, 0, 0, 0.5), (0.5, 0, 0.5, 1)),
                             (-1, (0, 0, 0.5, 0.5), (0, 0, 1, 1))]:
        left.location.z = front
        image = render_image()
        # Both bands reach x=62..67. Only the front one contributes, even over a surface.
        check(image, 62, 48, gap)
        check(image, 67, 48, gap)
        check(image, 68, 48, edge)
        check(image, 80, 48, (0, 0, 1, 1))
    left.location.z = right.location.z
    image = render_image()
    check(image, 62, 48, (0.5, 0, 0, 0.5))
    check(image, 67, 48, (0, 0, 0.5, 0.5))
    print('NPR_LOCAL_OVERLAP_OK', flush=True)


def test_groups():
    setup()
    _, tree = plane('Grouped', 0, 0, (1, 0, 0, 1))
    group = bpy.data.node_groups.new('Grow by two', 'ShaderNodeTree')
    for side in ('INPUT', 'OUTPUT'):
        group.interface.new_socket(name='Image', in_out=side, socket_type='NodeSocketImage')
    start = group.nodes.new('NodeGroupInput')
    end = group.nodes.new('NodeGroupOutput')
    grow = group.nodes.new('ShaderNodeNPR_ImageExtend')
    grow.radius = 2
    group.links.new(start.outputs[0], grow.inputs[0])
    group.links.new(grow.outputs[0], end.inputs[0])
    previous = tree.nodes['Image Extend']
    previous.radius = 1
    for _ in range(2):
        node = tree.nodes.new('ShaderNodeGroup')
        node.node_tree = group
        tree.links.new(previous.outputs[0], node.inputs[0])
        previous = node
    tree.links.new(node.outputs[0], tree.nodes['NPR Output'].inputs['Passes'])
    image = render_image()
    check(image, 84, 48, (0.5, 0, 0, 0.5))
    check(image, 85, 48, (0, 0, 0, 0))
    node.mute = True
    image = render_image()
    check(image, 82, 48, (0.5, 0, 0, 0.5))
    check(image, 83, 48, (0, 0, 0, 0))
    print('NPR_LOCAL_GROUPS_OK', flush=True)


if __name__ == '__main__':
    test_overlap()
    test_groups()
