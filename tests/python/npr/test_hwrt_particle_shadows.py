# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Legacy PATH hairs cast shadows away from their emitter in SCREEN and PT."""

import math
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
    # Sun and camera face down. The emitter is edge-on, its strands point along X.
    bpy.ops.mesh.primitive_plane_add(size=.8, location=(-.8, 0, 1.2), rotation=(0, math.pi / 2, 0))
    emitter = bpy.context.object
    emitter.visible_camera = False
    emitter.data.materials.append(bpy.data.materials.new("Emitter"))
    emitter.data.materials.append(bpy.data.materials.new("Hair"))
    bpy.ops.object.particle_system_add()
    settings = emitter.particle_systems[0].settings
    settings.type = 'HAIR'
    settings.render_type = 'PATH'
    settings.count = 80
    settings.hair_length = 1.6
    settings.material = 2
    settings.root_radius = settings.tip_radius = .16
    settings.radius_scale = 1
    settings.use_close_tip = False
    settings.rendered_child_count = 3
    eevee = scene.eevee
    eevee.use_shadows = True
    eevee.use_raytracing = True
    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    for method in ('SCREEN', 'PATH_TRACING'):
        eevee.ray_tracing_method = method
        for child_type, visible in (('NONE', True), ('INTERPOLATED', True), ('INTERPOLATED', False)):
            settings.child_type = child_type
            emitter.visible_shadow = visible
            pixels, _ = render_mask(scene, directory / f"{method}-{child_type}-{visible}.exr")
            assert gpu.platform.backend_type_get() == 'VULKAN'
            mask = pixels[44:52, [21, 48, 75], 0].mean(axis=0)
            print("PARTICLE_MASK", method, child_type, visible, mask.tolist(), flush=True)
            np.testing.assert_allclose(mask, [1, 0 if visible else 1, 1], atol=.05)
    print("HWRT_PARTICLE_SHADOWS_OK", flush=True)


if __name__ == "__main__":
    main()
