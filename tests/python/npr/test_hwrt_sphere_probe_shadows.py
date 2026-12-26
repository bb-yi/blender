# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify sphere reflection probe captures work with hardware shadows enabled."""

import os
from pathlib import Path
import sys

import bpy
import gpu
from mathutils import Euler, Vector
import numpy as np


def clear_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = "BLENDER_EEVEE"
    scene.render.resolution_x = 160
    scene.render.resolution_y = 160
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
    eevee.taa_render_samples = 4
    eevee.use_taa_reprojection = False
    eevee.use_fast_gi = False
    eevee.use_shadows = True
    eevee.use_raytracing = True
    eevee.ray_tracing_method = "SCREEN"
    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.ray_tracing_options.use_denoise = False
    eevee.ray_tracing_options.trace_max_roughness = 1.0
    eevee.ray_tracing_options.screen_trace_quality = 1.0
    eevee.ray_tracing_options.resolution_scale = "1"
    eevee.gi_cubemap_resolution = "256"
    eevee.hardware_raytracing_shadow_samples = 1
    eevee.hardware_raytracing_shadow_transparency = 1.0
    return scene


def make_diffuse_material(name, color):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    bsdf = mat.node_tree.nodes.get("Principled BSDF")
    bsdf.inputs["Base Color"].default_value = (*color, 1.0)
    bsdf.inputs["Roughness"].default_value = 0.9
    bsdf.inputs["Specular IOR Level"].default_value = 0.0
    return mat


def make_mirror_material(name):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    bsdf = mat.node_tree.nodes.get("Principled BSDF")
    bsdf.inputs["Base Color"].default_value = (1.0, 1.0, 1.0, 1.0)
    bsdf.inputs["Metallic"].default_value = 1.0
    bsdf.inputs["Roughness"].default_value = 0.0
    return mat


def make_probe_reflection_material(name):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    tree = mat.node_tree
    tree.nodes.clear()
    out = tree.nodes.new("ShaderNodeOutputMaterial")
    emit = tree.nodes.new("ShaderNodeEmission")
    probe_col = tree.nodes.new("ShaderNodeLightProbeColor")
    tree.links.new(probe_col.outputs["Reflection"], emit.inputs["Color"])
    tree.links.new(emit.outputs["Emission"], out.inputs["Surface"])
    return mat


def make_shader_info_material(name):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    tree = mat.node_tree
    tree.nodes.clear()
    out = tree.nodes.new("ShaderNodeOutputMaterial")
    emit = tree.nodes.new("ShaderNodeEmission")
    info = tree.nodes.new("ShaderNodeShaderInfo")
    tree.links.new(info.outputs["Shadow"], emit.inputs["Color"])
    tree.links.new(emit.outputs["Emission"], out.inputs["Surface"])
    return mat


def add_quad(name, size, location, rotation_euler, material):
    r = size * 0.5
    mesh = bpy.data.meshes.new(name + "Mesh")
    mesh.from_pydata([(-r, -r, 0.0), (r, -r, 0.0), (r, r, 0.0), (-r, r, 0.0)], [], [(0, 1, 2, 3)])
    mesh.materials.append(material)
    obj = bpy.data.objects.new(name, mesh)
    bpy.context.scene.collection.objects.link(obj)
    obj.location = location
    obj.rotation_euler = rotation_euler
    return obj


