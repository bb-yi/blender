# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Generated checker edges reflected by a flat mirror must stay on the analytic grid."""

from pathlib import Path
import os
import sys

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pathtracing_surface as surface


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    size = surface.SIZE = 320
    scene.render.resolution_x = scene.render.resolution_y = size
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_max_bounces = 3
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4.8
    _, mirror = surface.plane('Mirror', 0, 20)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Roughness'].default_value = 0
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)
    plane, bsdf = surface.plane('Off-camera checker', 6, 2)
    plane.scale = (7.873, 7.873, 7.873)
    plane.rotation_euler.x = np.pi
    tree = plane.active_material.node_tree
    checker = tree.nodes.new('ShaderNodeTexChecker')
    checker.inputs[1].default_value = (1, 0.01, 0, 1)
    checker.inputs[2].default_value = (0.01, 1, 0, 1)
    tree.links.new(checker.outputs['Color'], bsdf.inputs['Base Color'])
    bpy.ops.object.light_add(type='AREA', location=(0, 0, 3), rotation=(np.pi, 0, 0))
    bpy.context.object.data.energy = 450
    bpy.context.object.data.size = 4
    errors = []
    for psr, scale in ((False, 43.5), (True, 43.5), (True, 29.25)):
        eevee.pathtracing_use_psr = psr
        checker.inputs['Scale'].default_value = scale
        rgb = surface.render(scene, directory / f'checker-{scale}-{psr}.exr', 12)
        # The checker has a constant Z slice. Measure phase independently of parity.
        axis = ((np.arange(size) + 0.5) / size - 0.5) * scene.camera.data.ortho_scale
        xy = (axis / (2.0 * plane.scale.x) + 0.5) * scale
        parity = np.floor(xy).astype(int) % 2
        ref = parity[None, :] != parity[::-1, None]
        color = rgb[:, :, 0] - rgb[:, :, 1]
        error = (color > 0) != ref
        if error.mean() > 0.5:
            error = ~error
        distance = abs(xy - np.round(xy)) * (size - 1) / np.ptp(xy)
        interior = np.minimum(distance[None, :], distance[::-1, None]) > 1.1
        errors.append((error.mean(), error[interior].mean()))
        print('PT_CHECKER', psr, scale, errors[-1], np.std(color), flush=True)
        assert np.std(color) > 0.08
    for total, interior in errors:
        assert total < 0.025 and interior < 0.003, errors


if __name__ == '__main__':
    gpu.init()
    if bpy.context.scene.eevee.is_hardware_raytracing_supported:
        check(Path(os.environ['BLENDER_TEST_OUTPUT_DIR']))
        print('PT_REFLECTED_CHECKER_OK')
    else:
        print('Skipping PT checker test without hardware ray tracing')
