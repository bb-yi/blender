# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""EEVEE render tests for G-buffer Output's visible surface and native render passes."""

import os
from pathlib import Path
import tempfile

import bpy
import gpu
import numpy as np
import OpenImageIO as oiio


PLATE_COLOR = (0.75, 0.11, 0.08, 1.0)
MESH_COLOR = (0.12, 0.73, 0.10, 1.0)
SKY_COLOR = (0.04, 0.12, 0.7, 1.0)
PLATE_NORMAL = (0.6, 0.0, 0.8)


def setup_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.eevee.taa_render_samples = 1
    scene.view_settings.view_transform = 'Standard'
    scene.view_settings.look = 'None'
    scene.render.image_settings.media_type = 'MULTI_LAYER_IMAGE'
    scene.render.image_settings.file_format = 'OPEN_EXR_MULTILAYER'
    scene.render.image_settings.color_depth = '32'
    view_layer = bpy.context.view_layer
    view_layer.use_pass_z = True
    view_layer.use_pass_normal = True
    view_layer.use_pass_position = True
    camera = bpy.data.objects.new('Camera', bpy.data.cameras.new('Camera'))
    scene.collection.objects.link(camera)
    camera.data.type = 'ORTHO'
    camera.data.ortho_scale = 4.0
    camera.data.clip_end = 100.0
    camera.location.z = 6.0
    scene.camera = camera
    scene.world = None
    return scene


def material_tree(name):
    material = bpy.data.materials.new(name)
    tree = material.node_tree
    tree.nodes.clear()
    return material, tree, tree.nodes.new('ShaderNodeOutputMaterial')


def emission_material(name, color):
    material, tree, surface = material_tree(name)
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = color
    tree.links.new(emission.outputs[0], surface.inputs['Surface'])
    return material


def make_plane(name, material, z, size=4.0):
    half = size / 2.0
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata([(-half, -half, 0.0), (half, -half, 0.0),
                      (half, half, 0.0), (-half, half, 0.0)], [], [(0, 1, 2, 3)])
    mesh.materials.append(material)
    plane = bpy.data.objects.new(name, mesh)
    plane.location.z = z
    bpy.context.scene.collection.objects.link(plane)
    return plane


def make_world(scene, color):
    world = bpy.data.worlds.new('Background')
    world.use_nodes = True
    world.node_tree.nodes['Background'].inputs['Color'].default_value = color
    scene.world = world
    return world.node_tree


def gbuffer_final_color(output):
    return next(socket for socket in output.inputs if socket.identifier == 'External Color')


def link_value(tree, target, value):
    node = tree.nodes.new('ShaderNodeValue')
    node.outputs[0].default_value = value
    tree.links.new(node.outputs[0], target)
    return node.outputs[0]


def link_color(tree, target, value):
    node = tree.nodes.new('ShaderNodeRGB')
    node.outputs[0].default_value = value
    tree.links.new(node.outputs[0], target)
    return node.outputs[0]


def link_vector(tree, target, value):
    node = tree.nodes.new('ShaderNodeCombineXYZ')
    for socket, component in zip(node.inputs, value):
        socket.default_value = component
    tree.links.new(node.outputs[0], target)
    return node


def render(scene, directory, label):
    path = directory / f'{label}.exr'
    scene.render.filepath = str(path)
    bpy.context.view_layer.update()
    bpy.ops.render.render(write_still=True)
    reader = oiio.ImageInput.open(str(path))
    assert reader is not None, f'Missing render {path}: {oiio.geterror()}'
    passes = {}
    try:
        index = 0
        while reader.seek_subimage(index, 0):
            spec = reader.spec()
            values = np.asarray(reader.read_image(format=oiio.FLOAT)).reshape(
                spec.height, spec.width, spec.nchannels
            )
            for channel, value in zip(spec.channelnames, np.moveaxis(values, -1, 0)):
                _, pass_name, component = channel.rsplit('.', 2)
                passes.setdefault(pass_name, {})[component] = np.flipud(value).copy()
            index += 1
    finally:
        reader.close()
    return passes


def pixel(passes, name='Combined', components='RGBA', u=0.5, v=0.5):
    channels = passes[name]
    height, width = next(iter(channels.values())).shape
    return tuple(float(channels[c][int(v * height), int(u * width)]) for c in components)


def assert_close(label, actual, expected, tolerance=0.005):
    assert np.allclose(actual, expected, atol=tolerance, rtol=0), (label, actual, expected)


def test_mute_updates_material():
    setup_scene()
    material = emission_material('Carrier', SKY_COLOR)
    make_plane('Carrier', material, 0.0)
    tree = material.node_tree
    output = tree.nodes.new('ShaderNodeOutputGBuffer')
    link_color(tree, gbuffer_final_color(output), PLATE_COLOR)
    bpy.context.view_layer.update()

    # A fresh render rebuilds the material even if the viewport missed the change.
    shading_updates = set()

    def record_updates(scene, depsgraph):
        shading_updates.update(update.id.original for update in depsgraph.updates if update.is_updated_shading)

    bpy.app.handlers.depsgraph_update_post.append(record_updates)
    try:
        for muted in (True, False):
            shading_updates.clear()
            output.mute = muted
            bpy.context.view_layer.update()
            assert material in shading_updates, f'Missing material shading update for mute={muted}'
    finally:
        bpy.app.handlers.depsgraph_update_post.remove(record_updates)


