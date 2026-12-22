# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Reuse direct material uniforms across multiple materials sharing a node group.

Set NPR_UNIFORM_MODE=SCREEN or NPR_UNIFORM_MODE=PT to select the viewport path.
"""

import os
import re
import sys
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import glsl, near, scene


MODE = os.environ.get("NPR_UNIFORM_MODE", "SCREEN").upper()
if MODE not in {"SCREEN", "PT"}:
    raise RuntimeError(f"NPR_UNIFORM_MODE must be SCREEN or PT, got {MODE!r}")


def _report_counts(report):
    line = next(line for line in report.splitlines() if "pass_misses=" in line)
    return line, {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def main():
    s, material_a, emission_a = scene()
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

    first = bpy.context.object
    first.location.x = -1.0
    material_b = bpy.data.materials.new("Uniform Probe B")
    material_b.node_tree.nodes.clear()
    output_b = material_b.node_tree.nodes.new("ShaderNodeOutputMaterial")
    emission_b = material_b.node_tree.nodes.new("ShaderNodeEmission")
    material_b.node_tree.links.new(emission_b.outputs[0], output_b.inputs["Surface"])
    second = bpy.data.objects.new("Uniform Probe B", first.data.copy())
    bpy.context.collection.objects.link(second)
    second.location.x = 1.0
    second.data.materials.clear()
    second.data.materials.append(material_b)

    group = bpy.data.node_groups.new("Shared uniform group", "ShaderNodeTree")
    group.interface.new_socket(name="Color", in_out="OUTPUT", socket_type="NodeSocketColor")
    group_output = group.nodes.new("NodeGroupOutput")
    value = group.nodes.new("ShaderNodeRGB")
    hue_sat = group.nodes.new("ShaderNodeHueSaturation")
    value.outputs[0].default_value = (0.2, 0.2, 0.2, 1.0)
    group.links.new(value.outputs[0], hue_sat.inputs["Color"])
    tint = glsl(group, 'vec4 tint(vec4 color) { return color; }', 'tint')
    group.links.new(hue_sat.outputs["Color"], tint.inputs[0])
    group.links.new(tint.outputs[0], group_output.inputs["Color"])
    for material, emission in ((material_a, emission_a), (material_b, emission_b)):
        instance = material.node_tree.nodes.new("ShaderNodeGroup")
        instance.node_tree = group
        material.node_tree.links.new(instance.outputs["Color"], emission.inputs["Color"])

    gpu.init()
    area = next(a for a in bpy.context.screen.areas if a.type == "VIEW_3D")
    region = next(r for r in area.regions if r.type == "WINDOW")
    space = area.spaces.active
    space.shading.type = "RENDERED"
    space.overlay.show_overlays = False
    buffer = gpu.types.GPUOffScreen(128, 48, format="RGBA32F")

    def draw(label, expected):
        depsgraph = bpy.context.evaluated_depsgraph_get()
        projection = s.camera.calc_matrix_camera(depsgraph, x=128, y=48)
        buffer.draw_view3d(s, bpy.context.view_layer, space, region,
                           s.camera.matrix_world.inverted(), projection,
                           do_color_management=False, draw_background=True)
        pixels = np.array(buffer.texture_color.read()).reshape(48, 128, 4)
        # The planes occupy the two halves of the orthographic camera.
        if expected is not None:
            near(pixels[24, 32, :3], expected)
            near(pixels[24, 96, :3], expected)
        line, counts = _report_counts(s.eevee.performance_profiler_viewport_report)
        print(label, line, flush=True)
        return counts, pixels

    try:
        draw("initial", (0.2, 0.2, 0.2))
        value.outputs[0].default_value = (0.75, 0.75, 0.75, 1.0)
        bpy.context.view_layer.update()
        parameter, pixels = draw("parameter", (0.75, 0.75, 0.75))
        assert parameter.get("uniform_updates", 0) > 0, parameter
        assert parameter.get("pass_misses", 0) == 0, parameter

        value.outputs[0].default_value = (0.75, 0.25, 0.1, 1.0)
        bpy.context.view_layer.update()
        _, pixels = draw("saturated", (0.75, 0.25, 0.1))
        hue_sat.inputs["Hue"].default_value = 0.72
        bpy.context.view_layer.update()
        hue_parameter, hue_pixels = draw("hue-parameter", None)
        assert hue_parameter.get("uniform_updates", 0) > 0, hue_parameter
        assert hue_parameter.get("pass_misses", 0) == 0, hue_parameter
        assert hue_parameter["builds"] == 0, hue_parameter
        for x in (32, 96):
            assert np.max(np.abs(hue_pixels[24, x, :3] - pixels[24, x, :3])) > 0.05

        value.outputs[0].default_value = (0.75, 0.75, 0.75, 1.0)
        hue_sat.inputs["Hue"].default_value = 0.5
        bpy.context.view_layer.update()
        _, pixels = draw("reset", (0.75, 0.75, 0.75))

        invert = group.nodes.new("ShaderNodeInvert")
        group.links.new(tint.outputs[0], invert.inputs["Color"])
        group.links.new(invert.outputs[0], group_output.inputs["Color"])
        value.outputs[0].default_value = (0.625, 0.625, 0.625, 1.0)
        bpy.context.view_layer.update()
        rewired, _ = draw("rewired", (0.375, 0.375, 0.375))
        assert rewired.get("pass_misses", 0) > 0, rewired

        tint.script.from_string('vec4 tint(vec4 color) { return color * 0.5; }')
        value.outputs[0].default_value = (0.5, 0.5, 0.5, 1.0)
        bpy.context.view_layer.update()
        mixed, _ = draw("script-and-parameter", (0.75, 0.75, 0.75))
        assert mixed["builds"] > 0 and mixed["uniform_updates"] == 0, mixed

        # Stage 2: NPR Surface Diffusion uses inline lexical scope (no generated_sources
        # wrapper), so editing upstream independent value uniforms reuses the compiled
        # shader with zero rebuilds and zero pass misses. (Closure-node inputs themselves
        # remain marked indirect by uniform_tracking when ShaderNodeNPRSurfaceDiffusion is
        # present, because ntree_shader_copy_branch does not copy socket provenance.)
        diff_a = material_a.node_tree.nodes.new("ShaderNodeNPRSurfaceDiffusion")
        diff_a.inputs["Strength"].default_value = 1.0
        diff_a.inputs["Scale"].default_value = 0.05
        material_a.node_tree.links.new(emission_a.outputs[0], diff_a.inputs["Shader"])
        material_a.node_tree.links.new(diff_a.outputs["Shader"],
                                       material_a.node_tree.get_output_node("EEVEE").inputs["Surface"])
        bpy.context.view_layer.update()
        draw("diffusion-initial", None)
        value.outputs[0].default_value = (0.3, 0.8, 0.4, 1.0)
        bpy.context.view_layer.update()
        diff_edit1, _ = draw("diffusion-upstream-parameter", None)
        assert diff_edit1.get("uniform_updates", 0) > 0, diff_edit1
        assert diff_edit1.get("pass_misses", 0) == 0, diff_edit1
        hue_sat.inputs["Hue"].default_value = 0.35
        bpy.context.view_layer.update()
        diff_edit2, _ = draw("diffusion-upstream-hue", None)
        assert diff_edit2.get("uniform_updates", 0) > 0, diff_edit2
        assert diff_edit2.get("pass_misses", 0) == 0, diff_edit2
        assert diff_edit2["builds"] == 0, diff_edit2
    finally:
        buffer.free()
    print(f"Material uniform edit reuse passed ({MODE})")


if __name__ == "__main__":
    main()
