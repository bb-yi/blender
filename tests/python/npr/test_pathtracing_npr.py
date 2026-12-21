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


def render(scene, path, *, full_frame=False):
    assert bpy.ops.render.render() == {'FINISHED'}
    bpy.data.images['Render Result'].save_render(str(path), scene=scene)
    image = bpy.data.images.load(str(path), check_existing=False)
    try:
        pixels = np.array(image.pixels[:]).reshape(64, 64, 4)
        assert np.all(np.isfinite(pixels))
        return pixels[:, :, :3] if full_frame else pixels[24:40, 24:40, :3].mean(axis=(0, 1))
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
    receiver = bpy.context.object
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
    # Keep a lighting pass active even when reading Combined so the graph and the
    # unmodified plate have the same reconstruction contract. A local light on an
    # isolated plane in a black world must never appear in either indirect socket.
    scene.view_layers[0].use_pass_diffuse_direct = True
    world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    lamp = next(obj for obj in scene.objects if obj.type == 'LIGHT')
    lamp.data.type = 'POINT'
    lamp.location = (0, 0, 2)
    lamp.data.energy = 80
    lamp.data.shadow_soft_size = 0
    eevee.pathtracing_use_denoise = True
    eevee.taa_render_samples = 4
    for backend, scale in (('AUTO', '50'), ('NRD_SH', '100')):
        eevee.pathtracing_denoiser_backend = backend
        eevee.pathtracing_res_scale_mode = scale
        values = {name: read(name) for name in ['Combined Color', *channels]}
        total = np.zeros(3)
        for lobe in ('Diffuse', 'Specular'):
            np.testing.assert_allclose(values[lobe + ' Indirect'], 0, atol=0.001)
            assert values[lobe + ' Direct'].min() > 0.01
            total += values[lobe + ' Color'] * values[lobe + ' Direct']
        np.testing.assert_allclose(values['Combined Color'], total, atol=0.004, rtol=0.02)
        print('PT_SHARED_LOCAL_LIGHT', backend, scale, total, flush=True)

    # Exercise REBLUR with a known nonzero, spatially constant diffuse bounce.
    world.node_tree.nodes['Background'].inputs['Strength'].default_value = 1
    lamp.data.energy = 0
    for weight in (0.001, 1.0):
        mix.inputs[0].default_value = weight
        np.testing.assert_allclose(read('Diffuse Indirect'), 0.5, atol=0.018)
        np.testing.assert_allclose(read('Diffuse Direct'), 0, atol=0.001)

    # Measure the absolute per-pixel difference inside one graph, before Film can
    # average away an error. A stochastic area light exercises both reconstructions.
    scene.view_layers[0].use_pass_diffuse_direct = False
    eevee.pathtracing_denoiser_backend = 'AUTO'
    eevee.pathtracing_res_scale_mode = '67'
    lamp.data.type = 'AREA'
    lamp.data.size = 3
    lamp.data.energy = 60

    def vector_math(operation, *inputs):
        node = npr.nodes.new('ShaderNodeVectorMath')
        node.operation = operation
        for socket, source in zip(node.inputs, inputs):
            npr.links.new(source, socket)
        return node.outputs[0]

    lobes = []
    for lobe in ('Diffuse', 'Specular'):
        light = vector_math('ADD', sockets[lobe + ' Direct'], sockets[lobe + ' Indirect'])
        lobes.append(vector_math('MULTIPLY', sockets[lobe + ' Color'], light))
    combined = vector_math('ADD', *lobes)
    difference = vector_math('SUBTRACT', sockets['Combined Color'], combined)
    npr.links.new(vector_math('ABSOLUTE', difference), destination)
    for restir in (False, True):
        eevee.pathtracing_use_restir_gi = restir
        error = render(scene, path)
        print('PT_SHARED_RECOMBINATION', restir, error, flush=True)
        assert error.max() < 0.002, error

    # A single soft sun uses scalar visibility. The unoccluded lobe retains its energy.
    eevee.pathtracing_use_restir_gi = False
    eevee.pathtracing_res_scale_mode = '50'
    lamp.data.type = 'SUN'
    lamp.data.angle = 0.08
    lamp.data.energy = 2
    np.testing.assert_allclose(read('Diffuse Direct'), 2.0 / np.pi, atol=0.01)

    # Project a hard shadow exactly onto the right half of two coplanar receivers.
    # Only the object ID distinguishes them. Bilinear upsampling across the seam
    # would mix 25% of the wrong sample into the adjacent full-resolution pixels.
    lamp.data.angle = 0
    lamp.rotation_euler.y = np.arctan(2.0)
    receiver.location.x = -3
    bpy.ops.mesh.primitive_plane_add(size=6, location=(3, 0, 0))
    bpy.context.object.data.materials.append(mat)
    bpy.ops.mesh.primitive_plane_add(size=6, location=(7, 0, 2))
    eevee.taa_render_samples = 1
    edge = render(scene, path, full_frame=True)[24:40, 30:34, 0]
    print('PT_SHARED_SHADOW_EDGE', edge.mean(axis=0), flush=True)
    np.testing.assert_allclose(edge[:, :2], 2.0 / (np.pi * np.sqrt(5.0)), atol=0.01)
    np.testing.assert_allclose(edge[:, 2:], 0, atol=0.001)
    print('PT_NPR_CHANNELS_OK', flush=True)


with tempfile.TemporaryDirectory() as temp:
    run(Path(temp))