def test_object(directory):
    scene = setup_scene()
    bpy.context.view_layer.use_pass_emit = True
    plate = emission_material('Plate material', SKY_COLOR)
    tree = plate.node_tree
    output = tree.nodes.new('ShaderNodeOutputGBuffer')
    color = gbuffer_final_color(output)
    assert output.surface_source == 'UNLIT'
    assert not color.is_unavailable and 'Base Color' not in output.inputs
    assert {'Depth', 'Normal', 'Coverage'} <= {socket.identifier for socket in output.inputs}
    assert output.inputs['Coverage'].default_value == 1.0
    link_color(tree, color, PLATE_COLOR)
    depth = link_value(tree, output.inputs['Depth'], 4.0)
    link_vector(tree, output.inputs['Normal'], PLATE_NORMAL)
    make_plane('Plate carrier', plate, 0.0)
    occluder_material = emission_material('Real mesh material', MESH_COLOR)
    occluder = make_plane('Real mesh', occluder_material, 1.0)

    # Final Color replaces even the attached NPR output. Its material AOV still
    # belongs to the same visible fragment as Depth, Normal, and Combined.
    npr = bpy.data.node_groups.new('NPR replacement', 'ShaderNodeTree')
    npr_output = npr.nodes.new('ShaderNodeNPR_Output')
    link_color(npr, npr_output.inputs['Color'], (0.9, 0.2, 0.75, 1.0))
    tree.nodes.get('Material Output').nprtree = npr
    aov = bpy.context.view_layer.aovs.add()
    aov.name = 'TestMask'
    aov.type = 'VALUE'
    for owner, value in ((plate, 0.8), (occluder_material, 0.3)):
        writer = owner.node_tree.nodes.new('ShaderNodeOutputAOV')
        writer.aov_name = aov.name
        writer.inputs['Value'].default_value = value

    front = render(scene, directory, 'object-front')
    assert_close('Final Color replaces material and NPR output', pixel(front), PLATE_COLOR)
    assert_close('Mesh Final Color excluded from Emission',
                 pixel(front, 'Emission', 'RGB'), (0.0,) * 3)
    assert_close('Absolute object depth', pixel(front, 'Depth', 'Z'), (4.0,))
    assert_close('Position matches depth', pixel(front, 'Position', 'XYZ')[2], 2.0)
    assert_close('Imported world normal', pixel(front, 'Normal', 'XYZ'), PLATE_NORMAL)
    assert_close('Winning object AOV', pixel(front, aov.name, 'X'), (0.8,))

    # Positive legacy offset pulls the carrier forward. If it were added to the absolute
    # value, this offset would also pull the second case in front of the real mesh.
    legacy = tree.nodes.get('Material Output').inputs['Depth Offset']
    link_value(tree, legacy, 3.0)
    depth.default_value = 7.0
    back = render(scene, directory, 'object-back')
    assert_close('Absolute Depth takes precedence over Depth Offset', pixel(back), MESH_COLOR)
    assert_close('Mesh shader emission is preserved', pixel(back, 'Emission', 'RGB'), MESH_COLOR[:3])
    assert_close('Real mesh depth survived conflicting offset', pixel(back, 'Depth', 'Z'), (5.0,))
    assert_close('Hidden plate cannot change AOV', pixel(back, aov.name, 'X'), (0.3,))

    depth.default_value = 4.0
    coverage = link_value(tree, output.inputs['Coverage'], 0.49)
    hole = render(scene, directory, 'object-coverage-hole')
    assert_close('Coverage hole', pixel(hole), MESH_COLOR)
    coverage.default_value = 0.5
    edge = render(scene, directory, 'object-coverage-cutoff')
    assert_close('Coverage reaches cutoff', pixel(edge), PLATE_COLOR)

    for name in ('Depth', 'Normal', 'Coverage'):
        tree.links.remove(output.inputs[name].links[0])
    legacy_depth = render(scene, directory, 'object-legacy-depth-offset')
    assert_close('Legacy Depth Offset works without an absolute Depth link', pixel(legacy_depth), PLATE_COLOR)
    assert_close('Legacy Depth Offset Z', pixel(legacy_depth, 'Depth', 'Z'), (3.0,))

    tree.links.remove(legacy.links[0])
    occluder.hide_render = True
    native_depth = render(scene, directory, 'object-color-only')
    assert_close('Final Color with native depth', pixel(native_depth), PLATE_COLOR)
    assert_close('No depth override without a link', pixel(native_depth, 'Depth', 'Z'), (6.0,))

    tree.links.remove(color.links[0])
    color.default_value = MESH_COLOR
    output.inputs['External Strength'].default_value = 0.5
    constant = render(scene, directory, 'object-unlit-constant')
    assert_close('Unlinked Unlit', pixel(constant, components='RGB'), np.array(MESH_COLOR[:3]) * 0.5)
    output.inputs['External Strength'].default_value = 1.0
    output.surface_source = 'MATERIAL'
    regular = render(scene, directory, 'object-empty-output')
    assert_close('Material uses NPR', pixel(regular), (0.9, 0.2, 0.75, 1.0))

    group = bpy.data.node_groups.new('Optional G-buffer color', 'ShaderNodeTree')
    group.interface.new_socket(name='Color', in_out='OUTPUT', socket_type='NodeSocketColor').hide_value = True
    group_output = group.nodes.new('NodeGroupOutput')
    group_node = tree.nodes.new('ShaderNodeGroup')
    group_node.node_tree = group
    output.surface_source = 'UNLIT'
    tree.links.new(group_node.outputs['Color'], color)

    link_color(group, group_output.inputs['Color'], PLATE_COLOR)
    direct_group = render(scene, directory, 'object-group-color-direct')
    assert_close('Linked group color replaces NPR', pixel(direct_group), PLATE_COLOR)

    group.interface.new_socket(name='Value', in_out='INPUT', socket_type='NodeSocketFloat').hide_value = True
    group_input = group.nodes.new('NodeGroupInput')
    group.links.new(group_input.outputs['Value'], group_output.inputs['Color'])
    converted = render(scene, directory, 'object-group-color-unset')
    assert_close('Unset value keeps G-buffer default after conversion', pixel(converted), MESH_COLOR)
    link_value(tree, group_node.inputs['Value'], 0.375)
    connected = render(scene, directory, 'object-group-color-connected')
    assert_close('Connected scalar overrides G-buffer default', pixel(connected), (0.375, 0.375, 0.375, 1.0))


def test_animated_unlinked_coverage(directory):
    scene = setup_scene()
    material = emission_material('Animated coverage material', PLATE_COLOR)
    output = material.node_tree.nodes.new('ShaderNodeOutputGBuffer')
    output.surface_source = 'MATERIAL'
    coverage = output.inputs['Coverage']
    coverage.default_value = 1.0
    coverage.keyframe_insert(data_path='default_value', frame=1)
    coverage.default_value = 0.25
    coverage.keyframe_insert(data_path='default_value', frame=2)
    coverage.default_value = 1.0
    make_plane('Animated coverage carrier', material, 0.0)
    make_plane('Animated coverage back mesh', emission_material('Coverage back mesh', MESH_COLOR),
               -1.0)

    scene.frame_set(1)
    full_coverage = render(scene, directory, 'object-animated-coverage-full')
    assert_close('Animated unlinked Coverage starts opaque', pixel(full_coverage), PLATE_COLOR)

    scene.frame_set(2)
    coverage_hole = render(scene, directory, 'object-animated-coverage-hole')
    assert_close('Animated unlinked Coverage reveals the back mesh', pixel(coverage_hole),
                 MESH_COLOR)


def test_float_socket_pass_isolation(directory):
    scene = setup_scene()
    make_plane('Back mesh', emission_material('Back material', MESH_COLOR), -1.0)

    # Use the same float and graph in both materials. Only the destination socket differs.
    for name, x in (('Depth', -1.0), ('Coverage', 1.0)):
        material = emission_material(name, PLATE_COLOR)
        tree = material.node_tree
        output = tree.nodes.new('ShaderNodeOutputGBuffer')
        output.surface_source = 'MATERIAL'
        link_value(tree, output.inputs[name], 0.25)
        plane = make_plane(name, material, 0.0, size=2.0)
        plane.location.x = x

    passes = render(scene, directory, 'float-socket-pass-isolation')
    assert_close('Depth-only retains surface color', pixel(passes, u=0.25), PLATE_COLOR)
    assert_close('Depth-only overrides depth', pixel(passes, 'Depth', 'Z', u=0.25), (0.25,))
    assert_close('Coverage-only reveals back mesh', pixel(passes, u=0.75), MESH_COLOR)
    assert_close('Coverage-only leaves back depth', pixel(passes, 'Depth', 'Z', u=0.75), (7.0,))


def split_world_depth(tree, output):
    window = tree.nodes.new('ShaderNodeTexCoord')
    separate = tree.nodes.new('ShaderNodeSeparateXYZ')
    left = tree.nodes.new('ShaderNodeMath')
    left.operation = 'LESS_THAN'
    left.inputs[1].default_value = 0.5
    depth = tree.nodes.new('ShaderNodeMath')
    depth.operation = 'MULTIPLY'
    depth.inputs[1].default_value = 3.0
    tree.links.new(window.outputs['Window'], separate.inputs[0])
    tree.links.new(separate.outputs['X'], left.inputs[0])
    tree.links.new(left.outputs[0], depth.inputs[0])
    tree.links.new(depth.outputs[0], output.inputs['Depth'])


def test_world(directory):
    scene = setup_scene()
    bpy.context.view_layer.use_pass_emit = True
    tree = make_world(scene, SKY_COLOR)
    output = tree.nodes.new('ShaderNodeOutputGBuffer')
    link_color(tree, gbuffer_final_color(output), PLATE_COLOR)
    split_world_depth(tree, output)
    link_vector(tree, output.inputs['Normal'], PLATE_NORMAL)

    capture_camera = scene.camera.copy()
    capture_camera.location.x = 6.0
    scene.collection.objects.link(capture_camera)
    capture = scene.eevee.render_textures.add()
    capture.enabled = capture.use_compositor_output = True
    capture.camera = capture_camera
    capture.source, capture.format, capture.update_mode = 'COLOR', 'RGBA16F', 'EVERY_FRAME'
    capture.resolution_x = capture.resolution_y = 64
    capture_pass = f'RenderTexture_{capture.uid}'

    world_only = render(scene, directory, 'world-only')
    assert_close('Finite World Color', pixel(world_only, u=0.25), PLATE_COLOR)
    assert_close('Zero-depth World Color', pixel(world_only, u=0.75), PLATE_COLOR)
    for u in (0.25, 0.75):
        assert_close('World Final Color excluded from Emission',
                     pixel(world_only, 'Emission', 'RGB', u=u), (0.0,) * 3)
    assert_close('Finite World depth', pixel(world_only, 'Depth', 'Z', u=0.25), (3.0,))
    assert_close('Finite World Normal', pixel(world_only, 'Normal', 'XYZ', u=0.25), PLATE_NORMAL)
    assert pixel(world_only, 'Depth', 'Z', u=0.75) == (1e10,)
    assert_close('Capture excludes finite World surface',
                 pixel(world_only, capture_pass, 'RGB', u=0.25), SKY_COLOR[:3])
    assert_close('Capture excludes infinite World Color',
                 pixel(world_only, capture_pass, 'RGB', u=0.75), SKY_COLOR[:3])
    scene.eevee.render_textures.remove(0)

    scene.render.film_transparent = True
    transparent = render(scene, directory, 'world-transparent')
    assert_close('Film Transparent keeps finite World surface', pixel(transparent, u=0.25), PLATE_COLOR)
    assert_close('Film Transparent excludes sky', pixel(transparent, u=0.75), (0.0,) * 4)
    scene.render.film_transparent = False

    blocker = make_plane('Real surface', emission_material('Foreground', MESH_COLOR), 2.0)
    back = render(scene, directory, 'world-mesh-behind')
    assert_close('Finite World occludes real mesh', pixel(back, u=0.25), PLATE_COLOR)
    assert_close('Real mesh occludes zero-depth sky', pixel(back, u=0.75), MESH_COLOR)
    blocker.location.z = 3.0
    tie = render(scene, directory, 'world-mesh-tie')
    assert_close('Real mesh wins equal World depth', pixel(tie, u=0.25), MESH_COLOR)
    blocker.location.z = 4.0
    front = render(scene, directory, 'world-mesh-in-front')
    assert_close('Real mesh occludes finite World', pixel(front, u=0.25), MESH_COLOR)

    link_value(tree, output.inputs['Coverage'], 0.1)
    blocker.hide_render = True
    holes = render(scene, directory, 'world-coverage-hole')
    assert_close('Coverage hole leaves World Output visible', pixel(holes, u=0.25), SKY_COLOR)
    assert_close('Coverage hole also cuts infinite World Color', pixel(holes, u=0.75), SKY_COLOR)


