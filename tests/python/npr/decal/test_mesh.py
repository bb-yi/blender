# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""An overlapping mesh decal must composite both fragments and retain receiver depth."""

from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import setup_scene, make_plane, render, pixel, emission_material

scene = setup_scene()
bpy.context.view_layer.use_pass_emit = True
ground = make_plane('Ground', emission_material('Base', (0, 0, 1, 1)), 0, 6)
decal = bpy.data.objects.new('Decal', None)
scene.collection.objects.link(decal)
decal.empty_display_type = 'DECAL'
assert decal.decal_mode == 'PROJECT'
decal.decal_mode = 'MESH'
decal.decal_mesh_projection = 'SCREEN'
assert decal.decal_space == 'OBJECT'
decal.decal_opacity = 0.5
decal.decal_material = emission_material('Ink', (1, 0, 0, 1))
mesh = bpy.data.meshes.new('Overlapping faces')
mesh.from_pydata([(-1, -1, 0), (1, -1, 0), (0, 1, 0)] * 2, [], [(0, 1, 2), (3, 4, 5)])
source = bpy.data.objects.new('Source', mesh)
scene.collection.objects.link(source)
source.location.x = 10
source.hide_render = True
source.hide_set(True)
decal.decal_source = source


def check(label, expected, u=0.5):
    passes = render(scene, directory, label)
    for name in ('Combined', 'Emission'):
        actual = pixel(passes, name, 'RGB', u=u)
        np.testing.assert_allclose(actual, expected, atol=0.003, err_msg=label + ' ' + name)
    np.testing.assert_array_equal(next(iter(passes['Depth'].values())),
                                  next(iter(baseline['Depth'].values())))
    np.testing.assert_array_equal(passes['Combined']['A'], baseline['Combined']['A'])
    return passes


