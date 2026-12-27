# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Identical evaluated meshes may share shutter snapshots until one deforms."""

import os
from pathlib import Path
import re
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_exr_layer_color_spaces import read_parts, values
from test_shadow_precision_penumbra import fixture


def main():
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    scene = fixture(96, mode='NATIVE_BSDF')
    scene.eevee.use_performance_profiler = True
    bpy.context.view_layer.use_pass_vector = True
    scene.render.image_settings.media_type = 'MULTI_LAYER_IMAGE'
    scene.render.image_settings.file_format = 'OPEN_EXR_MULTILAYER'
    scene.render.image_settings.use_exr_interleave = False
    receiver = bpy.data.objects["Receiver"]
    modifier = receiver.modifiers.new("Displacement", 'DISPLACE')
    modifier.direction = 'X'
    modifier.mid_level = 0.0
    # Different distances prevent reusing the previous snapshot for both vectors.
    travel = 0.09
    for frame, offset in enumerate((1, 2, 4), start=1):
        modifier.strength = offset * travel
        modifier.keyframe_insert("strength", frame=frame)
    scene.frame_set(2)
    camera = scene.camera
    pixels_per_unit = scene.render.resolution_x * camera.data.lens / (
        camera.data.sensor_width * camera.location.z)

    def snapshot(name):
        path = directory / (name + '.exr')
        scene.render.filepath = str(path)
        result = bpy.ops.render.render(write_still=True)
        assert result == {'FINISHED'}
        layers = read_parts(path)
        prefix = bpy.context.view_layer.name + '.'
        image = values(layers[prefix + 'Combined'], 'RGB')
        vector = values(layers[prefix + 'Vector'], 'XYZW')
        assert np.isfinite(image).all() and np.isfinite(vector).all()
        # The blocker covers the right half. On the left the plane moves in local +X,
        # so both previous - current and current - next point left in pixel space.
        motion = vector[16:-16, 8:40]
        np.testing.assert_allclose(motion[:, :, 0], -travel * pixels_per_unit, atol=0.01)
        np.testing.assert_allclose(motion[:, :, 2], -2 * travel * pixels_per_unit, atol=0.01)
        np.testing.assert_allclose(motion[:, :, (1, 3)], 0.0, atol=0.01)
        match = re.search(r"Velocity Buffers: snapshot_vertices=(\d+) copy_bytes=(\d+)",
                          scene.eevee.performance_profiler_render_report)
        assert match and image.max() > 0.01
        vertices, copied = map(int, match.groups())
        print("SHUTTER", name, vertices, copied, flush=True)
        assert copied == vertices * 16 and vertices > 0
        return vertices, image

    single, reference = snapshot('one')
    other = receiver.copy()
    other.data = receiver.data.copy()
    other.location.x += 20
    scene.collection.objects.link(other)
    duplicate, same = snapshot('two')
    other.data.vertices[0].co.x += 0.125
    other.data.update()
    changed, edited = snapshot('edited')
    np.testing.assert_allclose(reference, same, atol=1e-4)
    np.testing.assert_allclose(reference, edited, atol=1e-4)
    assert single == duplicate < changed, (single, duplicate, changed)
    print("VELOCITY_SHARED_MESH_OK", flush=True)


if __name__ == "__main__":
    main()
