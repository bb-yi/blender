# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import math
import os
import sys
from pathlib import Path

import bpy
import gpu
import numpy as np
from mathutils import Vector

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def test_unified_main_pass(output):
    """Option A: under hardware shadows and path tracing, all Shader Info shadow modes
    unify onto the shared hardware shadow main pass without per-fragment filter re-tracing.
    Genuine receiver-geometry overrides (linked World Position) still trace directly."""
    modes = ("SOFT_FILTERED", "PCF", "PCSS", "VSM", "VSSM", "MSM", "CHS", "HARD")
    for rt_method, label in (("SCREEN", "screen"), ("PATH_TRACING", "pt")):
        scene = fixture(192, mode="TEMPORAL", quality=16, classify=True, radius=0, resolution_limit=.006)
        scene.eevee.use_raytracing = True
        scene.eevee.ray_tracing_method = rt_method
        scene.eevee.ray_tracing_options.use_hardware_shadows = True
        scene.eevee.hardware_raytracing_shadow_samples = 16
        if rt_method == "PATH_TRACING":
            scene.eevee.pathtracing_res_scale_mode = "100"
            scene.eevee.pathtracing_use_denoise = False
        lamp = bpy.data.objects["TestLight0"].data
        tree = bpy.data.objects["Receiver"].active_material.node_tree
        node = next(node for node in tree.nodes if node.bl_idname == "ShaderNodeShaderInfo")

        node.shadow_mode = "TEMPORAL"
        node.inputs["PCF Radius"].default_value = -1
        lamp.shadow_filter_radius = 0
        baseline, _ = render_mask(scene, output / f"unified-{label}-TEMPORAL.exr")
        # Sharp lit/occluded separation and clean Shadow/Self/Cast classification.
        lit = baseline[96, 48, :3]
        occluded = baseline[96, 144, :3]
        assert lit[0] > 0.95 and lit[1] > 0.95 and lit[2] > 0.95, (label, lit)
        assert occluded[0] < 0.05 and occluded[1] > 0.95 and occluded[2] < 0.05, (label, occluded)

        lamp.shadow_filter_radius = 8
        for pcf_val in (0, 8):
            node.inputs["PCF Radius"].default_value = pcf_val
            other, _ = render_mask(scene, output / f"unified-{label}-pcf-{pcf_val}.exr")
            np.testing.assert_allclose(other[:, :, :3], baseline[:, :, :3], atol=0.005)

        for mode in modes:
            node.shadow_mode = mode
            if "PCF Radius" in node.inputs:
                node.inputs["PCF Radius"].default_value = 8
            node.stable_shadow_samples = 1 if mode == "SOFT_FILTERED" else 16
            other, _ = render_mask(scene, output / f"unified-{label}-{mode}.exr")
            np.testing.assert_allclose(other[:, :, :3], baseline[:, :, :3], atol=0.005)
            if mode == "SOFT_FILTERED":
                node.stable_shadow_samples = 16
                other16, _ = render_mask(scene, output / f"unified-{label}-SOFT_FILTERED-16.exr")
                np.testing.assert_allclose(other16[:, :, :3], baseline[:, :, :3], atol=0.005)

        # A linked World Position still uses a direct built-in hardware shadow query.
        node.shadow_mode = "TEMPORAL"
        lamp.shadow_filter_radius = 0
        geometry = tree.nodes.new("ShaderNodeNewGeometry")
        tree.links.new(geometry.outputs["Position"], node.inputs["World Position"])
        node.inputs["PCF Radius"].default_value = 0
        direct_zero, _ = render_mask(scene, output / f"unified-{label}-position-zero.exr")
        node.inputs["PCF Radius"].default_value = -1
        direct_default, _ = render_mask(scene, output / f"unified-{label}-position-default.exr")
        np.testing.assert_array_equal(direct_zero, direct_default)
        assert direct_zero[96, 48, 0] > 0.95 and direct_zero[96, 144, 0] < 0.05, label
        assert direct_zero[96, 144, 1] > 0.95 and direct_zero[96, 144, 2] < 0.05, label
        tree.nodes.remove(geometry)


