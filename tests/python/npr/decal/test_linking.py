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
    # With two targets the rule uses the dynamic bit table. An explicit object entry
    # takes precedence over the inherited collection entry.
    nested.objects.link(left)
    check('two_targets', red, red)
    nested.collection_children[0].light_linking.link_state = 'EXCLUDE'
    nested.collection_objects[0].light_linking.link_state = 'EXCLUDE'
    check('exclude_both', blue, blue)
    nested.objects.link(right)
    check('direct_include', blue, red)
    nested.objects.unlink(right)
    nested.objects.unlink(left)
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

    # Linking a second decal to a collection instance must not change the first
    # decal's links to its prototype. An explicit host rule wins within one list.
    scene = setup_scene()
    bpy.context.view_layer.use_pass_emit = True
    base = emission_material('Base', (*blue, 1))
    prototype = make_plane('Receiver', base, 0, 5)
    collection = bpy.data.collections.new('Instanced')
    collection.objects.link(prototype)
    scene.collection.objects.unlink(prototype)
    host = bpy.data.objects.new('Host', None)
    host.instance_type = 'COLLECTION'
    host.instance_collection = collection
    scene.collection.objects.link(host)
    extra = make_plane('Offscreen', base, 0, 5)
    extra.location.x = 10
    decal = bpy.data.objects.new('First', None)
    scene.collection.objects.link(decal)
    decal.empty_display_type = 'DECAL'
    decal.decal_material = emission_material('Ink', (*red, 1))
    decal.decal_size = (5, 5, 1)
    decal.decal_source = extra
    links = bpy.data.collections.new('Prototype rule')
    links.objects.link(prototype)
    decal.light_linking.receiver_collection = links
    other = decal.copy()
    scene.collection.objects.link(other)
    other.decal_opacity = 0
    other.light_linking.receiver_collection = bpy.data.collections.new('Independent host rule')
    other.light_linking.receiver_collection.objects.link(host)
    for mode in ('PROJECT', 'MESH'):
        decal.decal_mode = mode
        check(mode + '_prototype_include', red, red)
        links.collection_objects[0].light_linking.link_state = 'EXCLUDE'
        check(mode + '_prototype_exclude', blue, blue)
        links.objects.link(extra)
        links.collection_objects[1].light_linking.link_state = 'EXCLUDE'
        check(mode + '_prototype_exclude_table', blue, blue)
        links.collection_objects[0].light_linking.link_state = 'INCLUDE'
        links.collection_objects[1].light_linking.link_state = 'INCLUDE'
        check(mode + '_prototype_include_table', red, red)
        links.objects.link(host)
        links.collection_objects[2].light_linking.link_state = 'EXCLUDE'
        check(mode + '_host_exclude', blue, blue)
        links.collection_objects[2].light_linking.link_state = 'INCLUDE'
        links.collection_objects[0].light_linking.link_state = 'EXCLUDE'
        check(mode + '_host_include', red, red)
        links.objects.unlink(host)
        links.objects.unlink(extra)
        links.collection_objects[0].light_linking.link_state = 'INCLUDE'

    # Three independent decal lists and four light lists produce 128 combinations
    # when counted together, but only 16 belong to real lights.
    scene = setup_scene()
    scene.render.resolution_x = 1024
    scene.render.resolution_y = 16
    scene.camera.data.ortho_scale = 128
    base = emission_material('Base', (*blue, 1))
    ink = emission_material('Ink', (*red, 1))
    tiles = [make_plane('Tile', base, 0, 1) for _ in range(128)]
    for i, tile in enumerate(tiles):
        tile.location.x = i - 63.5
    emitters = []
    for bit in range(7):
        group = bpy.data.collections.new('Bit')
        for i, tile in enumerate(tiles):
            if i & (1 << bit):
                group.objects.link(tile)
        light = bpy.data.lights.new('Light', 'POINT') if bit < 4 else None
        emitter = bpy.data.objects.new('Emitter', light)
        scene.collection.objects.link(emitter)
        emitter.light_linking.receiver_collection = group
        if not light:
            emitter.empty_display_type = 'DECAL'
            emitter.decal_material = ink
            emitter.decal_size = (130, 4, 1)
            emitters.append(emitter)

    for bit, emitter in enumerate(emitters, 4):
        for obj in emitters:
            obj.decal_opacity = float(obj == emitter)
        image = render(scene, directory, f'combination_{bit}')
        np.testing.assert_allclose(image['Combined']['R'][8, 4::8],
                                   (np.arange(128) >> bit) & 1, atol=0.003)

    # Each rule has one common target and a different second target. No paint
    # may reach an unlisted tile, even after more than 64 rows are allocated.
    for obj in emitters:
        bpy.data.objects.remove(obj, do_unlink=True)
    for tile in tiles[1:97]:
        group = bpy.data.collections.new('Pair')
        group.objects.link(tiles[0])
        group.objects.link(tile)
        obj = bpy.data.objects.new('Stamp', None)
        scene.collection.objects.link(obj)
        obj.empty_display_type = 'DECAL'
        obj.decal_material = ink
        obj.decal_size = (130, 4, 1)
        obj.light_linking.receiver_collection = group
    image = render(scene, directory, 'many_collections')
    np.testing.assert_allclose(image['Combined']['R'][8, 4::8], np.arange(128) <= 96, atol=0.003)

    # Real light linking must still work with more than 64 decal rules in the graph.
    for obj in list(scene.objects):
        if obj.type == 'EMPTY':
            obj.decal_opacity = 0
        elif obj.type == 'LIGHT':
            bpy.data.objects.remove(obj, do_unlink=True)
    base.node_tree.links.new(base.node_tree.nodes.new('ShaderNodeBsdfDiffuse').outputs[0],
                             base.node_tree.nodes['Material Output'].inputs['Surface'])
    bpy.ops.object.light_add(type='SUN')
    sun = bpy.context.object
    sun.data.energy = 3
    sun.data.use_shadow = False
    sun.light_linking.receiver_collection = bpy.data.collections.new('Lit only')
    sun.light_linking.receiver_collection.objects.link(tiles[-1])
    image = render(scene, directory, 'light_isolation')
    samples = image['Combined']['R'][8, 4::8]
    assert samples[-1] > 0.1, samples
    np.testing.assert_allclose(samples[:-1], 0, atol=0.003)

print('Decal linking passed', gpu.platform.backend_type_get())
