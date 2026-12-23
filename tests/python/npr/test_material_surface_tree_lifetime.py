# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""A new EEVEE pass must not execute nodes from a previous group evaluation."""

import re
import sys
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import near, scene

sc, material, emission = scene()
sc.eevee.taa_samples = 1
sc.eevee.use_taa_reprojection = False
sc.eevee.use_performance_profiler = True
sc.eevee.performance_profiler_average_window = 1
sc.eevee.use_shadows = False
sc.eevee.use_raytracing = False
sc.eevee.ray_tracing_options.use_hardware_shadows = False
tree = material.node_tree
group = bpy.data.node_groups.new("Expressions", "ShaderNodeTree")
group.interface.new_socket(name="Value", in_out="OUTPUT", socket_type="NodeSocketFloat")
output = group.nodes.new("NodeGroupOutput")
instance = tree.nodes.new("ShaderNodeGroup")
instance.node_tree = group
tree.links.new(instance.outputs[0], emission.inputs["Color"])
expression = group.nodes.new("ShaderNodeScriptExpression")
expression.expression = "0.35"
group.links.new(expression.outputs[0], output.inputs[0])
unused = [group.nodes.new("ShaderNodeValue") for _ in range(12)]

gpu.init()
area = next(a for a in bpy.context.screen.areas if a.type == "VIEW_3D")
region = next(r for r in area.regions if r.type == "WINDOW")
space = area.spaces.active
space.shading.type = "RENDERED"
space.overlay.show_overlays = False
buffer = gpu.types.GPUOffScreen(48, 48, format="RGBA32F")


def draw(label):
    bpy.context.view_layer.update()
    deps = bpy.context.evaluated_depsgraph_get()
    projection = sc.camera.calc_matrix_camera(deps, x=48, y=48)
    buffer.draw_view3d(sc, bpy.context.view_layer, space, region,
                       sc.camera.matrix_world.inverted(), projection,
                       do_color_management=False, draw_background=True)
    pixel = np.array(buffer.texture_color.read()).reshape(48, 48, 4)[24, 24, :3]
    near(pixel, [0.35] * 3)
    assert not expression.error_message, expression.error_message
    report = sc.eevee.performance_profiler_viewport_report
    line = next(line for line in report.splitlines() if "surface_reuses=" in line)
    print(label, pixel, line, flush=True)
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


try:
    initial = draw("initial")
    assert initial["surface_reuses"] > 0, initial
    # These edits replace the evaluated group nodes without changing the material output.
    # The first stationary draw requests another prepass while retaining compiled passes.
    for node in unused:
        group.nodes.remove(node)
        bpy.context.view_layer.update()
    edited = draw("after group edits")
    assert edited["material_hits"] > 0 and edited["builds"] > 0, edited
    # A stale pointer can still read plausible data if its allocation has not been reused.
    assert edited["surface_reuses"] == 0, edited
    sc.eevee.use_shadows = True
    draw("shadows")
finally:
    buffer.free()

print("MATERIAL_SURFACE_TREE_LIFETIME_OK", flush=True)
