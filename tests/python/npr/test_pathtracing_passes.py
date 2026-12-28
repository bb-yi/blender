# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check Eevee PT render-layer passes via the compositor, without an NPR Tree."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_eevee_deferred_refraction_light_passes import PASSES, render, setup_scene


def test_ambient_occlusion(scene, directory):
    scene.camera.data.type = 'ORTHO'
    # The camera sees the floor close to a tall wall at the center, and open floor on the right.
    bpy.ops.mesh.primitive_cube_add(size=2, location=(-1.15, 0, 0.5))
    bpy.context.object.scale = (1, 2.5, 0.5)
    bpy.context.object.data.materials.append(bpy.data.materials['Red background'])
    layer = scene.view_layers[0]
    layer.use_pass_ambient_occlusion = True
    native = layer.native_postfx_outputs.add()
    native.name = 'Native AO'
    native.enabled = True
    native.source = 'AO'
    native.use_motion_blur = native.use_depth_of_field = False
    eevee = scene.eevee
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = eevee.taa_render_samples = 16
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = eevee.pathtracing_use_neeat = False
    eevee.pathtracing_max_bounces = 1
    passes = ('Ambient Occlusion', native.name)
    for method in ('SCREEN', 'PATH_TRACING'):
        eevee.ray_tracing_method = method
        result = render(scene, directory / method, passes)
        values = np.array([[pixel[0] for pixel in result[key]] for key in passes])
        print('PT_AO', method, values.tolist(), flush=True)
        assert np.all(values[:, 0] < values[:, 1] - .08), values
        np.testing.assert_allclose(values[0], values[1], atol=.02)
        if method == 'SCREEN':
            reference = values
        else:
            np.testing.assert_allclose(values, reference, atol=.04)
    print('PT_AO_OK', flush=True)


def test_passes(directory):
    scene = setup_scene()
    scene.eevee.ray_tracing_method = 'PATH_TRACING'
    scene.eevee.pathtracing_res_scale_mode = '100'
    scene.eevee.pathtracing_use_sharc = False
    scene.eevee.pathtracing_use_neeat = False
    scene.eevee.pathtracing_use_denoise = False
    scene.eevee.taa_render_samples = 4
    front = bpy.data.materials['Opaque blue toon surface']
    next(obj for obj in scene.objects if obj.active_material == front).hide_render = True
    material = bpy.data.materials['Red background']
    tree = material.node_tree
    bsdf = next(node for node in tree.nodes if node.type == 'BSDF_PRINCIPLED')
    bsdf.inputs['Base Color'].default_value = (0.8, 0.4, 0.2, 1)
    scene.camera.data.type = 'PERSP'
    light = next(obj for obj in scene.objects if obj.type == 'LIGHT')
    light.rotation_euler = (0, 0, 0)
    light.data.angle = 0
    light.data.energy = 2
    for mode in ('NONE', 'NRD_SH'):
        scene.eevee.pathtracing_denoiser_backend = mode
        scene.eevee.pathtracing_use_denoise = mode != 'NONE'
        result = render(scene, directory / mode, tuple(PASSES))
        center = {name: np.asarray(values[0][:3]) for name, values in result.items()}
        print('PT_RENDER_PASSES', mode, center, flush=True)
        assert center['Diffuse Color'][0] > 0.7
        assert center['Glossy Color'].min() > 0.02
        assert center['Glossy Direct'].min() > 0.001
        np.testing.assert_allclose(center['Diffuse Direct'], 2 / np.pi, atol=0.03)
        combined = sum(center[lobe + ' Direct'] * center[lobe + ' Color'] for lobe in ('Diffuse', 'Glossy'))
        np.testing.assert_allclose(combined, center['Image'], atol=0.018)
    test_ambient_occlusion(scene, directory)
    print('PT_RENDER_PASSES_OK', flush=True)


with tempfile.TemporaryDirectory() as temp:
    test_passes(Path(temp))
