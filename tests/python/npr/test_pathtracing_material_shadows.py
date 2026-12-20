# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify PT visibility from a cold material compile and after changing caster visibility."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def run(directory):
    scene = fixture(96, mode='PCF', quality=8)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.ray_tracing_options.use_hardware_shadows = False
    blocker = bpy.data.objects['Blocker']
    receiver = bpy.data.objects['Receiver'].active_material
    for method in ('DITHERED', 'BLENDED'):
        receiver.surface_render_method = method
        for casts in (True, False, True):
            blocker.visible_shadow = casts
            pixels, _ = render_mask(scene, directory / 'shadow.exr')
            lit, occluded = pixels[48, 24, :3], pixels[48, 72, :3]
            print('PT_VISIBILITY', method, casts, lit, occluded, flush=True)
            np.testing.assert_allclose(lit, [1, 1, 1], atol=0.01)
            # Combined visibility, self visibility and cast visibility are separate sockets.
            np.testing.assert_allclose(occluded, [0, 1, 0] if casts else [1, 1, 1], atol=0.01)
    print('PT_MATERIAL_SHADOWS_OK', flush=True)


with tempfile.TemporaryDirectory() as temp:
    run(Path(temp))
