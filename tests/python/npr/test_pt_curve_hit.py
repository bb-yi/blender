# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""An unrelated offscreen mesh must never affect the primary PT normal of a strand."""

import math
import os
import re
from pathlib import Path
import sys

import bpy
import gpu
from mathutils import Matrix
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def main():
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    scene = fixture(96, mode='NATIVE_BSDF')
    # The brightness floor must be met by the sun alone.
    scene.world = None
    scene.render.hair_type = 'STRIP'
    bpy.data.objects['Blocker'].hide_render = True
    mesh = bpy.data.objects['Receiver']
    mesh.location = (0.5, 0, -1)
    mesh.scale = (0.02, 0.02, 0.02)
    bpy.data.objects['TestLight0'].rotation_euler.y = math.radians(70)
    scene.camera.data.type = 'PERSP'
    # EEVEE rasterizes a half-cylinder, while PT intersects a ribbon at its
    # center. Keep the radius below the fallback snap tolerance.
    scene.camera.data.lens = 1200
    curves = bpy.data.hair_curves.new("Strand")
    curves.add_curves([2])
    curves.set_types(type='POLY')
    strand = bpy.data.objects.new("Strand", curves)
    scene.collection.objects.link(strand)
    for i, point in enumerate(curves.points):
        point.position = (0, 2 * i - 1, 1)
        point.radius = 0.012
    mat = bpy.data.materials.new("WhiteStrand")
    mat.use_nodes = True
    tree = mat.node_tree
    tree.nodes.clear()
    hair = tree.nodes.new("ShaderNodeBsdfHairPrincipled")
    hair.inputs["Color"].default_value = (0.7, 0.7, 0.7, 1)
    out = tree.nodes.new("ShaderNodeOutputMaterial")
    tree.links.new(hair.outputs[0], out.inputs["Surface"])
    strand.data.materials.append(mat)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.use_performance_profiler = True
    eevee.pathtracing_use_hair = True
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_max_bounces = 1
    eevee.taa_render_samples = 8
    images = []
    # The camera sees the XY ribbon. Its first two BLAS triangles have indices 0
    # and 1, which also identify the offscreen plane in the mesh-only buffer.
    # Rotate the *mesh data* so its packed local normals change. Rotating the
    # offscreen instance alone would leave those normals untouched.
    original = [v.co.copy() for v in mesh.data.vertices]
    for angle in (0, -89, 89):
        rotation = Matrix.Rotation(math.radians(angle), 3, 'Y')
        for v, co in zip(mesh.data.vertices, original):
            v.co = rotation @ co
        mesh.data.update()
        pixels, _ = render_mask(scene, directory / f"offscreen-{angle}.exr")
        assert gpu.platform.backend_type_get() == 'VULKAN'
        report = eevee.performance_profiler_render_report
        assert re.search(r'PT\.Trace\s+.*?\([1-9][0-9]* calls', report), report
        crop = pixels[24:72, 43:53, :]
        print("CURVE_PRIMARY_NORMAL", angle, float(crop.mean()), flush=True)
        assert crop.mean() > 0.005, "Strand should be lit"
        images.append(crop)
    diff = max(float(np.abs(images[0] - image).mean()) for image in images[1:])
    print("CURVE_PRIMARY_MAE", diff, flush=True)
    assert diff < 0.001, "Offscreen mesh changed the primary hair hit"
    print("PT_CURVE_HIT_OK", flush=True)


if __name__ == "__main__":
    main()