def test_smooth_self_shadow(output, hardware):
    scene = fixture(64, light_count=2)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = hardware
    bpy.data.objects["Blocker"].location.x = 2.0
    receiver = bpy.data.objects["Receiver"]
    first = bpy.data.objects["TestLight0"]
    second = bpy.data.objects["TestLight1"]
    first.rotation_euler.y = 0.5
    second.rotation_euler.y = -0.5

    tree = receiver.active_material.node_tree
    info = next(node for node in tree.nodes if node.bl_idname == "ShaderNodeShaderInfo")
    normal = tree.nodes.new("ShaderNodeCombineXYZ")
    normal.inputs["X"].default_value = 1.0
    tree.links.new(normal.outputs[0], info.inputs["Normal"])

    label = "hwrt" if hardware else "map"
    assert info.use_smooth_self_shadow is False

    # Scenario 1: one front light and one back light. The back light has zero diffuse
    # contribution, so it must not drag down the lit side regardless of the switch or backend.
    off, _ = render_mask(scene, output / f"smooth-self-{label}-off.exr")
    info.use_smooth_self_shadow = True
    on, _ = render_mask(scene, output / f"smooth-self-{label}-on.exr")
    np.testing.assert_array_equal(on[:, :, 2], off[:, :, 2])
    np.testing.assert_allclose(off[32, 32, :3], [1.0, 1.0, 1.0], atol=0.004)
    np.testing.assert_allclose(on[32, 32, :3], [1.0, 1.0, 1.0], atol=0.004)

    # Scenario 2: both lights behind the shading normal. Smooth self-shadow shapes Shadow
    # and Self Shadow only under hardware shadows, leaving shadow-map mode untouched.
    first.rotation_euler.y = -0.5
    second.rotation_euler.y = -0.5
    info.use_smooth_self_shadow = False
    back_off, _ = render_mask(scene, output / f"smooth-self-back-{label}-off.exr")
    info.use_smooth_self_shadow = True
    back_on, _ = render_mask(scene, output / f"smooth-self-back-{label}-on.exr")
    np.testing.assert_array_equal(back_on[:, :, 2], back_off[:, :, 2])
    np.testing.assert_allclose(back_off[32, 32, :3], [1.0, 1.0, 1.0], atol=0.004)
    if hardware:
        np.testing.assert_allclose(back_on[32, 32, :3], [0.0, 0.0, 1.0], atol=0.004)
        first.data.use_shadow = False
        second.data.use_shadow = False
        unshadowed_light, _ = render_mask(scene, output / f"smooth-self-{label}-no-shadow-light.exr")
        np.testing.assert_allclose(unshadowed_light[32, 32, :3], [1.0, 1.0, 1.0], atol=0.004)

        # A forward receiver using only Shadow must still apply the toggle only under HWRT.
        first.data.use_shadow = True
        second.data.use_shadow = True
        receiver.active_material.surface_render_method = "BLENDED"
        info.shadow_mode = "SOFT_FILTERED"
        for name in ("Self Shadow", "Cast Shadow"):
            tree.links.remove(info.outputs[name].links[0])
        for enabled, expected in ((True, 0.0), (False, 1.0)):
            second.data.use_shadow = enabled
            first.data.use_shadow = enabled
            mask, _ = render_mask(scene, output / f"forward-horizon-{enabled}.exr")
            np.testing.assert_allclose(mask[32, 32, 0], expected, atol=0.004)
        first.data.use_shadow = True
        second.data.use_shadow = True
        info.use_smooth_self_shadow = False
        mask, _ = render_mask(scene, output / "forward-ignore-horizon.exr")
        np.testing.assert_allclose(mask[32, 32, 0], 1.0, atol=0.004)
    else:
        np.testing.assert_allclose(back_on[32, 32, :3], [1.0, 1.0, 1.0], atol=0.004)