def build_probe_scene(use_shader_info_wall=False):
    scene = clear_scene()

    # Camera looking along +Y at a mirror ball.
    cam_data = bpy.data.cameras.new("Camera")
    cam_data.lens = 50.0
    cam = bpy.data.objects.new("Camera", cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, -3.2, 0.0)
    cam.rotation_euler = (Vector((0.0, 0.0, 0.0)) - cam.location).to_track_quat("-Z", "Y").to_euler()
    scene.camera = cam

    # Mirror ball at origin.
    bpy.ops.mesh.primitive_uv_sphere_add(segments=48, ring_count=32, radius=0.65, location=(0.0, 0.0, 0.0))
    mirror = bpy.context.object
    mirror.name = "MirrorBall"
    mirror.data.materials.append(make_mirror_material("Mirror"))
    bpy.ops.object.shade_smooth()

    # Sphere reflection probe centered inside the mirror ball.
    probe_data = bpy.data.lightprobes.new("Sphere", "SPHERE")
    probe_data.influence_distance = 10.0
    probe_data.clip_start = 0.7
    probe_data.clip_end = 50.0
    probe = bpy.data.objects.new("Sphere", probe_data)
    scene.collection.objects.link(probe)
    probe.location = (0.0, 0.0, 0.0)

    # Large white wall behind the camera so screen-space tracing misses it completely
    # and the mirror ball must rely on the sphere reflection probe capture.
    wall_mat = make_shader_info_material("WallShaderInfo") if use_shader_info_wall else make_diffuse_material("Wall", (1.0, 1.0, 1.0))
    wall = add_quad("BackWall", 8.0, (0.0, -5.0, 0.0), Euler((-np.pi * 0.5, 0.0, 0.0)), wall_mat)

    # Shadow blocker placed off the mirror-to-wall sightline; an angled sun casts its
    # shadow onto the lower/center region of BackWall seen in the sphere probe reflection.
    blocker_mat = make_diffuse_material("Blocker", (0.0, 0.0, 0.0))
    blocker = add_quad("Blocker", 3.0, (0.0, -4.0, 1.0), Euler((-np.pi * 0.5, 0.0, 0.0)), blocker_mat)
    blocker.visible_camera = False

    # Sun shining along (0, -1, -1) so the blocker at z=+1 casts a shadow at (0, -5, 0).
    sun_data = bpy.data.lights.new("Sun", "SUN")
    sun_data.energy = 4.0
    sun_data.angle = 0.0
    sun_data.use_shadow = True
    sun = bpy.data.objects.new("Sun", sun_data)
    scene.collection.objects.link(sun)
    sun.rotation_euler = Euler((-np.pi * 0.25, 0.0, 0.0))

    return scene, wall, blocker, mirror, probe


def render_to_array(scene, path):
    scene.render.filepath = str(path)
    bpy.ops.render.render(write_still=True)
    img = bpy.data.images.load(str(path), check_existing=False)
    try:
        w, h = img.size
        arr = np.array(img.pixels[:], dtype=np.float32).reshape(h, w, 4)
    finally:
        bpy.data.images.remove(img)
    return arr


