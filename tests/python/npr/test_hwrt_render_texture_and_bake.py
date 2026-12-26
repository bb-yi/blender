# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify Render Texture hardware shadow prepass attachments and bake fallback to native shadows."""

import os
from pathlib import Path
import sys

import bpy
import gpu
from mathutils import Euler, Vector
import numpy as np


def reset_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = "BLENDER_EEVEE"
    scene.render.resolution_x = 128
    scene.render.resolution_y = 128
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = "OPEN_EXR"
    scene.render.image_settings.color_mode = "RGBA"
    scene.render.image_settings.color_depth = "32"
    scene.render.use_compositing = False
    scene.render.film_transparent = False
    scene.view_settings.view_transform = "Standard"
    scene.view_settings.look = "None"
    scene.view_settings.exposure = 0.0
    scene.view_settings.gamma = 1.0

    world = bpy.data.worlds.new("DarkWorld")
    world.use_nodes = True
    bg = world.node_tree.nodes.get("Background")
    bg.inputs["Color"].default_value = (0.0, 0.0, 0.0, 1.0)
    bg.inputs["Strength"].default_value = 0.0
    scene.world = world

    eevee = scene.eevee
    eevee.taa_samples = 1
    eevee.taa_render_samples = 1
    eevee.use_taa_reprojection = False
    eevee.use_fast_gi = False
    eevee.use_shadows = True
    eevee.use_raytracing = True
    eevee.ray_tracing_method = "SCREEN"
    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.ray_tracing_options.use_denoise = False
    eevee.hardware_raytracing_shadow_samples = 1
    eevee.hardware_raytracing_shadow_transparency = 1.0
    return scene


def add_plane(name, size, location, material, with_uv=True):
    r = size * 0.5
    mesh = bpy.data.meshes.new(name + "Mesh")
    mesh.from_pydata([(-r, -r, 0.0), (r, -r, 0.0), (r, r, 0.0), (-r, r, 0.0)], [], [(0, 1, 2, 3)])
    if with_uv:
        uv = mesh.uv_layers.new(name="UVMap")
        for loop, coord in zip(uv.data, ((0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0))):
            loop.uv = coord
    mesh.materials.append(material)
    obj = bpy.data.objects.new(name, mesh)
    bpy.context.scene.collection.objects.link(obj)
    obj.location = location
    return obj


def add_camera(name, location, target, ortho_scale=4.0):
    data = bpy.data.cameras.new(name)
    data.type = "ORTHO"
    data.ortho_scale = ortho_scale
    cam = bpy.data.objects.new(name, data)
    bpy.context.scene.collection.objects.link(cam)
    cam.location = location
    cam.rotation_euler = (Vector(target) - cam.location).to_track_quat("-Z", "Y").to_euler()
    return cam


def render_array(scene, path):
    scene.render.filepath = str(path)
    bpy.ops.render.render(write_still=True)
    img = bpy.data.images.load(str(path), check_existing=False)
    try:
        w, h = img.size
        return np.array(img.pixels[:], dtype=np.float32).reshape(h, w, 4)
    finally:
        bpy.data.images.remove(img)


