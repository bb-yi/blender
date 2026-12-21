# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""An explicit Planar Probe must read its capture even when PT replaces automatic reflections."""

from pathlib import Path
import sys

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_planar_probe as probe


def check():
    scene, mat, node, target, receiver, sources = probe.fixture('Color', 'OBJECT')
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = False

    # All sources are hidden from the main camera. Each quadrant must come from the capture.
    for method in ('DITHERED', 'BLENDED'):
        mat.surface_render_method = method
        for mode in ('SCREEN', 'PATH_TRACING'):
            eevee.ray_tracing_method = mode
            pixels = probe.render('planar_' + mode + '_' + method)
            for index, (u, v) in enumerate(((0.25, 0.25), (0.75, 0.25), (0.25, 0.75), (0.75, 0.75))):
                probe.near(probe.sample(pixels, u, v), probe.COLORS[index])

    mat.surface_render_method = 'DITHERED'
    probe.wire_output(mat, node.outputs['Depth'])
    probe.near(probe.sample(probe.render('planar_pt_depth')), 7)
    probe.wire_output(mat, node.outputs['Is Valid'])
    target.hide_render = True
    probe.near(probe.sample(probe.render('planar_pt_hidden')), 0)
    target.hide_render = False
    eevee.use_performance_profiler = True
    probe.near(probe.sample(probe.render('planar_pt_restored')), 1)
    assert 'Planar.Capture:' in eevee.performance_profiler_latest_frame

    # A disconnected reader must not add a full-screen capture to the traced camera.
    mat.node_tree.links.remove(node.outputs['Is Valid'].links[0])
    probe.near(probe.sample(probe.render('planar_pt_unused')), 1)
    assert 'Planar.Capture:' not in eevee.performance_profiler_latest_frame

    # Only the NPR branch requests a capture now.
    tree = bpy.data.node_groups.new('Planar NPR Tree', 'ShaderNodeTree')
    reader = tree.nodes.new('ShaderNodePlanarProbe')
    output = tree.nodes.new('ShaderNodeNPR_Output')
    tree.links.new(reader.outputs['Color'], output.inputs['Color'])
    mat.node_tree.nodes['Material Output'].nprtree = tree
    probe.near(probe.sample(probe.render('planar_pt_npr'), 0.25, 0.25), probe.COLORS[0])


if __name__ == '__main__':
    if bpy.context.scene.eevee.is_hardware_raytracing_supported:
        check()
        print('PT_PLANAR_OK', flush=True)
    else:
        print('Skipping PT planar probe test without hardware ray tracing')
