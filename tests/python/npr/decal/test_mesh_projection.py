# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Fixed-axis decals follow the receiver and preserve source attributes at grazing angles."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np
from mathutils import Vector

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import setup_scene, make_plane, render, pixel, emission_material

scene = setup_scene()
ground = make_plane('Ground', emission_material('Ground', (0, 0, 1, 1)), 0, 10)
source = make_plane('Source', ground.data.materials[0], 0, 2)
source.hide_render = True
decal = bpy.data.objects.new('Decal', None)
scene.collection.objects.link(decal)
decal.empty_display_type = 'DECAL'
decal.decal_mode = 'MESH'
assert decal.decal_mesh_projection == 'ORTHOGRAPHIC'
assert decal.decal_projection_axis == 'NEG_Z'
decal.location.z = 0.4
ink = emission_material('Ink', (1, 0, 0, 1))
decal.decal_material = ink
scene.render.resolution_x = scene.render.resolution_y = 97


def aim(direction):
    scene.camera.location = Vector(direction).normalized() * 6
    scene.camera.rotation_euler = (-scene.camera.location).to_track_quat('-Z', 'Y').to_euler()


def check(label, expected):
    passes = render(scene, directory, label)
    np.testing.assert_allclose(pixel(passes, components='RGB'), expected, atol=0.005, err_msg=label)
    return passes


def check_depth_boundaries(projection):
    # Align the shared diagonal with a pixel row. Half opacity exposes both cracks and
    # double writes when a receiver lies exactly on one end of the projection volume.
    scene.camera.data.type = projection
    aim((1, -1, 1))
    for label, z, back, red in (
            ('coplanar', 0, 0, 0.5),
            ('forward', 0.5, 0.5, 0.5),
            ('backward', -0.5, 0.5, 0.5),
            ('past_forward', 0.5005, 0.5, 0),
            ('past_backward', -0.0005, 0, 0)):
        decal.location.z = z
        decal.decal_depth_back = back
        name = f'{projection}_{label}'
        passes = render(scene, directory, name)
        p = passes['Position']
        visible = passes['Depth']['Z'] < scene.camera.data.clip_end
        inside = visible & (np.abs(p['X']) < 0.8) & (np.abs(p['Y']) < 0.8)
        assert inside.sum() > 100
        np.testing.assert_allclose(passes['Combined']['R'][inside], red, atol=0.005, err_msg=name)


with tempfile.TemporaryDirectory() as folder:
    directory = Path(folder)
    aim((0, -4, 1))
    blue = (0, 0, 1)
    red = (1, 0, 0)
    baseline = check('no_source', blue)
    decal.decal_source = source
    ortho = check('grazing', red)
    np.testing.assert_array_equal(ortho['Depth']['Z'], baseline['Depth']['Z'])
    decal.decal_mesh_projection = 'SCREEN'
    decal.decal_max_distance = 3
    check('screen_misses', blue)
    decal.decal_mesh_projection = 'ORTHOGRAPHIC'
    decal.decal_opacity = 0.5
    check_depth_boundaries('PERSP')
    check_depth_boundaries('ORTHO')
    decal.decal_opacity = 1
    aim((0, -4, 1))
    decal.location.z = 0.4
    decal.decal_depth_back = 0.5
    decal.decal_depth_front = 0.3
    check('front_limit', blue)
    decal.location.z = -0.4
    check('behind_source', red)
    decal.decal_depth_back = 0.3
    check('back_limit', blue)
    decal.location.z = 0
    decal.decal_projection_axis = 'POS_Z'
    check('backface', blue)
    decal.decal_projection_axis = 'NEG_Z'
    decal.decal_opacity = 0.5
    check('shared_edge_once', (0.5, 0, 0.5))
    decal.decal_opacity = 1
    aim((0, 0, 1))
    ground.rotation_euler.y = np.pi / 3
    decal.decal_angle_fade = 0
    check('receiver_angle', (0.5, 0, 0.5))
    decal.decal_angle_fade = np.pi / 2
    check('no_fade', red)
    ground.rotation_euler.y = 0
    aim((0, -4, 1))
    decal.location = (-0.5, 0.5, 0.25)
    uv = source.data.uv_layers.new(name='UVMap')
    for loop in source.data.loops:
        p = source.data.vertices[loop.vertex_index].co
        uv.data[loop.index].uv = ((p.x + 1) * 0.5, (p.y + 1) * 0.5)
    tree = ink.node_tree
    info = tree.nodes.new('ShaderNodeDecalInfo')
    tree.links.new(info.outputs['UV'], tree.nodes['Emission'].inputs['Color'])
    check('oblique_uv', (0.75, 0.25, 0))
    aim((0, 0, 1))
    check('top_uv', (0.75, 0.25, 0))
    # Reproject the same UVs after a change in local axes, without rotating the receiver.
    for vertex in source.data.vertices:
        x, y, z = vertex.co
        vertex.co = (z, y, -x)
    source.data.update()
    decal.rotation_euler.y = -np.pi / 2
    check('edge_on', blue)
    decal.decal_projection_axis = 'NEG_X'
    check('local_axis', (0.75, 0.25, 0))
    attr = source.data.attributes.new('ink_color', 'FLOAT_COLOR', 'CORNER')
    for loop in source.data.loops:
        u, v = source.data.uv_layers.active.data[loop.index].uv
        attr.data[loop.index].color = (v, u, 0.4, 1)
    paint = tree.nodes.new('ShaderNodeAttribute')
    paint.attribute_name = attr.name
    tree.links.new(paint.outputs['Color'], tree.nodes['Emission'].inputs['Color'])
    check('corner_color', (0.25, 0.75, 0.4))
    tree.links.new(info.outputs['Depth'], tree.nodes['Emission'].inputs['Color'])
    check('depth', (0.55 / 0.6,) * 3)
    tree.links.new(info.outputs['UV'], tree.nodes['Emission'].inputs['Color'])
    filename = str(directory / 'ortho.blend')
    bpy.ops.wm.save_as_mainfile(filepath=filename)
    bpy.ops.wm.open_mainfile(filepath=filename)
    scene = bpy.context.scene
    decal = scene.objects['Decal']
    assert decal.decal_mesh_projection == 'ORTHOGRAPHIC'
    assert decal.decal_projection_axis == 'NEG_X'
    np.testing.assert_allclose(decal.decal_depth_back, 0.3)
    check('reopened', (0.75, 0.25, 0))
print('PASS orthographic mesh decal')