def test_world_visibility_coordinates(directory):
    scene = setup_scene()
    tree = make_world(scene, SKY_COLOR)
    output = tree.nodes.new('ShaderNodeOutputGBuffer')
    link_color(tree, gbuffer_final_color(output), PLATE_COLOR)
    split_world_depth(tree, output)

    geometry = tree.nodes.new('ShaderNodeNewGeometry')
    camera = tree.nodes.new('ShaderNodeCameraData')
    window = tree.nodes.new('ShaderNodeTexCoord')

    def math_value(operation, a, b=0.0, c=0.0):
        node = tree.nodes.new('ShaderNodeMath')
        node.operation = operation
        for socket, value in zip(node.inputs, (a, b, c)):
            if isinstance(value, bpy.types.NodeSocket):
                tree.links.new(value, socket)
            else:
                socket.default_value = value
        return node.outputs[0]

    position = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(geometry.outputs['Position'], position.inputs[0])
    near_origin = math_value('LESS_THAN', math_value('ABSOLUTE', position.outputs['Z']), 2.0)
    tree.links.new(math_value('MULTIPLY', near_origin, 3.0), output.inputs['Depth'])
    # The shared camera-domain sample evaluates to zero depth in both passes.
    procedural = render(scene, directory, 'world-procedural-position-depth')
    assert_close('Procedural zero depth displays Final Color as sky', pixel(procedural), PLATE_COLOR)
    assert pixel(procedural, 'Depth', 'Z') == (1e10,)

    split_world_depth(tree, output)
    normal = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(geometry.outputs['Normal'], normal.inputs[0])
    xy = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(window.outputs['Window'], xy.inputs[0])
    world_z = position.outputs['Z']
    camera_depth = camera.outputs['View Z Depth']
    same_position = math_value('COMPARE', math_value('ADD', world_z, camera_depth),
                               scene.camera.location.z, 0.001)
    camera_domain = math_value('LESS_THAN', world_z, -2.0)
    camera_normal = math_value('GREATER_THAN', normal.outputs['Z'], 0.99)
    window_mask = math_value('LESS_THAN', xy.outputs['Y'], 0.5)
    coverage = math_value('MULTIPLY', same_position, camera_domain)
    coverage = math_value('MULTIPLY', coverage, camera_normal)
    tree.links.new(math_value('MULTIPLY', coverage, window_mask), output.inputs['Coverage'])

    passes = render(scene, directory, 'world-visibility-coordinates')
    for u, depth in ((0.25, (3.0,)), (0.75, (1e10,))):
        assert_close('World visibility sample', pixel(passes, u=u, v=0.25), PLATE_COLOR)
        assert_close('World visibility depth', pixel(passes, 'Depth', 'Z', u=u, v=0.25), depth)
        assert_close('World visibility hole', pixel(passes, u=u, v=0.75), SKY_COLOR)
        assert pixel(passes, 'Depth', 'Z', u=u, v=0.75) == (1e10,)


def test_world_perspective_depth(directory):
    scene = setup_scene()
    scene.camera.data.type = 'PERSP'
    scene.camera.data.clip_start = 0.1
    mesh_depth = 97.0
    plane = emission_material('Distant mesh', MESH_COLOR)
    make_plane('Distant mesh', plane, scene.camera.location.z - mesh_depth, size=40.0)

    tree = make_world(scene, SKY_COLOR)
    output = tree.nodes.new('ShaderNodeOutputGBuffer')
    link_color(tree, gbuffer_final_color(output), PLATE_COLOR)
    depth = link_value(tree, output.inputs['Depth'], mesh_depth)

    # Near the far clip plane, both fragments need to agree in projected depth at a tie.
    for label, value, expected_color in (
            ('tie', mesh_depth, MESH_COLOR),
            ('world-closer', mesh_depth - 0.01, PLATE_COLOR),
            ('world-farther', mesh_depth + 0.01, MESH_COLOR)):
        depth.default_value = value
        passes = render(scene, directory, f'world-perspective-{label}')
        assert_close(label, pixel(passes), expected_color)
        assert_close(label, pixel(passes, 'Depth', 'Z'), (min(mesh_depth, value),))


def make_screen_raycast_quads(scene):
    material, tree, surface = material_tree('Screen Raycast reader')
    ray = tree.nodes.new('ShaderNodeRaycast')
    ray.tracing_mode = 'SCREEN'
    link_vector(tree, ray.inputs['Position'], (0.1, 0.0, 4.0))
    link_vector(tree, ray.inputs['Direction'], (0.8, 0.0, -2.0))
    ray.inputs['Length'].default_value = 4.0
    split_normal = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(ray.outputs['Hit Normal'], split_normal.inputs[0])
    result = tree.nodes.new('ShaderNodeCombineColor')
    tree.links.new(ray.outputs['Is Hit'], result.inputs['Red'])
    tree.links.new(ray.outputs['Self Hit'], result.inputs['Green'])
    tree.links.new(split_normal.outputs['Z'], result.inputs['Blue'])
    emission = tree.nodes.new('ShaderNodeEmission')
    tree.links.new(result.outputs[0], emission.inputs['Color'])
    tree.links.new(emission.outputs[0], surface.inputs['Surface'])

    # The left quad reads a ray directed at the right quad of the same object. Both face +Z.
    mesh = bpy.data.meshes.new('Screen Raycast quads')
    mesh.from_pydata([(-2, -2, 4), (0, -2, 4), (0, 2, 4), (-2, 2, 4),
                      (0, -2, 2), (2, -2, 2), (2, 2, 2), (0, 2, 2)],
                     [], [(0, 1, 2, 3), (4, 5, 6, 7)])
    mesh.materials.append(material)
    obj = bpy.data.objects.new(mesh.name, mesh)
    scene.collection.objects.link(obj)
    return obj, material


