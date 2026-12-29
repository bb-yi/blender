# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check GPU material reuse during final rendering, including actual animation pixels."""

import re
import sys
import unittest
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, scene


def counters(s):
    report = s.eevee.performance_profiler_render_report
    row = re.search(r'^\s*-\s+material_hits=.*$', report, re.MULTILINE)
    assert row, report
    return dict((k, int(v)) for k, v in re.findall(r'(\w+)=(\d+)', row.group()))


class MaterialRenderReuse(unittest.TestCase):
    def setUp(self):
        self.s, self.material, self.emission = scene()
        self.s.world = bpy.data.worlds.new("Studio")
        self.s.world.color = (0, 0, 0)
        self.s.eevee.use_performance_profiler = True
        self.s.eevee.use_performance_profiler_stage_list = True
        self.s.eevee.use_shadows = False
        self.s.eevee.use_raytracing = False
        self.s.eevee.use_fast_gi = False
        self.s.render.use_compositing = False

    def test_sequence(self):
        s = self.s
        values = (0.25, 0.5, 0.5, 0.125)
        s.frame_start, s.frame_end = 1, len(values)
        s.render.filepath = str(OUT / 'emission-####')
        strength = self.emission.inputs['Strength']
        self.emission.inputs['Color'].default_value = (1, 1, 1, 1)
        for frame, value in enumerate(values, 1):
            strength.default_value = value
            strength.keyframe_insert(data_path="default_value", frame=frame)

        frames = []

        def frame_written(scene, *_):
            frames.append(counters(scene))

        bpy.app.handlers.render_write.append(frame_written)
        try:
            bpy.ops.render.render(animation=True)
        finally:
            bpy.app.handlers.render_write.remove(frame_written)
        self.assertEqual(len(frames), len(values))
        for frame, value in enumerate(values, 1):
            image = bpy.data.images.load(s.render.frame_path(frame=frame), check_existing=False)
            try:
                pixels = np.array(image.pixels[:]).reshape(48, 64, 4)
                self.assertTrue(np.isfinite(pixels).all())
                np.testing.assert_allclose(pixels[24, 32, :], [value] * 3 + [1], atol=0.0005)
            finally:
                bpy.data.images.remove(image)
        for index, row in enumerate(frames[1:], 1):
            self.assertEqual(row['builds'], 0, frames)
            self.assertEqual(row['pass_misses'], 0, frames)
            self.assertEqual(row['uniform_updates'] > 0, values[index] != values[index - 1], frames)

    def test_shadow_only_flags(self):
        # The camera must reuse the original shader even across different Material IDs.
        first = self.material
        first.use_transparent_shadow = False
        first.use_backface_culling_shadow = False
        bpy.ops.render.render()
        for transparency, culling in ((True, False), (False, True), (True, True)):
            copy = first.copy()
            copy.use_transparent_shadow = transparency
            copy.use_backface_culling_shadow = culling
            bpy.context.object.data.materials[0] = copy
            bpy.ops.render.render()
            row = counters(self.s)
            self.assertEqual(row['pass_misses'], 0, row)
            self.assertGreater(row['pass_hits'], 0, row)


if __name__ == '__main__':
    gpu.init()
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(MaterialRenderReuse)
    if not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful():
        raise AssertionError("Material render reuse failed")
    print("EEVEE_MATERIAL_RENDER_REUSE_OK")
