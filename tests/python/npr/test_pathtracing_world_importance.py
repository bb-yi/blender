# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check that sub-texel HDR sources survive environment reduction and low-sample lighting."""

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
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    # EEVEE reconstructs environment lighting through the diffuse-indirect channel.
    eevee.pathtracing_use_diffuse = True
    eevee.pathtracing_use_specular = False
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 16
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    panel, _ = surface.plane('White Lambert', 0, 12)
    tree = panel.active_material.node_tree
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (1, 1, 1, 1)
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    scene.world = bpy.data.worlds.new('Sun')
    tree = scene.world.node_tree
    env = tree.nodes.new('ShaderNodeTexEnvironment')
    tree.links.new(env.outputs['Color'], tree.nodes['Background'].inputs['Color'])
    tree.nodes['Background'].inputs['Strength'].default_value = 1
    results = []
    for phase in (0, 1):
        # Move a sparse solar disc one texel within each 2x2 reduction block.
        # A point-sampled upload loses the entire emitter at odd offsets.
        width, height = 2048, 1024
        pixels = np.zeros((height, width, 4), dtype=np.float32)
        pixels[..., 3] = 1
        pixels[768 + phase:776:2, 1536 + phase:1544:2, :3] = 32768
        img = bpy.data.images.new(f'Sun {phase}', width, height, float_buffer=True)
        img.pixels.foreach_set(pixels.ravel())
        img.update()
        env.image = img
        rgb = surface.render(scene, directory / f'sun-{phase}.exr', 16)
        light = rgb[8:-8, 8:-8, 0]
        results.append((light.mean(), light.std(), (light < 0.05).mean()))
        print('PT_WORLD_IMPORTANCE', phase, results[-1], flush=True)
    # One bright texel at the U seam has a bilinear footprint on both sides.
    # An odd image size also exercises bins straddling fractional texels.
    seam_width, seam_height = 1023, 511
    pixels = np.zeros((seam_height, seam_width, 4), dtype=np.float32)
    pixels[..., 3] = 1
    pixels[383, 0, :3] = 32768
    img = bpy.data.images.new('Seam', seam_width, seam_height, float_buffer=True)
    img.pixels.foreach_set(pixels.ravel())
    img.update()
    env.image = img
    rgb = surface.render(scene, directory / 'seam.exr', 16)
    light = rgb[8:-8, 8:-8, 0]
    seam_expected = 32768 * np.pi / (seam_width * seam_height)
    seam = (light.mean(), light.std(), (light < seam_expected * 0.1).mean())
    print('PT_WORLD_SEAM', seam, flush=True)
    # Low-resolution hemispheres must remain separate even on a diffuse continuation.
    # A coarse cone mip would average the sky and ground into one row before MIS.
    pixels = np.ones((32, 64, 4), dtype=np.float32)
    pixels[16:, :, :3] = 0.01
    img = bpy.data.images.new('Dark sky', 64, 32, float_buffer=True)
    img.pixels.foreach_set(pixels.ravel())
    img.update()
    env.image = img
    rgb = surface.render(scene, directory / 'dark-sky.exr', 16)
    dark_sky = rgb[8:-8, 8:-8, 0].mean()
    print('PT_WORLD_HEMISPHERE', dark_sky, flush=True)
    # A quarter turn maps the receiver's +Z normal to +X for points, -X for textures.
    pixels = np.ones((256, 512, 4), dtype=np.float32)
    pixels[:, :128, :3] = pixels[:, 384:, :3] = 0.01
    img = bpy.data.images.new('Positive X', 512, 256, float_buffer=True)
    img.pixels.foreach_set(pixels.ravel())
    img.update()
    env.image = img
    mapping = tree.nodes.new('ShaderNodeMapping')
    tree.links.new(tree.nodes.new('ShaderNodeTexCoord').outputs['Generated'], mapping.inputs['Vector'])
    tree.links.new(mapping.outputs['Vector'], env.inputs['Vector'])
    mapping.inputs['Rotation'].default_value[1] = np.pi / 2
    oriented = []
    for mode in ('POINT', 'TEXTURE'):
        mapping.vector_type = mode
        rgb = surface.render(scene, directory / f'{mode}.exr', 16)
        oriented.append(rgb[8:-8, 8:-8, 0].mean())
    print('PT_WORLD_ORIENTATION', oriented, flush=True)
    # Near 45 degrees, Lambertian radiance = sum(L * cos(theta) * dOmega / pi).
    expected = 16 * 32768 * np.pi / (width * height)
    for mean, deviation, dark_fraction in results:
        np.testing.assert_allclose(mean, expected, rtol=0.12)
        assert deviation < mean * 0.3 and dark_fraction < 0.01, results
    np.testing.assert_allclose(results[0][0], results[1][0], rtol=0.03)
    np.testing.assert_allclose(seam[0], seam_expected, rtol=0.08)
    assert seam[1] < seam_expected * 0.38 and seam[2] < 0.02, seam
    # Allow the narrow bilinear transition at the horizon.
    np.testing.assert_allclose(dark_sky, 0.01, atol=0.003)
    np.testing.assert_allclose(oriented, [1, 0.01], atol=0.01)
    print('PT_WORLD_IMPORTANCE_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory))
