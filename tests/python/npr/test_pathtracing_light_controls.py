# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check Eevee light outputs and surface intensity in PT Combined and light passes."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_eevee_deferred_refraction_light_passes import PASSES, render, setup_scene


def test_light_controls(directory):
    scene = setup_scene()
    eevee = scene.eevee
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_denoise = False
    eevee.taa_render_samples = 4
    scene.camera.data.type = 'PERSP'
    front = bpy.data.materials['Opaque blue toon surface']
    next(obj for obj in scene.objects if obj.active_material == front).hide_render = True
    sun = next(obj for obj in scene.objects if obj.type == 'LIGHT')
    sun.rotation_euler = (0, 0, 0)
    sun.data.angle = 0
    sun.data.energy = 2
    tree = sun.data.node_tree
    output = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeEeveeLightShaderOutput')
    info = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeEeveeLightShaderInfo')

    def sample(name, passes=True):
        images = render(scene, directory / name, tuple(PASSES) if passes else ())
        rgb = np.array([images[k][0][:3] for k in ('Image', 'Diffuse Direct') if k in images])
        print('PT_LIGHT', name, rgb.tolist(), flush=True)
        return rgb

    def set_input(name, value):
        socket = output.inputs[name]
        for link in list(socket.links):
            tree.links.remove(link)
        socket.default_value = value

    white = sample('default')
    np.testing.assert_allclose(white[1], 2 / np.pi, atol=0.003)
    set_input('Color', (1, 0, 0, 1))
    np.testing.assert_allclose(sample('red'), white * [1, 0, 0], atol=0.003)
    set_input('Color', (0, 1, 0, 1))
    set_input('Intensity', 0.5)
    set_input('Attenuation', 0.5)
    np.testing.assert_allclose(sample('green'), white * [0, 0.25, 0], atol=0.003)
    set_input('Intensity', 0)
    np.testing.assert_allclose(sample('off'), 0, atol=0.001)
    set_input('Color', (1, 0, 0, 1))
    set_input('Intensity', 2)
    bpy.ops.object.light_add(type='POINT', location=(0, 0, 2))
    point = bpy.context.object
    point.data.shadow_soft_size = 0
    point.data.energy = 8 * np.pi
    point.data.use_custom_distance = True
    point.data.cutoff_distance = 5
    local = point.data.node_tree
    target = next(n for n in local.nodes if n.bl_idname == 'ShaderNodeEeveeLightShaderOutput')
    color = target.inputs['Color']
    local.links.remove(color.links[0])
    color.default_value = (0, 1, 0, 1)
    for z in (2, 4):
        point.location.z = z
        direct = sample('distance_' + str(z))[1]
        cutoff = (1 - (z / point.data.cutoff_distance) ** 4) ** 2
        np.testing.assert_allclose(direct, (2 / np.pi, 2 * cutoff / (np.pi * z * z), 0), atol=0.003)
    attenuation = target.inputs['Attenuation']
    local.links.remove(attenuation.links[0])
    attenuation.default_value = 0.5
    np.testing.assert_allclose(sample('constant')[1], (2 / np.pi, 1 / np.pi, 0), atol=0.003)
    point.hide_render = True
    for key in ('Color', 'Intensity', 'Attenuation'):
        tree.links.new(info.outputs['Default ' + key], output.inputs[key])

    background = scene.world.node_tree.nodes['Background']
    background.inputs['Color'].default_value = (1, 1, 1, 1)
    for backend in ('NONE', 'NRD_SH'):
        eevee.pathtracing_denoiser_backend = backend
        eevee.pathtracing_use_denoise = backend != 'NONE'
        sun.hide_render = False
        background.inputs['Strength'].default_value = 0
        eevee.direct_light_intensity = eevee.indirect_light_intensity = 1
        direct = sample(backend + '_sun')
        np.testing.assert_allclose(direct, white, atol=0.004)
        eevee.direct_light_intensity = 0.25
        np.testing.assert_allclose(sample(backend + '_direct'), direct * 0.25, atol=0.004)
        sun.hide_render = True
        background.inputs['Strength'].default_value = 1
        indirect = sample(backend + '_world')
        assert indirect[0, 0] > 0.5
        eevee.indirect_light_intensity = 0.25
        np.testing.assert_allclose(sample(backend + '_indirect'), indirect * 0.25, atol=0.012)
        np.testing.assert_allclose(sample(backend + '_image', False)[0], indirect[0] * 0.25, atol=0.012)
    print('PT_LIGHT_CONTROLS_OK', flush=True)


with tempfile.TemporaryDirectory() as temp:
    test_light_controls(Path(temp))
