# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""A still frame without vector consumers should not snapshot deforming meshes."""

import os
from pathlib import Path
import re
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def main():
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    scene = fixture(96, mode='NATIVE_BSDF')
    scene.eevee.use_performance_profiler = True
    surface = bpy.data.objects["Receiver"]
    deform = surface.modifiers.new("Animated displacement", 'DISPLACE')
    for frame in (1, 3):
        deform.strength = frame * 0.02
        deform.keyframe_insert("strength", frame=frame)
    scene.frame_set(2)
    images = []
    for index, enabled in enumerate((False, True, False)):
        bpy.context.view_layer.use_pass_vector = enabled
        pixels, _ = render_mask(scene, directory / f"vector-{index}.exr")
        images.append(pixels)
        report = scene.eevee.performance_profiler_render_report
        match = re.search(r"Velocity Buffers: snapshot_vertices=(\d+) copy_bytes=(\d+)", report)
        assert match, "Velocity telemetry missing"
        vertices, copied = map(int, match.groups())
        print("VECTOR_SNAPSHOT", enabled, vertices, copied, flush=True)
        assert (vertices > 0) == enabled and (copied > 0) == enabled
    assert images[0].max() > 0.01
    for pixels in images[1:]:
        np.testing.assert_allclose(pixels, images[0], atol=1e-4)
    print("VELOCITY_RENDER_DEMAND_OK", flush=True)


if __name__ == "__main__":
    main()