def test_hardware_soft_terminator(output):
    option = "BLENDER_EEVEE_HWRT_SOFT_TERMINATOR"
    previous = os.environ.get(option)
    scene = fixture(192, radius=0.28, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    scene.eevee.hardware_raytracing_shadow_samples = 1
    scene.eevee.taa_render_samples = 32
    scene.camera.data.type = "ORTHO"
    scene.camera.data.ortho_scale = 2.5
    light = bpy.data.objects["TestLight0"]
    light.rotation_euler.y = 0.95

    material = bpy.data.objects["Receiver"].active_material
    for name in ("Receiver", "Blocker"):
        bpy.data.objects.remove(bpy.data.objects[name], do_unlink=True)
    bpy.ops.mesh.primitive_uv_sphere_add(segments=24, ring_count=12)
    sphere = bpy.context.object
    for polygon in sphere.data.polygons:
        polygon.use_smooth = True
    sphere.data.materials.append(material)
    tree = material.node_tree
    info = next(n for n in tree.nodes if n.bl_idname == "ShaderNodeShaderInfo")
    info.use_smooth_self_shadow = False
    combine = next(n for n in tree.nodes if n.bl_idname == "ShaderNodeCombineXYZ")

    def pair(label):
        pixels = []
        for enabled in (False, True):
            os.environ[option] = str(int(enabled))
            image, _ = render_mask(scene, output / f"soft-terminator-{label}-{int(enabled)}.exr")
            pixels.append(image)
        return pixels

    try:
        before, after = pair("sphere")
        # This strip crosses the penumbra inside the silhouette of the faceted sphere.
        # Count large jumps and require a partially lit band to remain.
        strips = [image[55:137, 28:63, 0] for image in (before, after)]
        jumps = [sum(np.count_nonzero(np.abs(np.diff(strip, axis=axis)) > 0.1)
                     for axis in (0, 1)) for strip in strips]
        assert jumps[0] > 60 and jumps[1] < jumps[0] * 0.8, jumps
        assert np.count_nonzero((strips[1] > 0.15) & (strips[1] < 0.85)) > 200

        light.data.angle = 0
        before, after = pair("hard")
        np.testing.assert_array_equal(before, after)

        light.data.angle = 0.28
        sun_direction = Vector((math.sin(0.95), 0, math.cos(0.95)))
        bpy.ops.mesh.primitive_cube_add(size=0.4, location=Vector((0, 0, 1)) + sun_direction)
        blocker = bpy.context.object
        blocker.visible_camera = False
        cast_link = tree.links.new(info.outputs["Cast Shadow"], combine.inputs[2])
        before, after = pair("cast")
        assert before[96, 96, 2] < 0.1
        np.testing.assert_array_equal(before, after)
        tree.links.remove(cast_link)

        translucent = bpy.data.materials.new("Constant alpha shadow")
        translucent.use_nodes = True
        translucent.use_transparent_shadow = True
        translucent.node_tree.nodes["Principled BSDF"].inputs["Alpha"].default_value = 0.5
        blocker.data.materials.append(translucent)
        before, after = pair("transmissive")
        assert 0.05 < before[96, 96, 0] < 0.95, before[96, 96, 0]
        np.testing.assert_array_equal(before, after)
    finally:
        if previous is None:
            os.environ.pop(option, None)
        else:
            os.environ[option] = previous


if __name__ == "__main__":
    gpu.init()
    if not bpy.context.scene.eevee.is_hardware_raytracing_supported:
        print("Skipping hardware shadow test: Vulkan ray queries are unavailable")
        sys.exit(0)
    output = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    test_unified_main_pass(output)
    test_smooth_self_shadow(output, hardware=True)
    test_smooth_self_shadow(output, hardware=False)
    test_hardware_soft_terminator(output)
    print("HWRT_NINE_SHADOW_METHODS_OK", flush=True)
