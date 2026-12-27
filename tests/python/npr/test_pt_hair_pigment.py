# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify equivalent Chiang backlighting in PT and the diffuse preview in raster EEVEE."""

import math
from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import configure, render_mask


def main(directory):
    scene = configure(96)
    scene.render.hair_type = 'STRIP'
    scene.world = None
    ee = scene.eevee
    ee.use_raytracing = True
    ee.ray_tracing_method = 'PATH_TRACING'
    ee.pathtracing_res_scale_mode = '100'
    ee.pathtracing_use_denoise = False
    ee.pathtracing_use_sharc = False
    ee.pathtracing_max_bounces = 1
    ee.pathtracing_use_custom_samples = True
    ee.pathtracing_render_samples = 8
    bpy.ops.object.camera_add(location=(0, 0, 3))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 1
    bpy.ops.object.light_add(type='SUN', rotation=(0, math.pi, 0))
    sun = bpy.context.object
    sun.data.energy = math.pi
    sun.data.angle = 0

    curves = bpy.data.hair_curves.new('Strand')
    curves.add_curves([2])
    curves.set_types(type='POLY')
    strand = bpy.data.objects.new('Strand', curves)
    scene.collection.objects.link(strand)
    strand.visible_shadow = False
    for i, point in enumerate(curves.points):
        point.position = (0, 2 * i - 1, 0)
        point.radius = .08
    mat = bpy.data.materials.new('Pigment')
    tree = mat.node_tree
    tree.nodes.clear()
    hair = tree.nodes.new('ShaderNodeBsdfHairPrincipled')
    hair.model = 'CHIANG'
    out = tree.nodes.new('ShaderNodeOutputMaterial')
    tree.links.new(hair.outputs[0], out.inputs['Surface'])
    strand.data.materials.append(mat)

    # Neutral tint, melanin 0.358 and redness 0.391 converted with the Cycles
    # concentration mapping. Keep the inactive Color black to detect diffuse fallback.
    sigma = -math.log(1.0 - .358) * (.609 * np.array([.506, .841, 1.653]) +
                                      .391 * np.array([.343, .733, 1.924]))
    hair.inputs['Radial Roughness'].default_value = .3
    hair.inputs['Color'].default_value = (0, 0, 0, 1)
    samples = {}
    for mode in ('MELANIN', 'ABSORPTION', 'COLOR'):
        hair.parametrization = mode
        if mode == 'MELANIN':
            hair.inputs['Melanin'].default_value = .358
            hair.inputs['Melanin Redness'].default_value = .391
            hair.inputs['Tint'].default_value = (1, 1, 1, 1)
        elif mode == 'ABSORPTION':
            hair.inputs['Absorption Coefficient'].default_value = sigma
        else:
            # bsdf_principled_hair_albedo_roughness_scale(0.3)
            hair.inputs['Color'].default_value = (*np.exp(-5.88841475 * np.sqrt(sigma)), 1)
        pixels, _ = render_mask(scene, directory / f'{mode}.exr')
        assert gpu.platform.backend_type_get() == 'VULKAN'
        samples[mode] = pixels[24:72, 45:51].mean(axis=(0, 1))
        print('HAIR_BACKLIGHT', mode, samples[mode], flush=True)
    reference = samples['COLOR']
    assert reference[0] > .05 and reference[0] > 1.5 * reference[2], reference
    for mode in ('MELANIN', 'ABSORPTION'):
        assert np.allclose(samples[mode], reference, rtol=.06, atol=.01), samples

    # Raster EEVEE uses the diffuse Color preview even with a pigment option selected.
    ee.ray_tracing_method = 'SCREEN'
    ee.use_raytracing = False
    sun.rotation_euler = (0, 0, 0)
    hair.inputs['Color'].default_value = (.16, .72, .23, 1)
    for mode in ('COLOR', 'MELANIN', 'ABSORPTION'):
        hair.parametrization = mode
        pixels, _ = render_mask(scene, directory / f'preview-{mode}.exr')
        samples[mode] = pixels[24:72, 45:51].mean(axis=(0, 1))
        print('HAIR_PREVIEW', mode, samples[mode], flush=True)
    reference = samples['COLOR']
    assert reference[1] > .05 and reference[1] > 2 * reference[0], reference
    for mode in ('MELANIN', 'ABSORPTION'):
        np.testing.assert_allclose(samples[mode], reference, atol=.001)
    print('PT_HAIR_PIGMENT_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp))
