# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Emitter sampling and ordered shadow classification across material routes."""

import math
import os
import sys
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_hwrt_small_area_shadow import plane
from test_shadow_precision_penumbra import configure, receiver_material, render_mask


def setup(size, samples):
    scene = configure(size)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "PROBE"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    scene.eevee.use_fast_gi = False
    scene.eevee.taa_render_samples = samples
    scene.render.use_compositing = False
    scene.world.use_nodes = True
    scene.world.node_tree.nodes["Background"].inputs["Strength"].default_value = 0
    data = bpy.data.cameras.new("Camera")
    data.type = "ORTHO"
    data.ortho_scale = 2.4
    camera = bpy.data.objects.new("Camera", data)
    camera.location.z = .35
    scene.collection.objects.link(camera)
    scene.camera = camera
    return scene


def add_light(scene, kind):
    data = bpy.data.lights.new(kind, kind)
    lamp = bpy.data.objects.new(kind, data)
    scene.collection.objects.link(lamp)
    lamp.location.z = 3
    data.use_shadow_jitter = False
    data.shadow_filter_radius = 0
    return lamp


def alpha_material():
    material = receiver_material("NATIVE_BSDF", 1)
    material.use_transparent_shadow = True
    tree = material.node_tree
    position = tree.nodes.new("ShaderNodeNewGeometry")
    split = tree.nodes.new("ShaderNodeSeparateXYZ")
    mask = tree.nodes.new("ShaderNodeMath")
    mask.operation = "GREATER_THAN"
    mask.inputs[1].default_value = 0
    surface = next(n for n in tree.nodes if n.type == "BSDF_PRINCIPLED")
    tree.links.new(position.outputs["Position"], split.inputs[0])
    tree.links.new(split.outputs["X"], mask.inputs[0])
    tree.links.new(mask.outputs[0], surface.inputs["Alpha"])
    return material


def test_rectangle(directory):
    scene = setup(192, 32)
    scene.render.resolution_y = 72
    mat = receiver_material("NATIVE_BSDF", 1)
    receiver = plane(scene, "Receiver", -3, 3, 0, mat)
    receiver.visible_shadow = False
    blocker = plane(scene, "Blocker", -3, 0, 1, mat.copy())
    remote = plane(scene, "Remote Alpha", 50, 51, 1, alpha_material())
    lamp = add_light(scene, "AREA")
    lamp.data.energy = 60
    lamp.data.shape = "RECTANGLE"
    lamp.data.size = 2.4
    lamp.data.size_y = .12
    for angle in (0, 90):
        lamp.rotation_euler.z = math.radians(angle)
        for samples in (1, 16):
            scene.eevee.hardware_raytracing_shadow_samples = samples
            widths = []
            for route, replay in (("DITHERED", False), ("BLENDED", False), ("BLENDED", True)):
                mat.surface_render_method = route
                remote.hide_render = not replay
                key = f"{angle}-{samples}-{route}-{replay}"
                blocker.hide_render = True
                clear, _ = render_mask(scene, directory / f"{key}-clear.exr")
                blocker.hide_render = False
                shaded, _ = render_mask(scene, directory / f"{key}.exr")
                profile = (shaded[24:48, :, 0] / clear[24:48, :, 0]).mean(axis=0)
                assert profile[:8].mean() < .05 and profile[-8:].mean() > .95, key
                widths.append(np.count_nonzero((profile > .1) & (profile < .9)))
            assert max(widths) - min(widths) <= 2, (angle, samples, widths)
            assert (min(widths) > 65 if angle == 0 else max(widths) < 8), widths


def test_overlap(directory):
    scene = setup(64, 1)
    scene.camera.data.ortho_scale = 1
    add_light(scene, "SUN").data.angle = 0
    mask = receiver_material("TEMPORAL", 1, classify=True)
    solid = receiver_material("NATIVE_BSDF", 1)
    solid.use_transparent_shadow = False
    verts = [(x, y, z) for z in (0, .8) for x, y in ((-1, -1), (1, -1), (1, 1), (-1, 1))]
    mesh = bpy.data.meshes.new("Two surfaces on the same receiver")
    mesh.from_pydata(verts, [], [(0, 1, 2, 3), (4, 5, 6, 7)])
    mesh.materials.append(mask)
    mesh.materials.append(solid)
    mesh.polygons[1].material_index = 1
    scene.collection.objects.link(bpy.data.objects.new("Self blocker", mesh))
    sheet = plane(scene, "Procedural opacity", -1, 1, 0, alpha_material())
    for method in ("DITHERED", "BLENDED"):
        mask.surface_render_method = method
        for side, height in (("front", .55), ("behind", 1.2)):
            sheet.location.z = height
            pixels, _ = render_mask(scene, directory / f"{method}-{side}.exr")
            # The left half is a hole. The right half casts an external shadow.
            np.testing.assert_allclose(pixels[32, 16, :3], [0, 0, 1], atol=.015)
            np.testing.assert_allclose(pixels[32, 48, :3], [0, int(side == "front"), 0], atol=.015)


if __name__ == "__main__":
    gpu.init()
    if not bpy.context.scene.eevee.is_hardware_raytracing_supported:
        print("Skipping hardware shadow test: Vulkan ray queries are unavailable")
        sys.exit(0)
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    test_rectangle(directory)
    test_overlap(directory)
    print("HWRT_SHADOW_CONSISTENCY_OK")
