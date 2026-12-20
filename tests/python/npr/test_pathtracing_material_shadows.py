# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify PT visibility from a cold material compile and after changing caster visibility."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask
from filter_graph_test_utils import new_filter_graph


def run(directory):
    scene = fixture(96, mode='PCF', quality=8)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.ray_tracing_options.use_hardware_shadows = False
    blocker = bpy.data.objects['Blocker']
    receiver = bpy.data.objects['Receiver'].active_material
    for method in ('DITHERED', 'BLENDED'):
        receiver.surface_render_method = method
        for casts in (True, False, True):
            blocker.visible_shadow = casts
            pixels, _ = render_mask(scene, directory / 'shadow.exr')
            lit, occluded = pixels[48, 24, :3], pixels[48, 72, :3]
            print('PT_VISIBILITY', method, casts, lit, occluded, flush=True)
            np.testing.assert_allclose(lit, [1, 1, 1], atol=0.01)
            # Combined visibility, self visibility and cast visibility are separate sockets.
            np.testing.assert_allclose(occluded, [0, 1, 0] if casts else [1, 1, 1], atol=0.01)
    print('PT_MATERIAL_SHADOWS_OK', flush=True)


def check_direct(directory, kind):
    scene = fixture(96, mode='NATIVE_BSDF', kind=kind)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_diffuse = False
    eevee.pathtracing_use_specular = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    light = bpy.data.objects['TestLight0']
    receiver = bpy.data.objects['Receiver']
    blocker = bpy.data.objects['Blocker']
    # Camera-transparent shell with an explicitly opaque transport material.
    tree = blocker.active_material.node_tree
    opaque = tree.nodes.new('ShaderNodeBsdfDiffuse')
    output = next(node for node in tree.nodes if node.type == 'OUTPUT_MATERIAL')
    tree.links.new(opaque.outputs[0], output.inputs['Ray Surface'])

    def check(label, expected):
        pixels, _ = render_mask(scene, directory / 'direct.exr')
        lit = pixels[48, 24, :3]
        shadow = pixels[48, 72, :3]
        print('PT_DIRECT', kind, label, lit, shadow, flush=True)
        assert lit.min() > 0.05, lit
        np.testing.assert_allclose(shadow / lit, expected, atol=0.05)

    blockers = bpy.data.collections.new('PT shadow linking')
    blockers.objects.link(blocker)
    light.light_linking.blocker_collection = blockers
    check('included', 0)
    blockers.objects.link(receiver)
    blockers.objects.unlink(blocker)
    check('excluded', 1)
    light.light_linking.blocker_collection = None
    check('unlinked', 0)
    blocker.visible_shadow = False
    check('hidden', 1)
    blocker.visible_shadow = True
    transparent = tree.nodes.new('ShaderNodeBsdfTransparent')
    transparent.inputs['Color'].default_value = (1, 0.5, 0.25, 1)
    tree.links.new(transparent.outputs[0], output.inputs['Ray Surface'])
    check('colored transmission', [1, 0.5, 0.25])
    print('PT_DIRECT_SHADOWS_OK', kind, flush=True)

    graph = new_filter_graph(scene)
    source = graph.nodes.new('EeveeFilterGraphNodeSceneColor')
    target = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
    target.execution_stage = 'BEFORE_COMPOSITE'
    target.is_active_output = True
    graph.links.new(source.outputs['Shadow'], target.inputs['Image'])

    def check_shadow(expected):
        pixels, _ = render_mask(scene, directory / 'visibility.exr')
        values = pixels[48, [24, 72], 0]
        print('PT_FILTER_SHADOW', kind, values, flush=True)
        np.testing.assert_allclose(values, [1, expected], atol=0.025)

    check_shadow((1 + 0.5 + 0.25) / 3)
    tree.links.new(opaque.outputs[0], output.inputs['Ray Surface'])
    check_shadow(0)
    blocker.visible_shadow = False
    check_shadow(1)
    print('PT_FILTER_SHADOW_OK', kind, flush=True)


with tempfile.TemporaryDirectory() as temp:
    run(Path(temp))
    for kind in ('SUN', 'POINT'):
        check_direct(Path(temp), kind)