def test_world_preserves_screen_raycast(directory):
    scene = setup_scene()
    obj, material = make_screen_raycast_quads(scene)

    baseline = render(scene, directory, 'raycast-mesh-only')
    assert_close('Screen ray hits original geometry, ID and normal', pixel(baseline, u=0.25), (1.0,) * 4)
    assert_close('Ray target mesh depth', pixel(baseline, 'Depth', 'Z', u=0.75), (4.0,))

    world = make_world(scene, SKY_COLOR)
    output = world.nodes.new('ShaderNodeOutputGBuffer')
    link_color(world, gbuffer_final_color(output), PLATE_COLOR)
    link_value(world, output.inputs['Depth'], 3.0)
    link_vector(world, output.inputs['Normal'], (1.0, 0.0, 0.0))
    plate = render(scene, directory, 'raycast-world-surface')
    assert_close('World surface visibly replaces ray target', pixel(plate, u=0.75), PLATE_COLOR)
    assert_close('World depth replaces ray target depth', pixel(plate, 'Depth', 'Z', u=0.75), (3.0,))
    assert_close('World retains the screen ray hit, ID and normal', pixel(plate, u=0.25), pixel(baseline, u=0.25))

    obj.visible_raycast = False
    hidden = render(scene, directory, 'raycast-hidden-mesh')
    assert_close('Screen ray misses with mesh visibility off', pixel(hidden, u=0.25), (0.0, 0.0, 0.0, 1.0))
    assert_close('Hidden-from-raycast mesh stays visible', pixel(hidden, 'Depth', 'Z', u=0.25), (2.0,))

    scene.eevee.use_raytracing = True
    scene.eevee.use_fast_gi = False
    scene.eevee.ray_tracing_method = 'SCREEN'
    obj.visible_raycast = True
    material.use_raytrace_refraction = True
    depth_link = output.inputs['Depth'].links[0]
    depth_value = depth_link.from_socket
    world.links.remove(depth_link)
    refracted = render(scene, directory, 'raycast-refraction-no-world-depth')
    assert_close('First refraction layer reads mesh data without a virtual surface',
                 pixel(refracted, u=0.25), (1.0,) * 4)
    world.links.new(depth_value, output.inputs['Depth'])
    refracted = render(scene, directory, 'raycast-refraction-first')
    assert_close('First refraction layer reads the hidden target mesh',
                 pixel(refracted, u=0.25), (1.0,) * 4)
    assert_close('World still wins camera depth', pixel(refracted, 'Depth', 'Z', u=0.75), (3.0,))

    previous_material = emission_material('Earlier refraction surface', MESH_COLOR)
    previous_material.use_raytrace_refraction = True
    previous = make_plane('Earlier refraction layer', previous_material, 1.0, size=1.0)
    previous.location.xy = (0.85, 1.25)
    previous.refraction_layer_index = 0
    obj.refraction_layer_index = 1
    refracted = render(scene, directory, 'raycast-refraction-second')
    assert_close('Later refraction layer updates depth, identity and normal together',
                 pixel(refracted, u=0.25), (1.0,) * 4)
    obj.visible_raycast = False
    hidden = render(scene, directory, 'raycast-refraction-hidden-mesh')
    assert_close('Hide from Raycast excludes both quads from later-layer hits',
                 pixel(hidden, u=0.25, v=0.2), (0.0, 0.0, 0.0, 1.0))


def test_world_raycast_hardware_shadows(directory):
    scene = setup_scene()
    gpu.init()
    if (gpu.platform.backend_type_get() != 'VULKAN' or
            not scene.eevee.is_hardware_raytracing_supported):
        print('Skipping World hardware shadow Raycast regression: Vulkan ray queries are unavailable',
              flush=True)
        return

    obj, material = make_screen_raycast_quads(scene)
    material.use_raytrace_refraction = True

    world = make_world(scene, SKY_COLOR)
    output = world.nodes.new('ShaderNodeOutputGBuffer')
    link_value(world, output.inputs['Depth'], 3.0)
    link_vector(world, output.inputs['Normal'], (0.0, 0.0, 1.0))

    scene.eevee.use_raytracing = True
    scene.eevee.use_fast_gi = False
    scene.eevee.ray_tracing_method = 'PROBE'
    scene.eevee.use_shadows = True
    scene.eevee.use_hardware_raytracing_shadows = True
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    scene.eevee.taa_render_samples = 4
    light = make_light(scene, (-1.0, 0.0, 5.0), 40.0)
    light.shadow_soft_size = 0.0
    light.use_shadow_jitter = False
    caster = make_plane('Screen Raycast World shadow caster',
                        emission_material('Screen Raycast caster', MESH_COLOR), 4.0, size=0.45)
    caster.location.x = -0.5

    shadow_material, shadow_tree, shadow_surface = material_tree(
        'Raycast World hardware shadow receiver')
    principled = shadow_tree.nodes.new('ShaderNodeBsdfPrincipled')
    shadow_tree.links.new(principled.outputs['BSDF'], shadow_surface.inputs['Surface'])
    output.surface_source = 'MATERIAL'
    output.surface_material = shadow_material

    light.use_shadow = False
    unoccluded = render(scene, directory, 'raycast-world-hardware-shadow-unoccluded')
    light.use_shadow = True
    shadowed = render(scene, directory, 'raycast-world-hardware-shadow-occluded')
    expected_hit = (1.0, 1.0, 1.0, 1.0)
    assert_close('Raycast-visible refraction hits the underlying mesh without hardware shadows',
                 pixel(unoccluded, u=0.25), expected_hit)
    assert_close('World hardware shadows preserve the refraction mesh hit, ID and normal',
                 pixel(shadowed, u=0.25), expected_hit)
    assert_close('Hardware shadow falls on the virtual World receiver',
                 pixel(shadowed, 'Depth', 'Z', u=0.55), (3.0,))
    assert_close('World still occludes the ray target for camera rays',
                 pixel(shadowed, 'Depth', 'Z', u=0.75), (3.0,))
    assert pixel(unoccluded, u=0.55)[0] > 0.05
    assert pixel(shadowed, u=0.55)[0] < pixel(unoccluded, u=0.55)[0] * 0.25
    assert pixel(shadowed, u=0.85)[0] > 0.02
    assert_close('Hardware shadow leaves an adjacent World sample lit',
                 pixel(shadowed, u=0.85), pixel(unoccluded, u=0.85), tolerance=0.02)


def test_world_hardware_raycast(directory):
    scene = setup_scene()
    gpu.init()
    if (gpu.platform.backend_type_get() != 'VULKAN' or
            not scene.eevee.is_hardware_raytracing_supported):
        print('Skipping World hardware Raycast test: Vulkan ray queries are unavailable', flush=True)
        return

    # The explicit node should request a hardware scene even with scene raytracing disabled.
    scene.eevee.use_raytracing = False
    weight = 0.375
    attribute_name = 'WorldRaycastWeight'
    target_material = emission_material('Target material', MESH_COLOR)
    target = make_plane('Off-camera Raycast target', target_material, 0.0, size=1.0)
    target.location.x = 10.0
    attribute = target.data.attributes.new(attribute_name, 'FLOAT', 'POINT')
    attribute.data.foreach_set('value', (weight,) * len(target.data.vertices))
    target.data.update()

    def raycast_color(tree):
        ray = tree.nodes.new('ShaderNodeRaycast')
        ray.tracing_mode = 'HARDWARE'
        link_vector(tree, ray.inputs['Position'], (10.13, -0.18, 2.0))
        link_vector(tree, ray.inputs['Direction'], (0.0, 0.0, -1.0))
        ray.inputs['Length'].default_value = 4.0
        ray.sample_attribute_items.new('FLOAT', 'Hit Weight')
        ray.inputs['Hit Weight'].default_value = attribute_name
        normal = tree.nodes.new('ShaderNodeSeparateXYZ')
        tree.links.new(ray.outputs['Hit Normal'], normal.inputs[0])
        color = tree.nodes.new('ShaderNodeCombineColor')
        tree.links.new(ray.outputs['Is Hit'], color.inputs['Red'])
        tree.links.new(ray.outputs['Hit Weight'], color.inputs['Green'])
        tree.links.new(normal.outputs['Z'], color.inputs['Blue'])
        return color.outputs[0]

    def check(label, depth, hit=True):
        passes = render(scene, directory, label)
        rgba = (1.0, weight, 1.0, 1.0) if hit else (0.0, 0.0, 0.0, 1.0)
        assert_close(label, pixel(passes), rgba, tolerance=0.01)
        assert_close(f'{label} depth', pixel(passes, 'Depth', 'Z'), (depth,))

    material, tree, surface = material_tree('Hardware Raycast receiver')
    emission = tree.nodes.new('ShaderNodeEmission')
    tree.links.new(raycast_color(tree), emission.inputs['Color'])
    tree.links.new(emission.outputs[0], surface.inputs['Surface'])
    control = make_plane('Mesh Raycast control', material, 1.0)
    check('mesh-hardware-raycast', 5.0)
    bpy.data.objects.remove(control, do_unlink=True)

    # The sole remaining mesh is outside the camera and its material requests no ray query.
    world = make_world(scene, SKY_COLOR)
    output = world.nodes.new('ShaderNodeOutputGBuffer')
    output.surface_source = 'MATERIAL'
    output.surface_material = material
    link_value(world, output.inputs['Depth'], 3.0)
    link_vector(world, output.inputs['Normal'], (0.0, 0.0, 1.0))
    check('world-surface-hardware-raycast', 3.0)

    tree.links.remove(emission.inputs['Color'].links[0])
    npr = bpy.data.node_groups.new('NPR Hardware Raycast receiver', 'ShaderNodeTree')
    npr_output = npr.nodes.new('ShaderNodeNPR_Output')
    npr.links.new(raycast_color(npr), npr_output.inputs['Color'])
    surface.nprtree = npr
    check('world-npr-hardware-raycast', 3.0)

    target.visible_raycast = False
    check('world-npr-hidden-target', 3.0, hit=False)


