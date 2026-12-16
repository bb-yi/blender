# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise receiver linking on visible samples for both EEVEE decal geometries."""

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
blue = (0, 0, 1)
red = (1, 0, 0)
base = emission_material('Base', (*blue, 1))
ink = emission_material('Ink', (*red, 1))
left = make_plane('Left', base, 0, 2)
left.location.x = -1
right = make_plane('Right', base, 0, 2)
right.location.x = 1
source = make_plane('Source', base, 0, 5)
source.hide_render = True
bpy.ops.object.empty_add(type='DECAL')
decal = bpy.context.object
decal.decal_size = (5, 5, 1)
decal.decal_material = ink
decal.decal_source = source
left.select_set(True)
assert bpy.ops.object.light_linking_receiver_collection_new() == {'FINISHED'}
assert bpy.ops.object.light_linking_receivers_link(link_state='INCLUDE') == {'FINISHED'}
links = decal.light_linking.receiver_collection
assert list(links.objects) == [left]


def check(label, a, b):
    passes = render(scene, directory, label)
    for name in ('Combined', 'Emission'):
        for u, expected in ((0.25, a), (0.75, b)):
            np.testing.assert_allclose(pixel(passes, name, 'RGB', u=u), expected,
                                       atol=0.003, err_msg=f'{label} {name} {u}')


with tempfile.TemporaryDirectory() as folder:
    directory = Path(folder)
    for mode in ('PROJECT', 'MESH'):
        decal.decal_mode = mode
        check(mode + '_include', red, blue)
        links.collection_objects[0].light_linking.link_state = 'EXCLUDE'
        check(mode + '_exclude', blue, red)
        links.collection_objects[0].light_linking.link_state = 'INCLUDE'
        left.receives_decals = False
        check(mode + '_disabled', blue, blue)
        left.receives_decals = True
        base.decal_receive_emission = False
        check(mode + '_channel', blue, blue)
        base.decal_receive_emission = True
        decal.light_linking.receiver_collection = None
        check(mode + '_clear', red, red)
        decal.light_linking.receiver_collection = links

    group = bpy.data.collections.new('Subset')
    child = bpy.data.collections.new('Nested')
    child.objects.link(right)
    group.children.link(child)
    nested = bpy.data.collections.new('Receivers')
    nested.children.link(group)
    decal.light_linking.receiver_collection = nested
    check('nested', blue, red)
    nested.collection_children[0].light_linking.link_state = 'EXCLUDE'
    check('nested_exclude', red, blue)
    nested.collection_children[0].light_linking.link_state = 'INCLUDE'
    second = decal.copy()
    scene.collection.objects.link(second)
    second.light_linking.receiver_collection = links
    decal.decal_opacity = second.decal_opacity = 0.5
    purple = (0.5, 0, 0.5)
    for mode in ('PROJECT', 'MESH'):
        second.decal_mode = decal.decal_mode = mode
        check('independent_' + mode, purple, purple)
    second.light_linking.receiver_collection = nested
    check('shared', blue, (0.75, 0, 0.25))
    # Interleaved masks in a single draw must use the sorted instance's own identity.
    # Give one slot the default set, which may have no object ID in the G-buffer.
    second.light_linking.receiver_collection = None
    check('linked_and_unrestricted', purple, (0.75, 0, 0.25))
    second.light_linking.receiver_collection = nested
    filename = str(directory / 'linked.blend')
    bpy.ops.wm.save_as_mainfile(filepath=filename)
    bpy.ops.wm.open_mainfile(filepath=filename)
    scene = bpy.context.scene
    check('reopened', blue, (0.75, 0, 0.25))

    # Interleave two hidden prototypes. Adjacent points alternate between the linked
    # and unlinked halves even though the renderer sorts the instances by prototype.
    first, second = [obj for obj in scene.objects if obj.type == 'EMPTY']
    prototypes = bpy.data.collections.new('Prototypes')
    for obj, target in ((first, scene.objects['Left']), (second, scene.objects['Right'])):
        obj.hide_render = True
        obj.decal_opacity = 1.0
        obj.decal_size = (5, 5, 1)
        obj.light_linking.receiver_collection = bpy.data.collections.new('Targets')
        obj.light_linking.receiver_collection.objects.link(target)
        prototypes.objects.link(obj)
    points = bpy.data.meshes.new('Points')
    points.from_pydata([(x, 0, 0) for x in (-1.5, -0.5, 0.5, 1.5)], [], [])
    host = bpy.data.objects.new('Scatter', points)
    scene.collection.objects.link(host)
    tree = bpy.data.node_groups.new('Scatter', 'GeometryNodeTree')
    for direction in ('INPUT', 'OUTPUT'):
        tree.interface.new_socket(name='Geometry', in_out=direction, socket_type='NodeSocketGeometry')
    info = tree.nodes.new('GeometryNodeCollectionInfo')
    info.inputs['Collection'].default_value = prototypes
    info.inputs['Separate Children'].default_value = True
    instances = tree.nodes.new('GeometryNodeInstanceOnPoints')
    instances.inputs['Pick Instance'].default_value = True
    instances.inputs['Scale'].default_value = (0.12, 0.12, 1)
    tree.links.new(tree.nodes.new('NodeGroupInput').outputs[0], instances.inputs['Points'])
    tree.links.new(info.outputs['Instances'], instances.inputs['Instance'])
    tree.links.new(instances.outputs[0], tree.nodes.new('NodeGroupOutput').inputs[0])
    host.modifiers.new('Scatter', 'NODES').node_group = tree
    for mode in ('PROJECT', 'MESH'):
        first.decal_mode = second.decal_mode = mode
        bpy.context.view_layer.update()
        dg = bpy.context.evaluated_depsgraph_get()
        samples = [(i.matrix_world.translation.x, i.object.name)
                   for i in dg.object_instances if i.is_instance and i.object.type == 'EMPTY']
        assert len(samples) == 4
        result = render(scene, directory, 'interleaved_' + mode)
        for x, name in samples:
            expected = red if (x < 0) == (name == first.name) else blue
            np.testing.assert_allclose(pixel(result, components='RGB', u=0.5 + x / 4),
                                       expected, atol=0.003)

print('Decal linking passed', gpu.platform.backend_type_get())
