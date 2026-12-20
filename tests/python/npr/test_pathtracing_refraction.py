# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Run the full Forward pixel suite with PT and verify lighting on a partial refractor."""

import sys
import unittest
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
import test_npr_forward_refraction as forward


class PathTracingRefractionTest(forward.ForwardRefractionTest):
    def setup_scene(self):
        scene, back = forward.setup_scene()
        eevee = scene.eevee
        eevee.ray_tracing_method = 'PATH_TRACING'
        eevee.pathtracing_use_neeat = False
        eevee.pathtracing_use_sharc = False
        eevee.pathtracing_use_denoise = False
        eevee.pathtracing_res_scale_mode = '100'
        return scene, back

    def test_lit_refractor(self):
        bpy.ops.object.light_add(type='SUN')
        bpy.context.object.data.energy = 2
        bpy.context.object.data.angle = 0
        reference = forward.render('lit_background')
        obj = forward.glass()
        obj.scale.x = .5
        tree = obj.data.materials[0].node_tree
        output = next(n for n in tree.nodes if n.type == 'OUTPUT_MATERIAL')
        tree.links.new(tree.nodes.new('ShaderNodeBsdfDiffuse').outputs[0], output.inputs['Surface'])
        npr = output.nprtree
        back = next(n for n in npr.nodes if n.bl_idname == 'ShaderNodeNPR_Refraction')
        target = next(n for n in npr.nodes if n.bl_idname == 'ShaderNodeNPR_Output')
        direct = npr.nodes.new('ShaderNodeNPR_Input').outputs['Diffuse Direct']
        mix = npr.nodes.new('ShaderNodeMixRGB')
        mix.inputs[0].default_value = .5
        npr.links.new(back.outputs['Combined Color'], mix.inputs[1])
        npr.links.new(direct, mix.inputs[2])
        npr.links.new(mix.outputs[0], target.inputs['Color'])
        actual = forward.render('lit_refractor')
        expected = .5 * (forward.center(reference)[:3] + 2 / np.pi)
        np.testing.assert_allclose(forward.center(actual)[:3], expected, atol=.015, rtol=0)
        np.testing.assert_allclose(actual[:, :24], reference[:, :24], atol=.002, rtol=0)


if __name__ == '__main__':
    gpu.init()
    assert gpu.platform.backend_type_get() == 'VULKAN'
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(PathTracingRefractionTest)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if not result.wasSuccessful():
        raise SystemExit(1)
    print('PT_REFRACTION_OK', result.testsRun, flush=True)