def test_render_texture_hardware_shadows(out):
    scene = reset_scene()

    # Receiver uses ShaderInfo Shadow/Self Shadow/Cast Shadow classification, which requires
    # prepass_normal_tx and hwrt_receiver_id_tx to be attached and cleared to 0xFFFFFFFFu.
    receiver_mat = bpy.data.materials.new("RTReceiverShaderInfo")
    receiver_mat.use_nodes = True
    tree = receiver_mat.node_tree
    tree.nodes.clear()
    out_node = tree.nodes.new("ShaderNodeOutputMaterial")
    emit = tree.nodes.new("ShaderNodeEmission")
    combine = tree.nodes.new("ShaderNodeCombineColor")
    info = tree.nodes.new("ShaderNodeShaderInfo")
    tree.links.new(info.outputs["Shadow"], combine.inputs["Red"])
    tree.links.new(info.outputs["Self Shadow"], combine.inputs["Green"])
    tree.links.new(info.outputs["Cast Shadow"], combine.inputs["Blue"])
    tree.links.new(combine.outputs["Color"], emit.inputs["Color"])
    tree.links.new(emit.outputs["Emission"], out_node.inputs["Surface"])

    blocker_mat = bpy.data.materials.new("Blocker")
    blocker_mat.use_nodes = True
    bsdf = blocker_mat.node_tree.nodes.get("Principled BSDF")
    bsdf.inputs["Base Color"].default_value = (0.0, 0.0, 0.0, 1.0)

    add_plane("Receiver", 4.0, (0.0, 0.0, 0.0), receiver_mat)
    blocker = add_plane("Blocker", 1.2, (0.0, 0.0, 1.0), blocker_mat)
    blocker.visible_camera = False

    sun_data = bpy.data.lights.new("Sun", "SUN")
    sun_data.energy = 2.0
    sun_data.angle = 0.0
    sun_data.use_shadow = True
    sun = bpy.data.objects.new("Sun", sun_data)
    scene.collection.objects.link(sun)
    sun.rotation_euler = Euler((0.0, 0.0, 0.0))

    rt_cam = add_camera("RTCam", (0.0, 0.0, 5.0), (0.0, 0.0, 0.0), ortho_scale=4.0)
    rt = scene.eevee.render_textures.add()
    rt.enabled = True
    rt.camera = rt_cam
    rt.source = "COLOR"
    rt.format = "RGBA16F"
    rt.update_mode = "EVERY_FRAME"
    rt.resolution_x = 128
    rt.resolution_y = 128

    # Main camera views a separate display plane that samples the Render Texture across UVs.
    display_mat = bpy.data.materials.new("RTDisplay")
    display_mat.use_nodes = True
    dtree = display_mat.node_tree
    dtree.nodes.clear()
    dout = dtree.nodes.new("ShaderNodeOutputMaterial")
    demit = dtree.nodes.new("ShaderNodeEmission")
    rt_node = dtree.nodes.new("ShaderNodeRenderTexture")
    rt_node.render_texture = f"RENDER_TEXTURE_{rt.uid}"
    tc = dtree.nodes.new("ShaderNodeTexCoord")
    dtree.links.new(tc.outputs["UV"], rt_node.inputs["Vector"])
    dtree.links.new(rt_node.outputs["Color"], demit.inputs["Color"])
    dtree.links.new(demit.outputs["Emission"], dout.inputs["Surface"])

    display_plane = add_plane("Display", 4.0, (20.0, 0.0, 0.0), display_mat)
    display_plane.visible_shadow = False
    scene.camera = add_camera("MainCam", (20.0, 0.0, 5.0), (20.0, 0.0, 0.0), ortho_scale=4.0)

    blocker.hide_render = False
    img_blocked = render_array(scene, out / "rt_hwrt_blocked.exr")
    blocker.hide_render = True
    img_lit = render_array(scene, out / "rt_hwrt_lit.exr")

    cy, cx = img_blocked.shape[0] // 2, img_blocked.shape[1] // 2
    blocked_center = img_blocked[cy - 4 : cy + 4, cx - 4 : cx + 4, :3].mean(axis=(0, 1))
    blocked_corner = img_blocked[8:16, 8:16, :3].mean(axis=(0, 1))
    lit_center = img_lit[cy - 4 : cy + 4, cx - 4 : cx + 4, :3].mean(axis=(0, 1))

    print(
        f"RT_HWRT blocked_center={blocked_center.tolist()} "
        f"blocked_corner={blocked_corner.tolist()} lit_center={lit_center.tolist()}",
        flush=True,
    )
    assert np.isfinite(img_blocked).all() and np.isfinite(img_lit).all()
    # Cast shadow: R=0 (shadowed), G=1 (not self-shadowed), B=0 (cast-shadowed).
    np.testing.assert_allclose(blocked_center, [0.0, 1.0, 0.0], atol=0.04)
    np.testing.assert_allclose(blocked_corner, [1.0, 1.0, 1.0], atol=0.04)
    np.testing.assert_allclose(lit_center, [1.0, 1.0, 1.0], atol=0.04)


