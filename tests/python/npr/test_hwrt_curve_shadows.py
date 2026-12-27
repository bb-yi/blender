# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify that a camera-invisible Curves object casts a switchable hardware shadow."""

import os
from pathlib import Path
import sys

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def main():
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    scene = fixture(96, mode='PCF', quality=8)
    bpy.data.objects['Blocker'].hide_render = True
    curves = bpy.data.hair_curves.new("Strand")
    curves.add_curves([4])
    strand = bpy.data.objects.new("Strand", curves)
    scene.collection.objects.link(strand)
    # A small local radius must remain small after a non-uniform scale.
    strand.scale.x = 2000
    for i, point in enumerate(curves.points):
        point.position = (0, i - 1.5, 1)
        point.radius = 0.000125
    strand.visible_camera = False
    eevee = scene.eevee
    eevee.use_shadows = True
    eevee.use_raytracing = True
    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    for method in ('SCREEN', 'PATH_TRACING'):
        eevee.ray_tracing_method = method
        for step, visible in enumerate((True, False, True)):
            strand.visible_shadow = visible
            pixels, _ = render_mask(scene, directory / f"{method}-{step}.exr")
            assert gpu.platform.backend_type_get() == 'VULKAN'
            mask = pixels[44:52, [24, 48, 72], 0]
            print("CURVE_MASK", method, visible, mask.mean(axis=0).tolist(), flush=True)
            expected = np.array([1, 0 if visible else 1, 1])
            np.testing.assert_allclose(mask, np.broadcast_to(expected, mask.shape), atol=0.02)
    # Geometry Nodes can return an empty Curves component for a particular frame.
    empty = bpy.data.objects.new("Empty trail", bpy.data.hair_curves.new("Empty trail"))
    scene.collection.objects.link(empty)
    eevee.ray_tracing_method = 'SCREEN'
    pixels, _ = render_mask(scene, directory / "empty.exr")
    np.testing.assert_allclose(pixels[48, [24, 48, 72], 0], [1, 0, 1], atol=0.02)
    # A straight centerline still needs geometry for its varying width.
    curves.set_types(type='POLY')
    for i, point in enumerate(curves.points):
        point.radius = 0.000125 if i in (1, 2) else 0.000001
    curves.update_tag()
    pixels, _ = render_mask(scene, directory / "profile.exr")
    np.testing.assert_allclose(pixels[48, [24, 48, 72], 0], [1, 0, 1], atol=0.02)
    print("HWRT_CURVE_SHADOWS_OK", flush=True)


if __name__ == "__main__":
    main()
