# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare current-pixel and absolute UV reads of an asymmetric NPR background."""

from pathlib import Path
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material
from material_compat_test_utils import OUT, glsl, near, render, scene


COLORS = ((.79, .045, .09), (.04, .68, .16), (.19, .10, .83), (.86, .41, .065))


def refraction_scene(*, reset=True):
    s, material, _emission = scene(reset=reset)
    s.render.resolution_x, s.render.resolution_y = 96, 64
    s.camera.rotation_euler = (0, 0, 0)
    s.camera.data.passepartout_alpha = 0
    s.camera.data.clip_end = 20
    s.eevee.taa_samples = 1
    s.eevee.use_taa_reprojection = False
    s.eevee.use_raytracing = True
    s.eevee.ray_tracing_method = 'SCREEN'
    s.eevee.use_outline = False
    material.use_raytrace_refraction = True
    refractor = bpy.context.object
    refractor.location.z = .5
    refractor.scale = (12, 12, 1)
    refractor.refraction_layer_index = 1

    # Four colors with boundaries away from the center of the camera frame.
    vertices = [(x, y, 0) for y in (-20, -.13, 20) for x in (-20, .07, 20)]
    faces = [(i, i + 1, i + 4, i + 3) for i in (0, 1, 3, 4)]
    mesh = bpy.data.meshes.new('Asymmetric color tiles')
    mesh.from_pydata(vertices, [], faces)
    s.collection.objects.link(bpy.data.objects.new(mesh.name, mesh))
    for polygon, rgb in zip(mesh.polygons, COLORS):
        tile = bpy.data.materials.new(f'Tile {polygon.index}')
        tile.use_nodes = True
        tree = tile.node_tree
        emission = tree.nodes.new('ShaderNodeEmission')
        emission.inputs['Color'].default_value = (*rgb, 1)
        tree.links.new(emission.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
        mesh.materials.append(tile)
        polygon.material_index = polygon.index

    tree = bpy.data.node_groups.new('Buffer UV refraction', 'ShaderNodeTree')
    source = tree.nodes.new('ShaderNodeNPR_Refraction').outputs['Combined Color']
    output = tree.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    info = tree.nodes.new('ShaderNodeRenderInfo')
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    tree.links.new(source, sample.inputs['Image'])
    tree.links.new(source, output)
    material.node_tree.nodes['Material Output'].nprtree = tree
    assert material.node_tree.nodes['Material Output'].nprtree == tree
    return s, tree, source, output, info, sample


def check_tiles(pixels):
    height, width = pixels.shape[:2]
    for rgb, (x, y) in zip(COLORS, [(1, 1), (3, 1), (1, 3), (3, 3)]):
        near(pixels[height * y // 4, width * x // 4], (*rgb, 1), .005)


def compare(label, actual, expected):
    error = float(np.abs(actual - expected).max())
    print('BUFFER_UV_PIXELS', label, actual.shape, error, flush=True)
    assert error < .005, (label, error)


def test_refraction():
    s, tree, source, output, info, sample = refraction_scene()
    buffer_uv = info.outputs['Buffer UV']
    assert buffer_uv.identifier == 'Buffer UV' and buffer_uv.type == 'VECTOR'

    for label in ('full', 'crop_overscan'):
        if label == 'crop_overscan':
            s.render.resolution_percentage = 83
            s.render.use_border = s.render.use_crop_to_border = True
            s.render.border_min_x, s.render.border_max_x = .12, .91
            s.render.border_min_y, s.render.border_max_y = .13, .9
            s.eevee.use_overscan = True
            s.eevee.overscan_size = 20

        tree.links.new(source, output)
        direct = render(label + '_direct')
        check_tiles(direct)
        assert direct.shape[:2] == ((64, 96) if label == 'full' else (41, 62)), direct.shape
        tree.links.new(sample.outputs['Color'], output)
        for mode in ('PIXEL', 'VIEW'):
            sample.offset_type = mode
            compare(label + '_' + mode, render(label + '_' + mode), direct)
        sample.offset_type = 'UV'
        tree.links.new(buffer_uv, sample.inputs['Offset'])
        compare(label + '_UV', render(label + '_UV'), direct)
        tree.links.remove(sample.inputs['Offset'].links[0])

    # Move a sample from the lower-left tile into the lower-right tile.
    s.render.resolution_percentage = 100
    s.render.use_border = s.eevee.use_overscan = False
    offset = (.32, 0, 0)
    vector_math = tree.nodes.new('ShaderNodeVectorMath')
    vector_math.operation = 'ADD'
    vector_math.inputs[1].default_value = offset
    mapping = tree.nodes.new('ShaderNodeMapping')
    mapping.vector_type = 'POINT'
    mapping.inputs['Location'].default_value = offset
    function = glsl(tree, 'vec3 shift_uv(vec3 uv, vec3 offset) { return uv + offset; }', 'shift_uv')
    function.inputs['offset'].default_value = offset

    for label, vector_input, vector_output in (
        ('vector_math', vector_math.inputs[0], vector_math.outputs[0]),
        ('mapping', mapping.inputs['Vector'], mapping.outputs['Vector']),
        ('glsl', function.inputs['uv'], function.outputs['Result']),
    ):
        tree.links.new(buffer_uv, vector_input)
        tree.links.new(vector_output, sample.inputs['Offset'])
        translated = render('translated_uv_' + label)[16, 32]
        near(translated, (*COLORS[1], 1), .005)
        print('BUFFER_UV_TRANSLATION', label, translated.tolist(), flush=True)

    material_tree = bpy.context.view_layer.objects.active.active_material.node_tree
    depth_offset = material_tree.nodes.new('ShaderNodeValue')
    depth_offset.outputs[0].default_value = .01
    material_tree.links.new(depth_offset.outputs[0], material_tree.nodes['Material Output'].inputs['Depth Offset'])
    tree.links.new(source, output)
    direct = render('depth_offset_direct')
    check_tiles(direct)
    tree.links.new(buffer_uv, sample.inputs['Offset'])
    tree.links.new(sample.outputs['Color'], output)
    compare('depth_offset_UV', render('depth_offset_UV'), direct)


def test_filter():
    s, _tree, _source, _output, _info, _sample = refraction_scene()
    material = bpy.data.materials.new('Buffer UV filter')
    material.eevee_domain = 'FILTER'
    tree = material.node_tree
    tree.nodes.clear()
    image = tree.nodes.new('ShaderNodeFilterGraphInput').outputs['Image']
    output = tree.nodes.new('ShaderNodeOutputFilter')
    info = tree.nodes.new('ShaderNodeRenderInfo')
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'PIXEL'
    tree.links.new(image, sample.inputs['Image'])
    tree.links.new(sample.outputs['Color'], output.inputs['Color'])
    tree.links.new(sample.outputs['Alpha'], output.inputs['Alpha'])
    _graph, filter_pass, _stage = attach_filter_material(material, scene_socket='Color Image')
    filter_pass.resolution_basis = 'FIXED'
    filter_pass.resolution_width, filter_pass.resolution_height = 19, 13
    current = render('filter_pixel')
    check_tiles(current)
    sample.offset_type = 'UV'
    tree.links.new(info.outputs['Buffer UV'], sample.inputs['Offset'])
    compare('filter_UV', render('filter_UV'), current)


def test_surface_and_world():
    s, material, emission = scene()
    tree = material.node_tree
    info = tree.nodes.new('ShaderNodeRenderInfo')
    tree.links.new(info.outputs['Buffer UV'], emission.inputs['Color'])
    surface = render('surface_buffer_uv')
    near(surface[12, 40], (40.5 / 64, 12.5 / 48, 0, 1), .005)

    world = bpy.data.worlds.new('Render Info World')
    s.world = world
    world.use_nodes = True
    tree = bpy.data.node_groups.new('World Buffer UV', 'ShaderNodeTree')
    info = tree.nodes.new('ShaderNodeRenderInfo')
    output = tree.nodes.new('ShaderNodeNPR_Output')
    tree.links.new(info.outputs['Buffer UV'], output.inputs['Color'])
    world.node_tree.nodes['World Output'].nprtree = tree
    assert world.node_tree.nodes['World Output'].nprtree == tree
    bpy.context.view_layer.objects.active.hide_render = True
    # World NPR's Color output has its own alpha convention. Compare coordinate channels.
    compare('world_UV', render('world_npr_buffer_uv')[..., :3], surface[..., :3])


def test_bake():
    s, material, emission = scene()
    image = bpy.data.images.new('Buffer UV bake', 22, 14, float_buffer=True)
    tree = material.node_tree
    target = tree.nodes.new('ShaderNodeTexImage')
    target.image = image
    tree.nodes.active = target
    info = tree.nodes.new('ShaderNodeRenderInfo')
    tree.links.new(info.outputs['Buffer UV'], emission.inputs['Color'])
    s.render.bake.target = 'IMAGE_TEXTURES'
    assert bpy.ops.object.bake(type='EMIT') == {'FINISHED'}
    pixels = np.array(image.pixels[:], dtype=np.float32).reshape(14, 22, 4)
    actual = pixels[4, 15, :3]
    near(actual, (15.5 / 22, 4.5 / 14, 0), .005)
    print('BUFFER_UV_BAKE_PIXEL', actual.tolist(), flush=True)


if __name__ == '__main__':
    test_refraction()
    test_filter()
    test_surface_and_world()
    test_bake()
    print('RENDER_INFO_BUFFER_UV_PASS', flush=True)