def build_bake_shadow_scene(method):
    scene = reset_scene()
    scene.eevee.ray_tracing_method = method
    scene.eevee.hardware_raytracing_shadow_samples = 1
    scene.eevee.pathtracing_render_samples = 2
    scene.eevee.pathtracing_use_denoise = False

    sun_data = bpy.data.lights.new("Sun", "SUN")
    sun_data.energy = 3.0
    sun_data.angle = 0.0
    sun_data.use_shadow = True
    sun = bpy.data.objects.new("Sun", sun_data)
    scene.collection.objects.link(sun)
    sun.rotation_euler = Euler((0.0, 0.0, 0.0))

    mat = bpy.data.materials.new("Diffuse")
    mat.use_nodes = True
    bsdf = mat.node_tree.nodes.get("Principled BSDF")
    bsdf.inputs["Base Color"].default_value = (1.0, 1.0, 1.0, 1.0)
    bsdf.inputs["Roughness"].default_value = 1.0
    bsdf.inputs["Specular IOR Level"].default_value = 0.0

    floor = add_plane("Floor", 6.0, (0.0, 0.0, 0.0), mat)
    blocker = add_plane("Blocker", 2.0, (0.0, 0.0, 1.0), mat)
    return scene, floor, blocker


def test_irradiance_volume_bake_with_hwrt_enabled(out, method):
    # Follow the geometry of 143-eevee-light-shader-volume-probe-bake: a vertical wall lit by
    # a point light with a blocker between light and wall, and a Volume Probe just in front
    # of the wall. Swap the wall material to LightProbeColor after baking to read irradiance.
    def bake_and_sample(label, blocked):
        scene = reset_scene()
        scene.eevee.ray_tracing_method = method
        scene.eevee.hardware_raytracing_shadow_samples = 1
        scene.eevee.pathtracing_render_samples = 2
        scene.eevee.pathtracing_use_denoise = False

        mat = bpy.data.materials.new("Diffuse")
        mat.use_nodes = True
        bsdf = mat.node_tree.nodes.get("Principled BSDF")
        bsdf.inputs["Base Color"].default_value = (1.0, 1.0, 1.0, 1.0)
        bsdf.inputs["Roughness"].default_value = 0.8
        bsdf.inputs["Specular IOR Level"].default_value = 0.0

        bpy.ops.mesh.primitive_plane_add(
            size=2.5, location=(0.0, 0.0, 1.0), rotation=(np.pi * 0.5, 0.0, 0.0)
        )
        wall = bpy.context.object
        wall.name = "Wall"
        wall.data.materials.append(mat)

        if blocked:
            bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0.0, -0.7, 1.0))
            blocker = bpy.context.object
            blocker.name = "Blocker"
            blocker.scale = (0.7, 0.1, 0.7)
            blocker.data.materials.append(mat)

        light_data = bpy.data.lights.new("Point", "POINT")
        light_data.energy = 650.0
        light_data.shadow_soft_size = 0.02
        light_data.use_shadow = True
        light = bpy.data.objects.new("Point", light_data)
        scene.collection.objects.link(light)
        light.location = (0.0, -1.5, 1.0)

        bpy.ops.object.lightprobe_add(type="VOLUME", location=(0.0, -0.08, 1.0))
        probe = bpy.context.object
        probe.name = "Volume"
        probe.scale = (1.25, 0.6, 1.25)
        data = probe.data
        data.resolution_x = 4
        data.resolution_y = 3
        data.resolution_z = 4
        data.capture_distance = 3.0
        data.surfel_density = 12
        data.bake_samples = 8
        data.capture_world = False
        data.capture_indirect = True
        data.capture_emission = False
        data.surface_bias = 0.02
        data.escape_bias = 0.02
        data.normal_bias = 0.0
        data.view_bias = 0.0
        data.facing_bias = 0.0
        data.validity_threshold = 0.0
        data.dilation_threshold = 0.0
        data.clamp_direct = 0.0
        data.clamp_indirect = 0.0

        bpy.ops.object.select_all(action="DESELECT")
        probe.select_set(True)
        bpy.context.view_layer.objects.active = probe
        bpy.context.view_layer.update()
        res = bpy.ops.object.lightprobe_cache_bake(subset="ACTIVE")
        assert "FINISHED" in res, f"Volume probe bake failed ({method}, {label}): {res}"

        disp_mat = bpy.data.materials.new("ProbeDisplay")
        disp_mat.use_nodes = True
        tree = disp_mat.node_tree
        tree.nodes.clear()
        out_node = tree.nodes.new("ShaderNodeOutputMaterial")
        emit = tree.nodes.new("ShaderNodeEmission")
        probe_col = tree.nodes.new("ShaderNodeLightProbeColor")
        tree.links.new(probe_col.outputs["Irradiance"], emit.inputs["Color"])
        tree.links.new(emit.outputs["Emission"], out_node.inputs["Surface"])
        wall.data.materials[0] = disp_mat
        light.hide_render = True
        light.hide_viewport = True
        if blocked:
            blocker.hide_render = True
            blocker.hide_viewport = True
        # Read back baked Volume Probe irradiance using rasterized EEVEE since the PT
        # rendering path does not evaluate LightProbeColor from the volume probe cache.
        scene.eevee.ray_tracing_method = "SCREEN"
        scene.camera = add_camera("Cam", (0.0, -4.0, 1.0), (0.0, 0.0, 1.0), ortho_scale=2.5)
        img = render_array(scene, out / f"volume_bake_{method}_{label}.exr")
        cy, cx = img.shape[0] // 2, img.shape[1] // 2
        return float(img[cy - 6 : cy + 6, cx - 6 : cx + 6, :3].mean())

    val_blocked = bake_and_sample("blocked", True)
    val_lit = bake_and_sample("lit", False)
    print(f"VOLUME_BAKE_HWRT[{method}] blocked={val_blocked:.5f} lit={val_lit:.5f}", flush=True)
    assert val_lit > 0.05, f"Volume bake lit irradiance too low ({method}): {val_lit}"
    assert val_blocked < 0.7 * val_lit, (
        f"Volume bake should contain shadow occlusion ({method}): blocked={val_blocked}, lit={val_lit}"
    )


