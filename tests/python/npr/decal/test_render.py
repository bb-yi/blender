# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare camera-visible decal channels against directly authored Principled inputs."""

from math import pi
from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import pixel, render, setup_scene


def paint(name, color):
    material = bpy.data.materials.new(name)
    shader = material.node_tree.nodes.get('Principled BSDF')
    shader.inputs['Base Color'].default_value = (*color, 1)
    return material, shader


def rgb(passes, u=0.5):
    return np.array(pixel(passes, 'Diffuse Color', 'RGB', u=u))


def check(value, expected, label):
    assert np.allclose(value, expected, atol=0.025), (label, value, expected)


def test_geometry_nodes_instances():
    scene = setup_scene()
    bpy.context.view_layer.use_pass_diffuse_color = True
    bpy.ops.mesh.primitive_plane_add(size=5)
    receiver, _ = paint('Instance receiver', (0, 0, 1))
    bpy.context.object.data.materials.append(receiver)

    decal_material, decal_shader = paint('Instance decal', (1, 1, 1))
    decal_attribute = decal_material.node_tree.nodes.new('ShaderNodeAttribute')
    decal_attribute.attribute_type = 'INSTANCER'
    decal_attribute.attribute_name = 'decal_tint'
    decal_material.node_tree.links.new(
        decal_attribute.outputs['Color'], decal_shader.inputs['Base Color'])

    prototype = bpy.data.objects.new('Decal prototype', None)
    scene.collection.objects.link(prototype)
    prototype.empty_display_type = 'DECAL'
    prototype.decal_size = (1.2, 1.2, 0.8)
    prototype.decal_material = decal_material
    prototype.hide_set(True)
    prototype.hide_render = True

    point_mesh = bpy.data.meshes.new('Scatter points')
    point_mesh.from_pydata([(-1, 0, 0), (1, 0, 0)], [], [])
    scatter = bpy.data.objects.new('Decal scatter', point_mesh)
    scene.collection.objects.link(scatter)

    tree = bpy.data.node_groups.new('Decal scatter instances', 'GeometryNodeTree')
    tree.interface.new_socket(name='Geometry', in_out='INPUT', socket_type='NodeSocketGeometry')
    tree.interface.new_socket(name='Geometry', in_out='OUTPUT', socket_type='NodeSocketGeometry')
    nodes = tree.nodes
    links = tree.links
    group_input = nodes.new('NodeGroupInput')
    group_output = nodes.new('NodeGroupOutput')
    point_index = nodes.new('GeometryNodeInputIndex')
    object_info = nodes.new('GeometryNodeObjectInfo')
    object_info.inputs['Object'].default_value = prototype
    object_info.inputs['As Instance'].default_value = True
    instance = nodes.new('GeometryNodeInstanceOnPoints')
    links.new(group_input.outputs['Geometry'], instance.inputs['Points'])
    links.new(object_info.outputs['Geometry'], instance.inputs['Instance'])

    compare = nodes.new('FunctionNodeCompare')
    compare.data_type = 'INT'
    compare.operation = 'EQUAL'
    compare.inputs['B'].default_value = 0
    links.new(point_index.outputs['Index'], compare.inputs['A'])
    tint = nodes.new('GeometryNodeSwitch')
    tint.input_type = 'RGBA'
    tint.inputs['False'].default_value = (0, 1, 0, 1)
    tint.inputs['True'].default_value = (1, 0, 0, 1)
    links.new(compare.outputs['Result'], tint.inputs['Switch'])

    store = nodes.new('GeometryNodeStoreNamedAttribute')
    store.domain = 'INSTANCE'
    store.data_type = 'FLOAT_COLOR'
    store.inputs['Name'].default_value = 'decal_tint'
    links.new(tint.outputs['Output'], store.inputs['Value'])
    links.new(instance.outputs['Instances'], store.inputs['Geometry'])
    links.new(store.outputs['Geometry'], group_output.inputs['Geometry'])
    scatter.modifiers.new('Scatter decals', 'NODES').node_group = tree

    with tempfile.TemporaryDirectory() as folder:
        passes = render(scene, Path(folder), 'geometry-nodes-decals')
        outside = rgb(passes, 0.05)
        assert outside[2] > 0.85, outside
        check(rgb(passes), outside, 'hidden prototype between instances')
        check(rgb(passes, 0.29), (outside[2], 0, 0), 'first instance')
        check(rgb(passes, 0.71), (0, outside[2], 0), 'second instance')
        realize = nodes.new('GeometryNodeRealizeInstances')
        links.new(store.outputs['Geometry'], realize.inputs['Geometry'])
        links.new(realize.outputs['Geometry'], group_output.inputs['Geometry'])
        realized = render(scene, Path(folder), 'realize-removes-projectors')
        check(rgb(realized, 0.29), rgb(passes), 'realized empty')

        # Exercise long draw ranges with unique per-instance color and coverage. Each grid
        # cell covers four pixels in each direction, leaving a gap around its projector.
        links.new(instance.outputs['Instances'], group_output.inputs['Geometry'])
        cols, rows = 60, 50
        scene.render.resolution_x = scene.render.resolution_y = cols * 4
        step = scene.camera.data.ortho_scale / cols
        prototype.decal_size = (step * 0.8, step * 0.8, 0.25)
        point_mesh.clear_geometry()
        points = [((x + 0.5 - cols / 2) * step, (y + 0.5 - rows / 2) * step, 0)
                  for y in range(rows) for x in range(cols)]
        point_mesh.from_pydata(points, [], [])
        indices = np.arange(len(points))
        colors = np.column_stack((indices % 2, (indices // 2) % 2, np.zeros(len(points)), np.ones(len(points))))
        opacity = (indices % 5 + 1) / 5
        attr = point_mesh.attributes.new('decal_tint', 'FLOAT_COLOR', 'POINT')
        attr.data.foreach_set('color', colors.astype('f').ravel())
        attr = point_mesh.attributes.new('coverage', 'FLOAT', 'POINT')
        attr.data.foreach_set('value', opacity.astype('f'))
        point_mesh.update()
        alpha = decal_material.node_tree.nodes.new('ShaderNodeAttribute')
        alpha.attribute_type = 'INSTANCER'
        alpha.attribute_name = 'coverage'
        decal_material.node_tree.links.new(alpha.outputs['Fac'], decal_shader.inputs['Alpha'])
        grid = render(scene, Path(folder), 'grid')['Diffuse Color']
        samples = np.stack([grid[c][22:222:4, 2::4] for c in 'RGB'], axis=-1).reshape(-1, 3)
        expected = colors[:, :3] * outside[2] * opacity[:, None] + outside * (1 - opacity[:, None])
        np.testing.assert_allclose(samples, expected, atol=0.025)


scene = setup_scene()
bpy.context.view_layer.use_pass_diffuse_color = True
bpy.context.view_layer.use_pass_glossy_color = True
bpy.ops.mesh.primitive_plane_add(size=5)
ground = bpy.context.object
receiver, base = paint('Ground', (0, 0, 1))
ground.data.materials.append(receiver)
bpy.ops.object.empty_add(type='DECAL')
decal = bpy.context.object
decal.decal_size = (2, 2, 1)
material, shader = paint('Red', (1, 0, 0))
decal.decal_material = material

with tempfile.TemporaryDirectory() as folder:
    directory = Path(folder)
    result = render(scene, directory, 'paint')
    red = rgb(result)
    blue = rgb(result, 0.1)
    assert red[0] > 0.85 and red[2] < 0.01 and blue[2] > 0.85, (red, blue)
    decal.decal_opacity = 0.5
    shader.inputs['Alpha'].default_value = 0.5
    check(rgb(render(scene, directory, 'coverage')), red * 0.25 + blue * 0.75, 'coverage')
    decal.decal_opacity = 1
    shader.inputs['Alpha'].default_value = 1
    ground.receives_decals = False
    check(rgb(render(scene, directory, 'object-mask')), blue, 'object mask')
    ground.receives_decals = True
    receiver.decal_receive_color = False
    check(rgb(render(scene, directory, 'material-mask')), blue, 'material mask')
    receiver.decal_receive_color = True
    decal.location.z = 1
    check(rgb(render(scene, directory, 'depth')), blue, 'depth clip')
    decal.location.z = 0
    decal.rotation_euler.x = pi
    check(rgb(render(scene, directory, 'backface')), blue, 'backface')
    decal.rotation_euler.x = 0
    decal.decal_edge_fade = 1
    result = render(scene, directory, 'edges')
    assert 0.05 < rgb(result, 0.68)[0] < 0.5, rgb(result, 0.68)
    decal.decal_edge_fade = 0
    decal.decal_screen_fade = 1
    check(rgb(render(scene, directory, 'screen')), (red + blue) * 0.5, 'screen fade')
    decal.decal_screen_fade = 0

    upper = decal.copy()
    scene.collection.objects.link(upper)
    upper.decal_material, _ = paint('Green', (0, 1, 0))
    upper.decal_sort_order = 1
    upper.decal_opacity = 0.5
    check(rgb(render(scene, directory, 'over')), (red[0] / 2, red[0] / 2, 0), 'over')
    upper.decal_sort_order = -1
    check(rgb(render(scene, directory, 'under')), red, 'under')
    bpy.data.objects.remove(upper, do_unlink=True)

    image = bpy.data.images.new('Projection', width=2, height=2, alpha=True, float_buffer=True)
    image.pixels[:] = [1, 0, 0, 1, 0, 1, 0, 0] * 2
    image.update()
    texture = material.node_tree.nodes.new('ShaderNodeTexImage')
    texture.image = image
    texture.interpolation = 'Closest'
    links = material.node_tree.links
    links.new(texture.outputs['Color'], shader.inputs['Base Color'])
    links.new(texture.outputs['Alpha'], shader.inputs['Alpha'])
    result = render(scene, directory, 'projected-image')
    check(rgb(result, 0.38), red, 'left pixel')
    check(rgb(result, 0.62), blue, 'right transparent pixel')
    decal.scale.x = -1
    result = render(scene, directory, 'mirrored-image')
    check(rgb(result, 0.38), blue, 'mirrored transparent pixel')
    check(rgb(result, 0.62), red, 'mirrored red pixel')
    decal.scale.x = 1
    material.node_tree.nodes.remove(texture)

    attribute = material.node_tree.nodes.new('ShaderNodeAttribute')
    attribute.attribute_type = 'OBJECT'
    attribute.attribute_name = 'opacity'
    decal['opacity'] = 0.25
    links.new(attribute.outputs['Fac'], shader.inputs['Alpha'])
    check(rgb(render(scene, directory, 'object-property')), red * 0.25 + blue * 0.75, 'property')
    material.node_tree.nodes.remove(attribute)

    base.inputs['Metallic'].default_value = 1
    decal.decal_write_metallic = True
    result = render(scene, directory, 'metal')
    check(rgb(result), red, 'metal to dielectric')
    check(rgb(result, 0.1), (0, 0, 0), 'preserved metal')
    base.inputs['Metallic'].default_value = 0
    decal.decal_write_metallic = False
    decal.decal_write_color = False
    decal.decal_write_normal = True
    normal = material.node_tree.nodes.new('ShaderNodeNormalMap')
    normal.inputs['Color'].default_value = (0.8, 0.5, 0.9, 1)
    material.node_tree.links.new(normal.outputs[0], shader.inputs['Normal'])
    result = render(scene, directory, 'normal')
    check(rgb(result), blue, 'normal only')
    check(pixel(result, 'Normal', 'XYZ'), (0.6, 0, 0.8), 'projected normal')
    decal.rotation_euler.z = pi / 2
    result = render(scene, directory, 'rotated-normal')
    check(pixel(result, 'Normal', 'XYZ'), (0, 0.6, 0.8), 'rotated normal')
    decal.scale.x = -1
    result = render(scene, directory, 'mirrored-normal')
    check(pixel(result, 'Normal', 'XYZ'), (0, -0.6, 0.8), 'mirrored normal')

    # A narrow highlight distinguishes the roughness effect from simple color compositing.
    bpy.ops.object.light_add(type='SUN', location=(0, 0, 4))
    bpy.context.object.data.energy = 2
    decal.decal_write_normal = False
    base.inputs['Roughness'].default_value = 0.8
    for channel, socket, target in [('roughness', 'Roughness', 0.4),
                                    ('specular', 'Specular IOR Level', 0.0)]:
        write = 'decal_write_' + channel
        receive = 'decal_receive_' + channel
        original = base.inputs[socket].default_value
        shader.inputs[socket].default_value = target
        setattr(decal, write, True)
        projected = pixel(render(scene, directory, channel))
        setattr(receiver, receive, False)
        masked = pixel(render(scene, directory, channel + '-masked'))
        setattr(decal, write, False)
        base.inputs[socket].default_value = target
        reference = pixel(render(scene, directory, channel + '-reference'))
        assert abs(reference[0] - masked[0]) > 0.01, (channel, reference, masked)
        assert np.allclose(projected, reference, rtol=0.04, atol=0.003), (channel, projected, reference)
        base.inputs[socket].default_value = original
        setattr(receiver, receive, True)
print('Decal rendering passed', gpu.platform.backend_type_get())
test_geometry_nodes_instances()
print('Decal Geometry Nodes instances passed')