def main():
    out = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    out.mkdir(parents=True, exist_ok=True)
    gpu.init()
    if not bpy.context.scene.eevee.is_hardware_raytracing_supported:
        print("Skipping hardware shadow test: Vulkan ray queries are unavailable", flush=True)
        return

    # 1. SCREEN mode + diffuse back wall + sphere probe hardware shadows.
    # Sample slightly below the exact camera-axis reflection point (cy - 10, cx)
    # where the mirror ball directly reflects the shadowed lower portion of BackWall.
    scene, _wall, blocker, _mirror, _probe = build_probe_scene(use_shader_info_wall=False)
    blocker.hide_render = False
    img_blocked = render_to_array(scene, out / "screen_blocked.exr")
    blocker.hide_render = True
    img_lit = render_to_array(scene, out / "screen_lit.exr")

    cy, cx = img_lit.shape[0] // 2 + 4, img_lit.shape[1] // 2
    val_blocked = float(np.mean(img_blocked[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
    val_lit = float(np.mean(img_lit[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
    print(f"SPHERE_PROBE_SCREEN blocked={val_blocked:.5f} lit={val_lit:.5f}", flush=True)
    assert val_lit > 0.25, f"Sphere probe reflection should be lit: {val_lit}"
    assert val_blocked < 0.05 * val_lit, f"Sphere probe reflection should show hardware shadow: blocked={val_blocked}, lit={val_lit}"

    # 2. SCREEN mode + ShaderInfo Shadow on back wall (tests early_shadows + hwrt_receiver_id_tx).
    scene, _wall, blocker, _mirror, _probe = build_probe_scene(use_shader_info_wall=True)
    blocker.hide_render = False
    si_blocked = render_to_array(scene, out / "screen_shaderinfo_blocked.exr")
    blocker.hide_render = True
    si_lit = render_to_array(scene, out / "screen_shaderinfo_lit.exr")
    si_val_blocked = float(np.mean(si_blocked[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
    si_val_lit = float(np.mean(si_lit[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
    print(f"SPHERE_PROBE_SHADERINFO blocked={si_val_blocked:.5f} lit={si_val_lit:.5f}", flush=True)
    assert si_val_lit > 0.5, f"Sphere probe ShaderInfo reflection should be lit: {si_val_lit}"
    assert si_val_blocked < 0.05 * si_val_lit, f"Sphere probe ShaderInfo reflection should be shadowed: blocked={si_val_blocked}, lit={si_val_lit}"

    # 3. PATH_TRACING mode + sphere probe (verifies H1: probe prepass marks
    # hwrt_shadow_receiver=true so PT-native use_receiver_mask does not strip shadows).
    for use_si in (False, True):
        scene, _wall, blocker, mirror, _probe = build_probe_scene(use_shader_info_wall=use_si)
        mirror.data.materials[0] = make_probe_reflection_material("ProbeReflectReadback")
        scene.eevee.ray_tracing_method = "PATH_TRACING"
        scene.eevee.pathtracing_viewport_samples = 2
        scene.eevee.pathtracing_render_samples = 2
        scene.eevee.pathtracing_use_denoise = False
        label = "SHADERINFO" if use_si else "DIFFUSE"
        blocker.hide_render = False
        pt_blocked = render_to_array(scene, out / f"pt_probe_{label}_blocked.exr")
        blocker.hide_render = True
        pt_lit = render_to_array(scene, out / f"pt_probe_{label}_lit.exr")
        assert np.isfinite(pt_blocked).all() and np.isfinite(pt_lit).all()
        pt_val_blocked = float(np.mean(pt_blocked[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
        pt_val_lit = float(np.mean(pt_lit[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
        print(f"SPHERE_PROBE_PT[{label}] blocked={pt_val_blocked:.5f} lit={pt_val_lit:.5f}", flush=True)
        assert pt_val_lit > 0.25, f"PT sphere probe reflection ({label}) should be lit: {pt_val_lit}"
        assert pt_val_blocked < 0.05 * pt_val_lit, (
            f"PT sphere probe reflection ({label}) should preserve hardware shadows: "
            f"blocked={pt_val_blocked}, lit={pt_val_lit}"
        )
    print("SPHERE_PROBE_PT_OK", flush=True)

    # 3b. Outline enabled + sphere probe + hardware shadows (verifies H4: prepass normal
    # attachment matches Prepass::end_sync() when outline enables prepass normals).
    scene, _wall, blocker, _mirror, _probe = build_probe_scene(use_shader_info_wall=False)
    scene.eevee.use_outline = True
    blocker.hide_render = False
    ol_blocked = render_to_array(scene, out / "screen_outline_blocked.exr")
    blocker.hide_render = True
    ol_lit = render_to_array(scene, out / "screen_outline_lit.exr")
    ol_val_blocked = float(np.mean(ol_blocked[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
    ol_val_lit = float(np.mean(ol_lit[cy - 3 : cy + 3, cx - 3 : cx + 3, :3]))
    print(f"SPHERE_PROBE_OUTLINE blocked={ol_val_blocked:.5f} lit={ol_val_lit:.5f}", flush=True)
    assert ol_val_lit > 0.25 and ol_val_blocked < 0.05 * ol_val_lit, (
        f"Outline + sphere probe hardware shadow mismatch: blocked={ol_val_blocked}, lit={ol_val_lit}"
    )

    # 4. Unsupported hair curves shadow caster must still fail cleanly with Hardware shadows error.
    # Run in a child process because Blender sets process exit code 1 after any failed render op.
    import subprocess
    child_code = """
import bpy
scene = bpy.context.scene
scene.render.engine = "BLENDER_EEVEE"
scene.render.resolution_x = 64
scene.render.resolution_y = 64
scene.eevee.use_shadows = True
scene.eevee.use_raytracing = True
scene.eevee.ray_tracing_method = "SCREEN"
scene.eevee.ray_tracing_options.use_hardware_shadows = True
curves_data = bpy.data.hair_curves.new("UnsupportedCurves")
curves_data.add_curves([2])
curves_data.points[0].position = (-1.0, 0.0, 1.0)
curves_data.points[1].position = (1.0, 0.0, 1.0)
curve = bpy.data.objects.new("UnsupportedCurves", curves_data)
scene.collection.objects.link(curve)
curve.visible_shadow = True
try:
    bpy.ops.render.render(write_still=False)
except RuntimeError as exc:
    print(f"EXPECTED_UNSUPPORTED_ERROR={exc}", flush=True)
    raise SystemExit(0 if "Hardware shadows:" in str(exc) else 2)
raise SystemExit(3)
"""
    proc = subprocess.run(
        [bpy.app.binary_path, "--background", "--factory-startup", "--gpu-backend", "vulkan",
         "--python-exit-code", "42", "--python-expr", child_code],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace",
    )
    print(proc.stdout, flush=True)
    assert proc.returncode == 0 and "EXPECTED_UNSUPPORTED_ERROR=" in proc.stdout, (
        f"Expected unsupported curves child to report Hardware shadows error: rc={proc.returncode}"
    )

    print("HWRT_SPHERE_PROBE_SHADOWS_OK", flush=True)


if __name__ == "__main__":
    main()