def test_world_stencil_feedback(directory):
    scene = setup_scene()
    world = make_world(scene, SKY_COLOR)
    output = world.nodes.new('ShaderNodeOutputGBuffer')
    link_value(world, output.inputs['Depth'], 3.0)
    material, tree, surface = material_tree('World stencil reader')
    output.surface_source = 'MATERIAL'
    output.surface_material = material

    snapshot = tree.nodes.new('ShaderNodeStencilValue')
    writer = tree.nodes.new('ShaderNodeStencilValue')
    writer.source = 'WRITER_SURFACE'
    color = tree.nodes.new('ShaderNodeCombineColor')
    for source, divisor, channel in ((snapshot.outputs['Value'], 15.0, 'Red'),
                                     (writer.outputs['Depth'], 10.0, 'Green'),
                                     (writer.outputs['Value'], 15.0, 'Blue')):
        scaled = tree.nodes.new('ShaderNodeMath')
        scaled.operation = 'DIVIDE'
        scaled.inputs[1].default_value = divisor
        tree.links.new(source, scaled.inputs[0])
        tree.links.new(scaled.outputs[0], color.inputs[channel])
    mix = tree.nodes.new('ShaderNodeMixRGB')
    mix.inputs[1].default_value = PLATE_COLOR
    tree.links.new(writer.outputs['Valid'], mix.inputs[0])
    tree.links.new(color.outputs[0], mix.inputs[2])
    emission = tree.nodes.new('ShaderNodeEmission')
    tree.links.new(mix.outputs[0], emission.inputs['Color'])
    tree.links.new(emission.outputs[0], surface.inputs['Surface'])

    marker = emission_material('Stencil marker', PLATE_COLOR)
    marker.use_stencil = True
    marker.stencil_mode = 'MARKER_ONLY'
    marker.stencil_reference = 5
    marker.stencil_read_mask = marker.stencil_write_mask = 15
    marker.stencil_test = 'ALWAYS'
    marker.stencil_pass_op = 'REPLACE'
    marker.stencil_fail_op = marker.stencil_zfail_op = 'KEEP'
    marker.ztest_mode = 'LESS_EQUAL'
    make_plane('Front stencil writer', marker, 4.0, size=0.8).location.x = -1.0
    make_plane('Rear stencil writer', marker, 2.0, size=0.8)
    foreground = emission_material('Foreground', MESH_COLOR)
    make_plane('Foreground', foreground, 4.0, size=0.8).location.x = 1.25

    passes = render(scene, directory, 'world-stencil-feedback')
    assert_close('World keeps the underlying plate color outside the stencil', pixel(passes, u=0.08), PLATE_COLOR)
    assert_close('World reads both stencil sources at a front marker', pixel(passes, u=0.25), (5 / 15, 0.2, 5 / 15, 1))
    assert_close('World masks the rear snapshot, but reads its writer surface', pixel(passes), (0, 0.4, 5 / 15, 1))
    assert_close('Stencil writers leave the plate depth intact', pixel(passes, 'Depth', 'Z', u=0.25), (3.0,))
    assert_close('World stencil reader stays behind foreground mesh', pixel(passes, u=0.8), MESH_COLOR)

    npr = bpy.data.node_groups.new('World NPR stencil reader', 'ShaderNodeTree')
    npr_snapshot = npr.nodes.new('ShaderNodeStencilValue')
    npr_writer = npr.nodes.new('ShaderNodeStencilValue')
    npr_writer.source = 'WRITER_SURFACE'
    npr_color = npr.nodes.new('ShaderNodeCombineColor')
    for source, divisor, channel in ((npr_snapshot.outputs['Value'], 15.0, 'Red'),
                                     (npr_writer.outputs['Depth'], 10.0, 'Green'),
                                     (npr_writer.outputs['Value'], 15.0, 'Blue')):
        scaled = npr.nodes.new('ShaderNodeMath')
        scaled.operation = 'DIVIDE'
        scaled.inputs[1].default_value = divisor
        npr.links.new(source, scaled.inputs[0])
        npr.links.new(scaled.outputs[0], npr_color.inputs[channel])
    npr_mix = npr.nodes.new('ShaderNodeMixRGB')
    npr_mix.inputs[1].default_value = PLATE_COLOR
    npr.links.new(npr_writer.outputs['Valid'], npr_mix.inputs[0])
    npr.links.new(npr_color.outputs[0], npr_mix.inputs[2])
    npr_output = npr.nodes.new('ShaderNodeNPR_Output')
    npr.links.new(npr_mix.outputs[0], npr_output.inputs['Color'])
    surface.nprtree = npr

    # Leave the material surface independent so the NPR tree is the only stencil reader.
    for node in list(tree.nodes):
        if node not in (surface, emission):
            tree.nodes.remove(node)
    emission.inputs['Color'].default_value = (0.125, 0.375, 0.5, 1.0)

    passes = render(scene, directory, 'world-stencil-feedback-npr-only')
    assert_close('World NPR reads both stencil sources at a front marker',
                 pixel(passes, u=0.25), (5 / 15, 0.2, 5 / 15, 1))
    assert_close('World NPR masks the rear snapshot, but reads its writer surface',
                 pixel(passes), (0, 0.4, 5 / 15, 1))
    assert_close('World NPR stencil reader stays behind foreground mesh',
                 pixel(passes, u=0.8), MESH_COLOR)


def make_light(scene, position, energy):
    data = bpy.data.lights.new('Point', 'POINT')
    data.energy = energy
    data.shadow_soft_size = 0.03
    light = bpy.data.objects.new('Point', data)
    scene.collection.objects.link(light)
    light.location = position
    return data


def test_world_hardware_shadows(directory):
    scene = setup_scene()
    gpu.init()
    if not scene.eevee.is_hardware_raytracing_supported:
        print('Skipping World hardware shadows: Vulkan ray queries are unavailable', flush=True)
        return

    scene.eevee.use_raytracing = True
    scene.eevee.use_fast_gi = False
    scene.eevee.use_shadows = True
    scene.eevee.use_hardware_raytracing_shadows = True
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    scene.eevee.taa_render_samples = 4
    light = make_light(scene, (-1.0, 0.0, 5.0), 40.0)
    light.shadow_soft_size = 0.0
    light.use_shadow_jitter = False

    world = make_world(scene, (0.0, 0.0, 0.0, 1.0))
    output = world.nodes.new('ShaderNodeOutputGBuffer')
    output.surface_source = 'PBR'
    link_value(world, output.inputs['Depth'], 3.0)
    link_color(world, output.inputs['Base Color'], (0.8, 0.8, 0.8, 1.0))
    link_vector(world, output.inputs['Normal'], (0.0, 0.0, 1.0))
    blocker = make_plane('World shadow caster', emission_material('Caster', MESH_COLOR), 4.0,
                         size=0.45)
    blocker.location.x = -0.5
    mesh_material, mesh_tree, surface = material_tree('Ordinary mesh receiver')
    principled = mesh_tree.nodes.new('ShaderNodeBsdfPrincipled')
    principled.inputs['Emission Color'].default_value = (0.8, 0.1, 0.05, 1.0)
    ray = mesh_tree.nodes.new('ShaderNodeRaycast')
    ray.tracing_mode = 'SCREEN'
    link_vector(mesh_tree, ray.inputs['Position'], (1.0, 0.0, 4.0))
    link_vector(mesh_tree, ray.inputs['Direction'], (0.0, 0.0, -1.0))
    ray.inputs['Length'].default_value = 4.0
    principled.inputs['Emission Strength'].default_value = 0.0
    mesh_tree.links.new(ray.outputs['Is Hit'], principled.inputs['Emission Strength'])
    mesh_tree.links.new(principled.outputs[0], surface.inputs['Surface'])
    mesh = make_plane('Adjacent mesh receiver', mesh_material, 3.05, size=0.6)
    mesh.location.x = 1.21

    for method in ('PROBE', 'HARDWARE'):
        scene.eevee.ray_tracing_method = method
        light.use_shadow = False
        lit = render(scene, directory, f'world-{method.lower()}-unoccluded')
        light.use_shadow = True
        shaded = render(scene, directory, f'world-{method.lower()}-shadowed')
        assert_close(f'{method} virtual receiver depth', pixel(shaded, 'Depth', 'Z'), (3.0,))
        unoccluded, occluded = pixel(lit)[0], pixel(shaded)[0]
        assert unoccluded > 0.05 and occluded < unoccluded * 0.25, (method, unoccluded, occluded)
        for u, depth in ((0.65, 3.0), (0.8, 2.95)):
            assert_close(f'{method} unoccluded sample depth', pixel(shaded, 'Depth', 'Z', u=u), (depth,))
            assert pixel(shaded, u=u)[0] > 0.02
            assert_close(f'{method} keeps unoccluded sample lit', pixel(shaded, u=u),
                         pixel(lit, u=u), tolerance=0.02)
    assert_close('Screen raycast on an adjacent mesh remains visible',
                 pixel(shaded, u=0.8), pixel(lit, u=0.8), tolerance=0.02)
    assert pixel(shaded, u=0.8)[0] > 0.5, pixel(shaded, u=0.8)