def test_color_bake_with_hwrt_enabled(method):
    scene, floor, blocker = build_bake_shadow_scene(method)
    scene.render.bake.target = "IMAGE_TEXTURES"
    scene.render.bake.use_clear = True
    scene.render.bake.margin = 0

    img = bpy.data.images.new(f"BakeShadow_{method}", 32, 32, alpha=True, float_buffer=True)
    img.colorspace_settings.name = "Non-Color"

    mat = bpy.data.materials.new(f"BakeShaderInfo_{method}")
    mat.use_nodes = True
    tree = mat.node_tree
    tree.nodes.clear()
    out_node = tree.nodes.new("ShaderNodeOutputMaterial")
    emit = tree.nodes.new("ShaderNodeEmission")
    info = tree.nodes.new("ShaderNodeShaderInfo")
    info.shadow_mode = "TEMPORAL"
    tree.links.new(info.outputs["Shadow"], emit.inputs["Color"])
    tree.links.new(emit.outputs["Emission"], out_node.inputs["Surface"])
    tex = tree.nodes.new("ShaderNodeTexImage")
    tex.image = img
    tex.select = True
    tree.nodes.active = tex
    floor.data.materials[0] = mat

    blocker.hide_render = False
    bpy.ops.object.select_all(action="DESELECT")
    floor.select_set(True)
    bpy.context.view_layer.objects.active = floor
    bpy.context.view_layer.update()
    res = bpy.ops.object.bake(type="EMIT")
    assert "FINISHED" in res, f"Color bake failed ({method}): {res}"

    arr = np.array(img.pixels[:], dtype=np.float32).reshape(32, 32, 4)[:, :, 0]
    center_val = float(arr[14:18, 14:18].mean())
    corner_val = float(arr[2:6, 2:6].mean())
    print(f"COLOR_BAKE_HWRT[{method}] center={center_val:.5f} corner={corner_val:.5f}", flush=True)
    assert corner_val > 0.9, f"Color bake corner should be lit ({method}): {corner_val}"
    assert center_val < 0.1, f"Color bake center should be shadowed ({method}): {center_val}"


def main():
    out = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    out.mkdir(parents=True, exist_ok=True)
    gpu.init()
    if not bpy.context.scene.eevee.is_hardware_raytracing_supported:
        print("Skipping hardware shadow test: Vulkan ray queries are unavailable", flush=True)
        return

    test_render_texture_hardware_shadows(out)
    for method in ("SCREEN", "PATH_TRACING"):
        test_irradiance_volume_bake_with_hwrt_enabled(out, method)
        test_color_bake_with_hwrt_enabled(method)
    print("HWRT_RENDER_TEXTURE_AND_BAKE_OK", flush=True)


if __name__ == "__main__":
    main()
