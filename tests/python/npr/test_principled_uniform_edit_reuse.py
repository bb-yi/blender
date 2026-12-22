# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify direct Principled inputs update through the shared material UBO."""

import os
import re
import sys
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import scene


MODE = os.environ.get("NPR_UNIFORM_MODE", "SCREEN").upper()
if MODE not in {"SCREEN", "PT"}:
    raise RuntimeError(f"NPR_UNIFORM_MODE must be SCREEN or PT, got {MODE!r}")


def profiler_counts(scene):
    line = next(line for line in scene.eevee.performance_profiler_viewport_report.splitlines()
                if "pass_misses=" in line)
    return line, {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def main():
    s, material, _ = scene()
    tree = material.node_tree
    tree.nodes.clear()
    output = tree.nodes.new("ShaderNodeOutputMaterial")
    principled = tree.nodes.new("ShaderNodeBsdfPrincipled")
    principled.inputs["Base Color"].default_value = (0.2, 0.2, 0.2, 1.0)
    principled.inputs["Metallic"].default_value = 1.0
    principled.inputs["Roughness"].default_value = 0.15
    tree.links.new(principled.outputs["BSDF"], output.inputs["Surface"])

    s.world = bpy.data.worlds.new("Uniform Probe World")
    background = s.world.node_tree.nodes["Background"]
    background.inputs["Color"].default_value = (0.5, 0.5, 0.5, 1.0)
    background.inputs["Strength"].default_value = 2.0
    s.eevee.taa_samples = 1
    s.eevee.use_taa_reprojection = False
    s.eevee.use_performance_profiler = True
    s.eevee.performance_profiler_average_window = 1
    s.eevee.use_raytracing = True
    if MODE == "PT":
        s.eevee.ray_tracing_method = "PATH_TRACING"
        s.eevee.pathtracing_use_denoise = False
        s.eevee.pathtracing_use_sharc = False
        s.eevee.pathtracing_use_neeat = False
        s.eevee.pathtracing_use_caustics = False
        s.eevee.taa_render_samples = 1
    else:
        s.eevee.ray_tracing_method = "SCREEN"

    gpu.init()
    area = next(a for a in bpy.context.screen.areas if a.type == "VIEW_3D")
    region = next(r for r in area.regions if r.type == "WINDOW")
    space = area.spaces.active
    space.shading.type = "RENDERED"
    space.overlay.show_overlays = False
    buffer = gpu.types.GPUOffScreen(64, 48, format="RGBA32F")

    def draw(label):
        depsgraph = bpy.context.evaluated_depsgraph_get()
        projection = s.camera.calc_matrix_camera(depsgraph, x=64, y=48)
        buffer.draw_view3d(s,
                           bpy.context.view_layer,
                           space,
                           region,
                           s.camera.matrix_world.inverted(),
                           projection,
                           do_color_management=False,
                           draw_background=True)
        pixels = np.array(buffer.texture_color.read()).reshape(48, 64, 4)
        line, counts = profiler_counts(s)
        print(label, pixels[24, 32, :3].tolist(), line, flush=True)
        return pixels[24, 32, :3], counts

    try:
        initial, _ = draw("initial")
        # A monochrome metallic layout may not have the channels needed for tinted reflection.
        principled.inputs["Base Color"].default_value = (0.05, 0.1, 0.8, 1.0)
        bpy.context.view_layer.update()
        blue, variant = draw("monochrome-to-color")
        assert variant["builds"] > 0 and variant["uniform_updates"] == 0, variant
        assert blue[2] > blue[0] * 2.0
        principled.inputs["Base Color"].default_value = (0.8, 0.1, 0.05, 1.0)
        principled.inputs["Roughness"].default_value = 0.8
        bpy.context.view_layer.update()
        parameter, counts = draw("parameter")
        assert parameter[0] > parameter[1] * 2.0
        assert parameter[0] > parameter[2] * 2.0
        assert np.max(np.abs(parameter - initial)) > 0.1
        assert counts.get("uniform_updates", 0) > 0, counts
        assert counts["builds"] == 0, counts
        assert counts.get("pass_misses", 0) == 0, counts

        # A safe UBO edit must not mask a simultaneous edit to a Principled lobe weight.
        principled.inputs["Metallic"].default_value = 0.0
        principled.inputs["Roughness"].default_value = 0.35
        bpy.context.view_layer.update()
        mixed, mixed_counts = draw("mixed-safe-and-variant")
        assert mixed_counts.get("builds", 0) > 0, mixed_counts
        assert mixed_counts.get("uniform_updates", 0) == 0, mixed_counts
        assert np.max(np.abs(mixed - parameter)) > 0.05
    finally:
        buffer.free()
    print(f"Principled uniform edit reuse passed ({MODE})")


if __name__ == "__main__":
    main()
