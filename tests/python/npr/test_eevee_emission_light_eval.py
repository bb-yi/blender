# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Only an entirely unlit deferred layer without shadow output may omit light evaluation."""

import re
import sys
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, scene


def check_light_eval():
    s, material, emission = scene()
    s.world = bpy.data.worlds.new('Studio')
    s.world.color = (0, 0, 0)
    s.render.use_compositing = False
    e = s.eevee
    e.use_raytracing = False
    e.use_fast_gi = False
    e.clamp_surface_direct = e.clamp_surface_indirect = 0.0
    e.use_performance_profiler = True
    e.use_performance_profiler_stage_list = True
    tree = material.node_tree
    output = next(n for n in tree.nodes if n.type == 'OUTPUT_MATERIAL')
    emission.inputs['Color'].default_value = (0.5, 0.25, 0.125, 1.0)
    lit = tree.nodes.new('ShaderNodeBsdfPrincipled')
    for i, (surface, shadow) in enumerate(((emission, False), (lit, False),
                                           (emission, True), (emission, False))):
        tree.links.new(surface.outputs[0], output.inputs['Surface'])
        bpy.context.view_layer.use_pass_shadow = shadow
        s.render.filepath = str(OUT / f"light-{i}.exr")
        bpy.ops.render.render(write_still=True)
        report = e.performance_profiler_render_report
        row = re.search(r'- Deferred\.EvalLight\s+[\d.]+ ms \((\d+) call', report)
        assert row, report
        assert (int(row[1]) > 0) == (surface == lit or shadow), (i, row[0])
        if surface == emission:
            image = bpy.data.images.load(s.render.filepath, check_existing=False)
            try:
                pixels = np.array(image.pixels[:]).reshape(48, 64, 4)
                target = np.broadcast_to([0.5, 0.25, 0.125, 1.0], pixels.shape)
                np.testing.assert_allclose(pixels, target, atol=0.0005)
            finally:
                bpy.data.images.remove(image)


if __name__ == "__main__":
    gpu.init()
    check_light_eval()
    print("EEVEE_EMISSION_LIGHT_EVAL_OK")
