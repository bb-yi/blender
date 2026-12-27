# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check PT-only material output selection across camera hits, reflections and engine switches."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pathtracing_surface as surface


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = surface.SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.world = None
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_psr = False
    eevee.pathtracing_max_bounces = 2
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    _, mirror = surface.plane('Mirror', 0, 10)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Roughness'].default_value = 0
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)
    card, _ = surface.plane('Card', 1, 2)
    card.location.x = -1
    reflected, _ = surface.plane('Behind camera', 6, 2)
    reflected.location.x = 1
    reflected.rotation_euler.x = np.pi
    reflected.data.materials[0] = card.active_material
    tree = card.active_material.node_tree
    tree.nodes.clear()

    def output(target, rgb):
        if target == 'RAY':
            node = tree.nodes.new('ShaderNodeOutputRaySurface')
        else:
            node = tree.nodes.new('ShaderNodeOutputMaterial')
            node.target = target
        emission = tree.nodes.new('ShaderNodeEmission')
        emission.inputs['Color'].default_value = (*rgb, 1)
        tree.links.new(emission.outputs[0], node.inputs['Surface'])
        return node

    def sample(label, method='PATH_TRACING'):
        eevee.ray_tracing_method = method
        rgb = surface.render(scene, directory / f'{label}.exr', 4)
        pair = np.stack([rgb[40:56, x:x + 16].mean(axis=(0, 1)) for x in (16, 64)])
        print('PT_OUTPUT_TARGET', label, pair, flush=True)
        assert cycles.target == 'CYCLES'
        return pair

    red, green, blue = (1, 0, 0), (0, 1, 0), (0, 0, 1)
    cycles = output('CYCLES', red)
    screen = sample('screen', 'SCREEN')
    only = sample('only')
    restored = sample('restored', 'SCREEN')
    all_output = output('ALL', green)
    common = sample('all')
    all_output.target = 'EEVEE'
    explicit = sample('eevee')
    output('RAY', blue)
    ray = sample('ray')
    np.testing.assert_allclose(screen[0], 0, atol=0.01)
    np.testing.assert_allclose(restored, screen, atol=0.01)
    np.testing.assert_allclose(only, [red, red], atol=0.02)
    np.testing.assert_allclose(common, [green, green], atol=0.02)
    np.testing.assert_allclose(explicit, [green, green], atol=0.02)
    np.testing.assert_allclose(ray, [green, blue], atol=0.02)
    print('PT_OUTPUT_TARGET_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory))