def test_pbr(directory):
    scene = setup_scene()
    scene.eevee.use_raytracing = False
    scene.eevee.taa_render_samples = 16
    world_tree = make_world(scene, (0.0, 0.0, 0.0, 1.0))
    view_layer = bpy.context.view_layer
    view_layer.use_pass_diffuse_color = True
    view_layer.use_pass_diffuse_direct = True
    view_layer.use_pass_glossy_color = True
    view_layer.use_pass_glossy_direct = True
    view_layer.use_pass_emit = True
    make_light(scene, (3.0, 0.0, 3.25), 115.0).use_shadow = False
    parameters = {
        'Base Color': (0.1, 0.43, 0.29, 1.0),
        'Roughness': 0.36,
        'Metallic': 0.22,
        'Specular IOR Level': 0.4,
        'IOR': 1.62,
        'Transmission Weight': 0.27,
        'Emission Color': (0.11, 0.05, 0.25, 1.0),
        'Emission Strength': 0.24,
    }

    material, tree, surface = material_tree('Principled reference')
    shader = tree.nodes.new('ShaderNodeBsdfPrincipled')
    for name, value in parameters.items():
        shader.inputs[name].default_value = value
    link_vector(tree, shader.inputs['Normal'], PLATE_NORMAL)
    tree.links.new(shader.outputs[0], surface.inputs['Surface'])
    plane = make_plane('Principled reference', material, 2.0)
    reference = render(scene, directory, 'pbr-principled-reference')
    emission = tuple(c * parameters['Emission Strength'] for c in parameters['Emission Color'][:3])
    assert_close('Principled emission', pixel(reference, 'Emission', 'RGB'), emission)
    assert max(pixel(reference, 'Diffuse Direct', 'RGB')) > 0.05, 'Reference must receive light'
    assert max(pixel(reference, 'Glossy Direct', 'RGB')) > 0.05, 'Reference must reflect light'

    # An RGB normal image encodes the signed direction in [0, 1]. Decode it in the shader graph.
    image = bpy.data.images.new('Encoded world normal', width=1, height=1, alpha=True,
                                float_buffer=True, is_data=True)
    image.pixels[:] = tuple(component * 0.5 + 0.5 for component in PLATE_NORMAL) + (1.0,)
    image.update()
    albedo = bpy.data.images.new('Linear albedo', width=1, height=1, alpha=True, float_buffer=True)
    albedo.colorspace_settings.name = 'Linear Rec.709'
    albedo.pixels[:] = parameters['Base Color']
    albedo.update()
    fallback = emission_material('PBR fallback', SKY_COLOR)
    plane.location.z = 0.0
    plane.data.materials[0] = fallback
    for owner, tree in (('object', fallback.node_tree), ('world', world_tree)):
        plane.hide_render = owner == 'world'
        output = tree.nodes.new('ShaderNodeOutputGBuffer')
        if owner == 'world':
            output.surface_material = fallback
        color = gbuffer_final_color(output)
        output.surface_source = 'PBR'
        assert not output.inputs['Base Color'].is_unavailable and color.is_unavailable
        link_value(tree, output.inputs['Depth'], 4.0)
        texture = tree.nodes.new('ShaderNodeTexImage')
        texture.image = image
        texture.interpolation = 'Closest'
        uv = tree.nodes.new('ShaderNodeTexCoord')
        tree.links.new(uv.outputs['Window'], texture.inputs['Vector'])
        decode = tree.nodes.new('ShaderNodeVectorMath')
        decode.operation = 'MULTIPLY_ADD'
        decode.inputs[1].default_value = (2.0,) * 3
        decode.inputs[2].default_value = (-1.0,) * 3
        tree.links.new(texture.outputs['Color'], decode.inputs[0])
        tree.links.new(decode.outputs['Vector'], output.inputs['Normal'])

        assert_close('Default PBR emission color', output.inputs['Emission Color'].default_value[:3],
                     (0.0,) * 3)
        assert output.inputs['Emission Strength'].default_value == 1.0
        output.inputs['Emission Color'].default_value = PLATE_COLOR
        unlinked_value = render(scene, directory, f'{owner}-pbr-unlinked-value')
        assert_close(f'{owner} unlinked PBR emission', pixel(unlinked_value, 'Emission', 'RGB'), PLATE_COLOR[:3])

        roughness = output.inputs['Roughness']
        link_value(tree, roughness, roughness.default_value)
        linked_default = render(scene, directory, f'{owner}-pbr-linked-default')
        assert_close(f'{owner} linked default matches constant', pixel(linked_default), pixel(unlinked_value))
        assert_close(f'{owner} active PBR uses edited unlinked emission',
                     pixel(linked_default, 'Emission', 'RGB'), PLATE_COLOR[:3])
        tree.links.remove(roughness.links[0])
        output.surface_source = 'MATERIAL'
        surface_color = render(scene, directory, f'{owner}-bsdf-restored')
        assert_close(f'{owner} ordinary Surface restored', pixel(surface_color), SKY_COLOR)
        output.surface_source = 'PBR'

        for name, value in parameters.items():
            if name == 'Base Color':
                albedo_texture = tree.nodes.new('ShaderNodeTexImage')
                albedo_texture.image = albedo
                albedo_texture.interpolation = 'Closest'
                tree.links.new(uv.outputs['Window'], albedo_texture.inputs['Vector'])
                tree.links.new(albedo_texture.outputs['Color'], output.inputs[name])
            elif name == 'Metallic':
                link_value(tree, output.inputs[name], value)
            else:
                output.inputs[name].default_value = value
        passes = render(scene, directory, f'{owner}-pbr')
        assert_close(f'{owner} Principled lighting', pixel(passes), pixel(reference), tolerance=0.02)
        assert_close(f'{owner} Principled depth', pixel(passes, 'Depth', 'Z'),
                     pixel(reference, 'Depth', 'Z'))
        assert_close(f'{owner} imported PBR normal', pixel(passes, 'Normal', 'XYZ'), PLATE_NORMAL)
        for name in ('Diffuse Color', 'Glossy Color', 'Emission'):
            assert_close(f'{owner} Principled {name}',
                         pixel(passes, name, 'RGB'), pixel(reference, name, 'RGB'))
        for name in ('Diffuse Direct', 'Glossy Direct'):
            assert_close(f'{owner} Principled {name}', pixel(passes, name, 'RGB'),
                         pixel(reference, name, 'RGB'), tolerance=0.03)

        if owner == 'world':
            output.surface_material = None
            unassigned = render(scene, directory, 'world-pbr-without-surface-material')
            assert_close('World PBR without Surface Material', pixel(unassigned), pixel(passes))
            output.surface_material = fallback

        output.surface_source = 'UNLIT'
        link_color(tree, color, PLATE_COLOR)
        final_color = render(scene, directory, f'{owner}-pbr-with-final-color')
        assert_close(f'{owner} Unlit replaces PBR', pixel(final_color), PLATE_COLOR)
        assert_close(f'{owner} Final Color keeps imported depth', pixel(final_color, 'Depth', 'Z'), (4.0,))
        assert_close(f'{owner} Final Color keeps imported normal',
                     pixel(final_color, 'Normal', 'XYZ'), PLATE_NORMAL)
        for name in ('Diffuse Direct', 'Glossy Direct'):
            assert_close(f'{owner} Final Color bypasses {name}', pixel(final_color, name, 'RGB'), (0.0,) * 3)

        color.links[0].is_muted = True
        tree.interface_update(bpy.context)
        tree.update_tag()
        muted_color = render(scene, directory, f'{owner}-pbr-muted-final-color')
        assert_close(f'{owner} muted external input stays Unlit', pixel(muted_color), (0.0, 0.0, 0.0, 1.0))
        color.links[0].is_muted = False
        output.surface_source = 'PBR'
        restored = render(scene, directory, f'{owner}-pbr-restored')
        assert_close(f'{owner} PBR links survive switching', pixel(restored), pixel(passes))
        assert color.is_linked and output.inputs['Base Color'].is_linked


