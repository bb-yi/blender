# SPDX-License-Identifier: GPL-2.0-or-later
"""Orthographic impulse scene and linear EXR readback for NPR capture tests."""
import os
import tempfile

import bpy

def scene_setup():
    bpy.ops.object.select_all(action='SELECT')
    bpy.ops.object.delete()
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.eevee.taa_render_samples = 1
    scene.world.use_nodes = False
    scene.world.color = (0, 0, 0)
    bpy.ops.object.camera_add(location=(0, 0, 5), rotation=(0, 0, 0))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 2
    bpy.ops.mesh.primitive_plane_add(size=2, location=(0, 0, 0), rotation=(0, 0, 0))
    material = bpy.data.materials.new('Impulse')
    bpy.context.object.data.materials.append(material)
    tree = material.node_tree
    image = bpy.data.images.new('Impulse', 64, 64, float_buffer=True)
    pixels = [0, 0, 0, 1] * 4096
    index = 4 * (64 * 32 + 32)
    pixels[index:index + 3] = [1, 1, 1]
    image.pixels[:] = pixels
    image.pack()
    tex = tree.nodes.new('ShaderNodeTexImage')
    tex.image = image
    tex.interpolation = 'Closest'
    emission = tree.nodes.new('ShaderNodeEmission')
    tree.links.new(tex.outputs[0], emission.inputs[0])
    tree.links.new(emission.outputs[0], tree.nodes['Material Output'].inputs[0])
    return material


def render():
    scene = bpy.context.scene
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    with tempfile.TemporaryDirectory() as directory:
        path = os.path.join(directory, 'response.exr')
        bpy.ops.render.render()
        bpy.data.images['Render Result'].save_render(path)
        image = bpy.data.images.load(path, check_existing=False)
        try:
            return list(image.pixels[:])[::4]
        finally:
            bpy.data.images.remove(image)


def capture_tree(mat, radius=None):
    tree = bpy.data.node_groups.new('Surface capture', 'ShaderNodeTree')
    output = tree.nodes.new('ShaderNodeNPR_Output')
    mat.node_tree.nodes['Material Output'].nprtree = tree
    assert mat.node_tree.nodes['Material Output'].nprtree == tree
    if radius is not None:
        source = tree.nodes.new('ShaderNodeNPR_Input')
        sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
        capture = tree.nodes.new('ShaderNodeNPR_CaptureImage')
        extend = tree.nodes.new('ShaderNodeNPR_ImageExtend')
        extend.radius = radius
        tree.links.new(source.outputs[0], sample.inputs[0])
        tree.links.new(sample.outputs[0], capture.inputs[0])
        tree.links.new(capture.outputs[0], extend.inputs[0])
    return tree


def use_region_as_alpha(tree):
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    tree.links.new(tree.nodes['Image Extend'].outputs[0], info.inputs['Image'])
    valid = tree.nodes.new('ShaderNodeMath')
    valid.operation = 'MAXIMUM'
    tree.links.new(info.outputs['Is Surface'], valid.inputs[0])
    tree.links.new(info.outputs['Is Extended'], valid.inputs[1])
    tree.links.new(valid.outputs[0], tree.nodes['NPR Output'].inputs['Alpha'])
