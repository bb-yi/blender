# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Render the actual PT camera hit and read NPR Input sockets in scene-linear space.

Run in a fresh Blender process with --gpu-backend vulkan --debug-gpu-backend-no-fallback.
"""

import os
from pathlib import Path
import tempfile

import bpy
import numpy as np


def render(scene, path):
    assert bpy.ops.render.render() == {'FINISHED'}
    bpy.data.images['Render Result'].save_render(str(path), scene=scene)
    image = bpy.data.images.load(str(path), check_existing=False)
    try:
        pixels = np.array(image.pixels[:]).reshape(64, 64, 4)
        assert np.all(np.isfinite(pixels))
        return pixels[24:40, 24:40, :3].mean(axis=(0, 1))
    finally:
        bpy.data.images.remove(image)


def run(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.taa_render_samples = 1
    materials = directory / 'materials.json'
    os.environ['EEVEE_PT_DUMP_MATERIALS'] = str(materials)
    world = bpy.data.worlds.new('Constant environment')
    world.color = (0.5, 0.5, 0.5)
    world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.5, 0.5, 0.5, 1)
    scene.world = world
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN')
    bpy.context.object.data.energy = 2.0
    bpy.context.object.data.angle = 0.0
    bpy.ops.mesh.primitive_plane_add(size=6.0)
    mat = bpy.data.materials.new('PT Mix')
    bpy.context.object.data.materials.append(mat)
    tree = mat.node_tree
    output = tree.nodes['Material Output']
    bsdf = tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (0.7, 0.4, 0.2, 1.0)
    bsdf.inputs['Roughness'].default_value = 0.4
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (0.25, 0.125, 0.5, 1.0)
    mix = tree.nodes.new('ShaderNodeMixShader')
    tree.links.new(emission.outputs[0], mix.inputs[1])
    tree.links.new(bsdf.outputs[0], mix.inputs[2])
    npr = bpy.data.node_groups.new('PT components', 'ShaderNodeTree')
    sockets = npr.nodes.new('ShaderNodeNPR_Input').outputs
    destination = npr.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    output.nprtree = npr
    path = directory / 'channel.exr'

    def read(name):
        npr.links.new(sockets[name], destination)
        result = render(scene, path)
        print('PT_CHANNEL', weight, name, result, flush=True)
        return result

    channels = ['Diffuse Color', 'Diffuse Direct', 'Diffuse Indirect',
                'Specular Color', 'Specular Direct', 'Specular Indirect']
    results = {}
    for weight in (0.0, 0.001, 0.01, 1.0):
        mix.inputs[0].default_value = weight
        tree.links.new(mix.outputs[0] if weight else emission.outputs[0], output.inputs['Surface'])
        results[weight] = {name: read(name) for name in ['Combined Color', 'Emission', *channels]}
    assert materials.exists(), 'The PT scene did not sync'
    for weight, values in results.items():
        expected = np.array([0.25, 0.125, 0.5]) * (1 - weight)
        np.testing.assert_allclose(values['Emission'], expected, atol=0.003)
        if weight == 0:
            np.testing.assert_allclose(values['Combined Color'], expected, atol=0.003)
            for name in channels:
                assert np.max(np.abs(values[name])) < 1e-6, name
        else:
            for name in channels:
                assert np.min(values[name]) > 0.0, (weight, name, values[name])
            for name in ('Diffuse Color', 'Specular Color'):
                np.testing.assert_allclose(values[name], results[1.0][name] * weight, rtol=0.08)
            np.testing.assert_allclose(values['Diffuse Direct'], 2.0 / np.pi, atol=0.01)
            np.testing.assert_allclose(values['Diffuse Indirect'], 0.5, atol=0.005)
            np.testing.assert_allclose(values['Specular Direct'], results[1.0]['Specular Direct'], rtol=0.05)
            recombined = values['Emission'].copy()
            for lobe in ('Diffuse', 'Specular'):
                recombined += values[lobe + ' Color'] * (values[lobe + ' Direct'] + values[lobe + ' Indirect'])
            np.testing.assert_allclose(recombined, values['Combined Color'], atol=0.005, rtol=0.012)
    print('PT_NPR_CHANNELS_OK', flush=True)


with tempfile.TemporaryDirectory() as temp:
    run(Path(temp))