def test_pbr_standalone_mesh(directory):
    scene = setup_scene()
    scene.eevee.use_raytracing = False
    material, tree, surface = material_tree('Standalone PBR')
    tree.nodes.remove(surface)
    output = tree.nodes.new('ShaderNodeOutputGBuffer')
    output.surface_source = 'PBR'
    output.inputs['Base Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    output.inputs['Emission Color'].default_value = PLATE_COLOR
    strength = output.inputs['Emission Strength']
    strengths = ((1, 0.2), (2, strength.default_value), (3, 1.2))
    for frame, value in strengths:
        strength.default_value = value
        strength.keyframe_insert(data_path='default_value', frame=frame)
    make_plane('Standalone PBR', material, 1.0)

    for frame, expected_strength in strengths:
        scene.frame_set(frame)
        passes = render(scene, directory, f'object-pbr-standalone-{frame}')
        expected = tuple(component * expected_strength for component in PLATE_COLOR[:3]) + (1.0,)
        assert_close('Standalone PBR uses animated emission', pixel(passes), expected)
        assert_close('Standalone PBR keeps mesh depth', pixel(passes, 'Depth', 'Z'), (5.0,))
        assert_close('Standalone PBR keeps mesh normal', pixel(passes, 'Normal', 'XYZ'), (0.0, 0.0, 1.0))


def test_mixed_lighting(directory, world):
    scene = setup_scene()
    material, tree, surface = material_tree('Diffuse plus custom shading')
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (0.0, 0.65, 0.0, 1.0)
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (0.2, 0.0, 0.0, 1.0)
    add = tree.nodes.new('ShaderNodeAddShader')
    tree.links.new(diffuse.outputs[0], add.inputs[0])
    tree.links.new(emission.outputs[0], add.inputs[1])
    tree.links.new(add.outputs[0], surface.inputs['Surface'])
    make_light(scene, (0.0, 0.0, 5.0), 140.0)
    if world:
        data_tree = make_world(scene, (0.0, 0.0, 0.0, 1.0))
        output = data_tree.nodes.new('ShaderNodeOutputGBuffer')
        output.surface_material = material
    else:
        make_plane('Mesh carrier', material, 0.0)
        data_tree = tree
        output = data_tree.nodes.new('ShaderNodeOutputGBuffer')
    output.surface_source = 'MATERIAL'
    depth = link_value(data_tree, output.inputs['Depth'], 4.0)
    normal = link_vector(data_tree, output.inputs['Normal'], (0.0, 0.0, 1.0))

    name = 'world' if world else 'object'
    near = pixel(render(scene, directory, f'{name}-mixed-near'))
    depth.default_value = 6.0
    far = pixel(render(scene, directory, f'{name}-mixed-far'))
    normal.inputs['X'].default_value = 1.0
    normal.inputs['Z'].default_value = 0.0
    side = pixel(render(scene, directory, f'{name}-mixed-side'))
    assert near[1] > far[1] * 1.8 and far[1] > 0.02, (name, 'light falloff', near, far)
    assert side[1] < far[1] * 0.15, (name, 'normal changes lighting', side, far)
    assert_close(f'{name} preserved emission', [sample[0] for sample in (near, far, side)], [0.2] * 3)

    link_vector(tree, diffuse.inputs['Normal'], (0.0, 0.0, 1.0))
    explicit_passes = render(scene, directory, f'{name}-mixed-explicit-normal')
    assert_close(f'{name} explicit BSDF normal restores lighting', pixel(explicit_passes), far, tolerance=0.025)
    assert_close(f'{name} explicit BSDF normal in Normal pass', pixel(explicit_passes, 'Normal', 'XYZ'), (0.0, 0.0, 1.0))

    tree.links.remove(diffuse.inputs['Normal'].links[0])
    depth.default_value = 4.25
    for socket, component in zip(normal.inputs, PLATE_NORMAL):
        socket.default_value = component
    npr = bpy.data.node_groups.new('NPR surface probe', 'ShaderNodeTree')
    npr_input = npr.nodes.new('ShaderNodeNPR_Input')
    npr_output = npr.nodes.new('ShaderNodeNPR_Output')
    destination = npr_output.inputs['Color']
    surface.nprtree = npr

    npr.links.new(npr_input.outputs['Normal'], destination)
    npr_normal = render(scene, directory, f'{name}-npr-imported-normal')
    assert_close(f'{name} attached NPR reads the default shading normal', pixel(npr_normal)[:3], PLATE_NORMAL)
    assert_close(f'{name} attached NPR retains visible depth', pixel(npr_normal, 'Depth', 'Z'), (4.25,))

    npr.links.new(npr_input.outputs['Position'], destination)
    npr_position = render(scene, directory, f'{name}-npr-imported-position')
    assert_close(f'{name} attached NPR reads the reconstructed position', pixel(npr_position)[2], 1.75)


def test_custom_shadow(directory, world):
    scene = setup_scene()
    receiver, tree, surface = material_tree('Toon shadow receiver')
    info = tree.nodes.new('ShaderNodeShaderInfo')
    if world:
        data_tree = make_world(scene, (0.0, 0.0, 0.0, 1.0))
        output = data_tree.nodes.new('ShaderNodeOutputGBuffer')
        output.surface_source = 'MATERIAL'
        output.surface_material = receiver
        emission = tree.nodes.new('ShaderNodeEmission')
        tree.links.new(info.outputs['Cast Shadow'], emission.inputs['Color'])
        tree.links.new(emission.outputs[0], surface.inputs['Surface'])
    else:
        data_tree = tree
        output = tree.nodes.new('ShaderNodeOutputGBuffer')
        tree.links.new(info.outputs['Cast Shadow'], gbuffer_final_color(output))
        make_plane('Physical carrier behind receiver', receiver, -2.0)
    link_value(data_tree, output.inputs['Depth'], 6.0)
    link_vector(data_tree, output.inputs['Normal'], (0.0, 0.0, 1.0))
    make_light(scene, (-4.0, 0.0, 4.0), 1600.0)
    bpy.ops.mesh.primitive_cube_add(size=0.5, location=(0.0, 0.0, 1.0))
    blocker = bpy.context.object
    blocker.hide_render = True
    name = 'world' if world else 'object'
    no_shadow = render(scene, directory, f'{name}-custom-no-shadow')
    blocker.hide_render = False
    shadow = render(scene, directory, f'{name}-custom-shadow')

    unshadowed = pixel(no_shadow, u=0.83)[0]
    shadowed = pixel(shadow, u=0.83)[0]
    assert unshadowed > 0.9 and shadowed < unshadowed - 0.35, (name, unshadowed, shadowed)
    assert_close(f'{name} pixels away from shadow', pixel(shadow, u=0.25), pixel(no_shadow, u=0.25))


def test_roundtrip(directory):
    scene = setup_scene()
    material, material_nodes, surface = material_tree('World surface material')
    world_nodes = make_world(scene, SKY_COLOR)
    world_output = world_nodes.nodes.get('World Output')
    primary = world_nodes.nodes.new('ShaderNodeOutputGBuffer')
    primary.name = 'Finite Surface'
    primary.surface_material = material
    link_value(world_nodes, primary.inputs['Depth'], 3.0)
    link_color(world_nodes, gbuffer_final_color(primary), SKY_COLOR)
    primary.inputs['Coverage'].default_value = 0.7
    alternative = world_nodes.nodes.new('ShaderNodeOutputGBuffer')
    alternative.name = 'Alternative G-buffer'
    link_color(world_nodes, gbuffer_final_color(alternative), PLATE_COLOR)
    alternative.panel_states[1].is_collapsed = False
    primary.surface_source = 'PBR'
    primary.inputs['Roughness'].default_value = 0.31
    link_color(world_nodes, primary.inputs['Base Color'], MESH_COLOR)
    mesh_output = material_nodes.nodes.new('ShaderNodeOutputGBuffer')
    mesh_output.is_active_output = True
    alternative.is_active_output = True
    assert not primary.is_active_output
    primary.is_active_output = True
    assert not alternative.is_active_output
    assert primary.is_active_output and world_output.is_active_output
    assert mesh_output.is_active_output and surface.is_active_output

    path = directory / 'gbuffer-output-roundtrip.blend'
    bpy.ops.wm.save_as_mainfile(filepath=str(path))
    bpy.ops.wm.open_mainfile(filepath=str(path))
    world_nodes = bpy.context.scene.world.node_tree.nodes
    active = world_nodes['Finite Surface']
    assert active.is_active_output and not world_nodes['Alternative G-buffer'].is_active_output
    assert world_nodes['World Output'].is_active_output
    assert active.surface_material == bpy.data.materials['World surface material']
    assert active.inputs['Depth'].links[0].from_socket.default_value == 3.0
    assert_close('Saved Coverage', active.inputs['Coverage'].default_value, 0.7)
    assert active.surface_source == 'PBR'
    assert_close('Saved PBR roughness', active.inputs['Roughness'].default_value, 0.31)
    assert_close('Saved PBR Base Color link', active.inputs['Base Color'].links[0].from_socket.default_value,
                 MESH_COLOR)
    assert_close('Saved Final Color link', gbuffer_final_color(active).links[0].from_socket.default_value,
                 SKY_COLOR)
    alternative = world_nodes['Alternative G-buffer']
    assert alternative.surface_source == 'UNLIT'
    assert_close('Saved Final Color link',
                 gbuffer_final_color(alternative).links[0].from_socket.default_value,
                 PLATE_COLOR)


def test_constant_pbr(directory):
    scene = setup_scene()
    scene.eevee.use_raytracing = False
    material = emission_material('Constant PBR', SKY_COLOR)
    output = material.node_tree.nodes.new('ShaderNodeOutputGBuffer')
    output.surface_source = 'PBR'
    make_plane('Carrier', material, 0.0)
    make_light(scene, (0, 0, 3), 100)
    assert not any(socket.is_linked for socket in output.inputs)
    output.inputs['Base Color'].default_value = (1, 0, 0, 1)
    red = pixel(render(scene, directory, 'red'))
    output.inputs['Base Color'].default_value = (0, 1, 0, 1)
    green = pixel(render(scene, directory, 'green'))
    assert red[0] > green[0] + 0.05 and green[1] > red[1] + 0.05, (red, green)
    output.inputs['Metallic'].default_value = 1.0
    metal = pixel(render(scene, directory, 'metal'))
    output.inputs['Roughness'].default_value = 0.85
    rough = pixel(render(scene, directory, 'rough'))
    assert abs(metal[1] - green[1]) > 0.01 and abs(rough[1] - metal[1]) > 0.01, (green, metal, rough)


def test_external_radiance(directory):
    scene = setup_scene()
    scene.eevee.use_raytracing = False
    bpy.context.view_layer.use_pass_emit = True
    bpy.context.view_layer.use_pass_diffuse_direct = True
    bpy.context.view_layer.use_pass_glossy_direct = True
    material = emission_material('Surface', MESH_COLOR)
    tree = material.node_tree
    output = tree.nodes.new('ShaderNodeOutputGBuffer')
    assert output.external_mode == 'DISABLED'
    output.surface_source = 'PBR'
    output.inputs['Emission Color'].default_value = MESH_COLOR
    carrier = make_plane('Surface', material, 0.0)
    light = make_light(scene, (0, 0, 3), 100)
    reference = render(scene, directory, 'external-disabled')
    base = np.array(pixel(reference)[:3])
    output.external_mode = 'ADD'
    output.inputs['External Color'].default_value = (*PLATE_COLOR[:3], 0.0)
    output.inputs['External Strength'].default_value = 2.0
    external = np.array(PLATE_COLOR[:3]) * 2
    added = render(scene, directory, 'external-add')
    np.testing.assert_allclose(pixel(added), (*np.add(base, external), 1.0), atol=0.005, rtol=0.002)
    for name, channels in [('Emission', 'RGB'), ('Diffuse Direct', 'RGB'), ('Glossy Direct', 'RGB'),
                           ('Depth', 'Z'), ('Normal', 'XYZ'), ('Position', 'XYZ')]:
        assert_close(name, pixel(added, name, channels), pixel(reference, name, channels))
    output.external_mode = 'MIX'
    factor = output.inputs['External Factor']
    for frame, weight in enumerate((0.0, 0.5, 1.0), 1):
        factor.default_value = weight
        factor.keyframe_insert(data_path='default_value', frame=frame)
    for frame in (1, 2, 3, 1):
        scene.frame_set(frame)
        weight = (frame - 1) * 0.5
        mixed = render(scene, directory, f'external-mix-{frame}')
        assert_close('Mix', pixel(mixed)[:3], base * (1 - weight) + external * weight)
    mask = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(tree.nodes.new('ShaderNodeTexCoord').outputs['Window'], mask.inputs[0])
    tree.links.new(mask.outputs['X'], factor)
    masked = render(scene, directory, 'external-mask')
    for horizontal in (0.25, 0.75):
        weight = horizontal + 0.5 / 64
        original = np.array(pixel(reference, u=horizontal)[:3])
        assert_close('Mask', pixel(masked, u=horizontal)[:3], original * (1 - weight) + external * weight)
    tree.links.remove(factor.links[0])
    scene.frame_set(3)
    output.surface_source = 'MATERIAL'
    output.external_mode = 'ADD'
    npr = bpy.data.node_groups.new('Square', 'ShaderNodeTree')
    npr_input = npr.nodes.new('ShaderNodeNPR_Input')
    square = npr.nodes.new('ShaderNodeVectorMath')
    square.operation = 'MULTIPLY'
    for socket in square.inputs[:2]:
        npr.links.new(npr_input.outputs['Combined Color'], socket)
    npr.links.new(square.outputs[0], npr.nodes.new('ShaderNodeNPR_Output').inputs['Color'])
    tree.nodes['Material Output'].nprtree = npr
    stylized = render(scene, directory, 'external-after-npr')
    assert_close('After NPR', pixel(stylized)[:3], np.square(MESH_COLOR[:3]) + external)
    blocker = make_plane('Blocker', emission_material('Blocker', SKY_COLOR), 1.0)
    assert_close('Occlusion', pixel(render(scene, directory, 'external-blocker')), SKY_COLOR)
    blocker.hide_render = carrier.hide_render = True
    light.energy = 0
    world = make_world(scene, SKY_COLOR)
    output = world.nodes.new('ShaderNodeOutputGBuffer')
    output.surface_source = 'PBR'
    output.external_mode = 'MIX'
    output.inputs['External Strength'].default_value = 2.0
    output.inputs['External Color'].default_value = PLATE_COLOR
    output.inputs['External Factor'].default_value = 0.25
    output.inputs['Emission Color'].default_value = MESH_COLOR
    output.inputs['Base Color'].default_value = (0, 0, 0, 1)
    output.inputs['Specular IOR Level'].default_value = 0.0
    assert_close('No depth', pixel(render(scene, directory, 'external-sky'))[:3], external)
    split_world_depth(world, output)
    finite = render(scene, directory, 'external-world')
    assert_close('Finite World', pixel(finite, u=0.25)[:3], np.array(MESH_COLOR[:3]) * 0.75 + external * 0.25)
    assert_close('Sky ignores factor', pixel(finite, u=0.75)[:3], external)
    scene.render.film_transparent = True
    transparent = render(scene, directory, 'external-transparent')
    assert_close('Transparent sky', pixel(transparent, u=0.75), (0.0,) * 4)
    assert_close('Finite remains visible', pixel(transparent, u=0.25), pixel(finite, u=0.25))


def main():
    with tempfile.TemporaryDirectory(dir=os.environ.get('BLENDER_TEST_OUTPUT_DIR')) as directory:
        path = Path(directory)
        test_mute_updates_material()
        test_object(path)
        test_animated_unlinked_coverage(path)
        test_float_socket_pass_isolation(path)
        test_world(path)
        test_world_visibility_coordinates(path)
        test_world_perspective_depth(path)
        test_world_preserves_screen_raycast(path)
        test_world_raycast_hardware_shadows(path)
        test_world_hardware_raycast(path)
        test_world_hardware_shadows(path)
        test_world_stencil_feedback(path)
        test_pbr(path)
        test_pbr_standalone_mesh(path)
        test_mixed_lighting(path, world=False)
        test_mixed_lighting(path, world=True)
        test_custom_shadow(path, world=False)
        test_custom_shadow(path, world=True)
        test_roundtrip(path)
        test_constant_pbr(path)
        test_external_radiance(path)
    print('GBUFFER_OUTPUT_PASS', flush=True)


if __name__ == '__main__':
    main()
