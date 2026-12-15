# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check local filter shading, source UV remapping and a chain of editable passes."""

import os
import sys
import tempfile

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_group_render import configure_scene, make_camera, render_image
from test_npr_local_graph import check


def test_image_pass():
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
    mat = bpy.data.materials.new('Surface')
    plane.data.materials.append(mat)
    tree = bpy.data.node_groups.new('Local NPR', 'ShaderNodeTree')
    output = tree.nodes.new('ShaderNodeNPR_Output')
    rgb = tree.nodes.new('ShaderNodeRGB')
    rgb.outputs[0].default_value = (0.8, 0.2, 0.4, 1)
    tree.links.new(rgb.outputs[0], output.inputs['Color'])
    mat.node_tree.nodes['Material Output'].nprtree = tree
    extend = tree.nodes.new('ShaderNodeNPR_ImageExtend')
    extend.radius = 6
    shader = tree.nodes.new('ShaderNodeNPR_ImagePass')
    shader.domain = 'EXTENSION'
    fm = bpy.data.materials.new('Direction and falloff')
    fm.eevee_domain = 'FILTER'
    ft = fm.node_tree
    ft.nodes.clear()
    info = ft.nodes.new('ShaderNodeNPR_PassInfo')
    normal = ft.nodes.new('ShaderNodeSeparateXYZ')
    tangent = ft.nodes.new('ShaderNodeSeparateXYZ')
    combine = ft.nodes.new('ShaderNodeCombineXYZ')
    ft.links.new(info.outputs['Normal'], normal.inputs[0])
    ft.links.new(info.outputs['Tangent'], tangent.inputs[0])
    for target, source in enumerate([normal.outputs['X'], tangent.outputs['X']]):
        scale = ft.nodes.new('ShaderNodeMath')
        scale.operation = 'MULTIPLY_ADD'
        scale.inputs[1].default_value = 0.5
        scale.inputs[2].default_value = 0.5
        ft.links.new(source, scale.inputs[0])
        ft.links.new(scale.outputs[0], combine.inputs[target])
    falloff = ft.nodes.new('ShaderNodeMath')
    falloff.operation = 'MULTIPLY_ADD'
    falloff.inputs[1].default_value = -0.125
    falloff.inputs[2].default_value = 1
    ft.links.new(info.outputs['Distance'], falloff.inputs[0])
    fo = ft.nodes.new('ShaderNodeOutputFilter')
    ft.links.new(combine.outputs[0], fo.inputs['Color'])
    ft.links.new(falloff.outputs[0], fo.inputs['Alpha'])
    shader.material = fm
    tree.links.new(extend.outputs['Image'], shader.inputs['Image'])
    tree.links.new(shader.outputs['Image'], output.inputs['Passes'])
    image = render_image()
    check(image, 88, 40, (0.8, 0.2, 0.4, 1))
    check(image, 107, 40, (0.5, 0.25, 0, 0.5))
    check(image, 68, 40, (0, 0.25, 0, 0.5))
    check(image, 88, 59, (0.25, 0, 0, 0.5))
    check(image, 88, 20, (0.25, 0.5, 0, 0.5))
    check(image, 110, 40, (0, 0, 0, 0))
    print('NPR_LOCAL_FIELDS_OK', flush=True)

    sample = ft.nodes.new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'UV'
    ft.links.new(info.outputs['Image'], sample.inputs['Image'])
    ft.links.new(info.outputs['Source UV'], sample.inputs[1])
    ft.links.new(sample.outputs['Color'], fo.inputs['Color'])
    for x in (88, 42):
        plane.location.x = (x - 64) / 16
        image = render_image()
        check(image, x + 19, 40, (0.4, 0.1, 0.2, 0.5))
        check(image, x - 18, 40, (0.6, 0.15, 0.3, 0.75))
    print('NPR_LOCAL_SOURCE_UV_OK', flush=True)

    second = tree.nodes.new('ShaderNodeNPR_ImagePass')
    second.domain = 'EXTENSION'
    second.material = fm.copy()
    ft2 = second.material.node_tree
    fo2 = next(n for n in ft2.nodes if n.bl_idname == 'ShaderNodeOutputFilter')
    sample2 = next(n for n in ft2.nodes if n.bl_idname == 'ShaderNodeNPR_ImageSample')
    sample2.offset_type = 'PIXEL'
    ft2.links.remove(sample2.inputs[1].links[0])
    offset = ft2.nodes.new('ShaderNodeCombineXYZ')
    offset.inputs[0].default_value = 1
    ft2.links.new(offset.outputs[0], sample2.inputs[1])
    ft2.links.new(sample2.outputs['Alpha'], fo2.inputs['Alpha'])
    tree.links.new(shader.outputs['Image'], second.inputs['Image'])
    tree.links.new(second.outputs['Image'], output.inputs['Passes'])
    image = render_image()
    check(image, 61, 40, (0.3, 0.075, 0.15, 0.375))
    check(image, 63, 40, (0, 0, 0, 0))
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, 'editable.blend')
        bpy.ops.wm.save_as_mainfile(filepath=path)
        bpy.ops.wm.open_mainfile(filepath=path)
        check(render_image(), 61, 40, (0.3, 0.075, 0.15, 0.375))
    print('NPR_LOCAL_PASSES_OK', flush=True)


if __name__ == '__main__':
    test_image_pass()