with tempfile.TemporaryDirectory() as folder:
    directory = Path(folder)
    decal.decal_source = None
    baseline = render(scene, directory, 'empty')
    np.testing.assert_allclose(pixel(baseline, components='RGB'), (0, 0, 1), atol=0.003)
    decal.decal_source = source
    twice = check('two_layers', (0.75, 0, 0.25))
    np.testing.assert_allclose(pixel(twice, components='RGB', u=0.8), (0, 0, 1), atol=0.003)
    ground.data.flip_normals()
    ground.data.update()
    reverse = check('receiver_back', (0.75, 0, 0.25))
    np.testing.assert_allclose(pixel(reverse, 'Normal', 'XYZ'),
                               pixel(twice, 'Normal', 'XYZ'), atol=0.004)
    ground.data.flip_normals()
    ground.data.update()

    # Looking at the back of the same surface must not reverse the lighting normal.
    scene.camera.rotation_euler.x = np.pi
    scene.camera.location.z = -6
    for mode in ('PROJECT', 'MESH'):
        decal.decal_mode = mode
        rear = render(scene, directory, 'rear_' + mode)
        red = 0.5 if mode == 'PROJECT' else 0.75
        np.testing.assert_allclose(pixel(rear, components='RGB'), (red, 0, 1 - red), atol=0.003)
        assert pixel(rear, 'Normal', 'XYZ')[2] < -0.99
    scene.camera.rotation_euler.x = 0
    scene.camera.location.z = 6

    # World placement follows the evaluated source, regardless of the empty's TRS.
    decal.decal_space = 'WORLD'
    check('offscreen_source', (0, 0, 1))
    source.location.x = 0
    decal.location.x = 10
    decal.scale = (0.05, 0.05, 0.05)
    check('at_source', (0.75, 0, 0.25), u=0.57)
    source.scale.x = -0.25
    check('scaled_source', (0, 0, 1), u=0.57)
    check('mirrored_source', (0.75, 0, 0.25))
    source.scale.x = 1
    source.location.x = 10
    decal.location.x = 0
    decal.scale = (1, 1, 1)
    decal.decal_space = 'OBJECT'
    decal.location.z = -0.1
    check('occluded', (0, 0, 1))
    # A decal floating over a silhouette must not paint the background through the gap.
    decal.location.z = 0.5
    check('distant_receiver', (0, 0, 1))
    decal.decal_max_distance = 0.6
    check('extended_reach', (0.75, 0, 0.25))
    decal.decal_max_distance = 0.03
    check('short_reach', (0, 0, 1))
    decal.location.z = 0.02
    check('near_receiver', (0.75, 0, 0.25))
    decal.location.z = 0
    box = bpy.data.objects.new('Box', None)
    scene.collection.objects.link(box)
    box.empty_display_type = 'DECAL'
    box.decal_material = emission_material('Green', (0, 1, 0, 1))
    box.decal_sort_order = -1
    check('box_first', (0.75, 0.25, 0))
    box.decal_sort_order = 1
    check('box_last', (0, 1, 0))
    bpy.data.objects.remove(box, do_unlink=True)

    # Different face colors expose both lost writes and reversed primitive order.
    layer = mesh.uv_layers.new(name='UVMap')
    for i, loop in enumerate(layer.data):
        loop.uv = (1, 0) if i < 3 else (0, 1)
    tree = decal.decal_material.node_tree
    info = tree.nodes.new('ShaderNodeDecalInfo')
    tree.links.new(info.outputs['UV'], tree.nodes['Emission'].inputs['Color'])
    check('ordered_uv', (0.25, 0.5, 0.25))

    # Evaluate modifiers on a hidden curve without applying the node tree.
    curve_data = bpy.data.curves.new('Path', 'CURVE')
    curve_data.dimensions = '3D'
    spline = curve_data.splines.new('POLY')
    spline.points.add(1)
    spline.points[0].co = (-1, 0, 0, 1)
    spline.points[1].co = (1, 0, 0, 1)
    curve = bpy.data.objects.new('Path', curve_data)
    scene.collection.objects.link(curve)
    curve.hide_render = True
    group = bpy.data.node_groups.new('Ribbon', 'GeometryNodeTree')
    group.interface.new_socket(name='Geometry', in_out='INPUT', socket_type='NodeSocketGeometry')
    group.interface.new_socket(name='Geometry', in_out='OUTPUT', socket_type='NodeSocketGeometry')
    path_node = group.nodes.new('NodeGroupInput')
    output = group.nodes.new('NodeGroupOutput')
    line = group.nodes.new('GeometryNodeCurvePrimitiveLine')
    line.inputs['Start'].default_value = (-0.2, 0, 0)
    line.inputs['End'].default_value = (0.2, 0, 0)
    ribbon = group.nodes.new('GeometryNodeCurveToMesh')
    group.links.new(path_node.outputs[0], ribbon.inputs['Curve'])
    group.links.new(line.outputs[0], ribbon.inputs['Profile Curve'])
    group.links.new(ribbon.outputs[0], output.inputs[0])
    curve.modifiers.new('Ribbon', 'NODES').node_group = group
    decal.decal_source = curve
    ink = decal.decal_material
    decal.decal_material = emission_material('Ribbon ink', (0, 1, 0, 1))
    check('curve', (0, 0.5, 0.5))
    decal.location.x = 1.5
    check('moved', (0, 0, 1))
    check('translated', (0, 0.5, 0.5), u=0.85)
    decal.decal_space = 'WORLD'
    check('curve_world', (0, 0.5, 0.5))
    curve.location.y = 1
    check('curve_moved', (0, 0, 1))
    decal.decal_space = 'OBJECT'
    decal.location.x = 0
    decal.decal_material = ink
    decal.decal_source = source
    source.location.x = 0
    decal.decal_space = 'WORLD'
    decal.location.x = 10

    path = str(directory / 'mesh.blend')
    bpy.ops.wm.save_as_mainfile(filepath=path)
    bpy.ops.wm.open_mainfile(filepath=path)
    scene = bpy.context.scene
    decal = scene.objects['Decal']
    assert decal.decal_mode == 'MESH' and decal.decal_source == scene.objects['Source']
    assert decal.decal_space == 'WORLD'
    np.testing.assert_allclose(decal.decal_max_distance, 0.03)
    check('reopened', (0.25, 0.5, 0.25))
    bpy.data.objects.remove(decal.decal_source, do_unlink=True)
    assert decal.decal_source is None
    check('deleted', (0, 0, 1))

print('Mesh decal passed', gpu.platform.backend_type_get())
