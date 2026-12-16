# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Change an active NPR material in a rendered View3D and check linear GPU pixels."""

import os
from pathlib import Path
import sys
import time
import traceback

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_screen_displace import fixture
from test_image_sample_linear import warp


def check_viewport():
    scene, plane, tree, source, target = fixture(reset=False)
    scene.render.preview_pixel_size = '1'
    sample, offset = warp(tree, source, target)
    sample.interpolation = 'LINEAR'
    output = target.node
    space = bpy.context.space_data
    space.shading.type = 'RENDERED'
    space.shading.use_scene_world_render = True
    space.overlay.show_overlays = False
    space.show_gizmo = False
    space.region_3d.view_perspective = 'CAMERA'
    offscreen = gpu.types.GPUOffScreen(160, 96, format='RGBA16F')
    try:
        probe_x = None
        for radius, mask, shift, expected in [(0, 1, 0, 0), (16, 1, -8, .8), (2, 1, -8, 0),
                                              (8, .25, -8, .2), (8, .75, -8, .6),
                                              (8, 1, -4.5, .4), (0, 1, -8, 0)]:
            output.screen_margin = radius
            output.inputs[1].default_value = mask
            offset.inputs['X'].default_value = shift
            for _ in range(150):
                bpy.context.view_layer.update()
                projection = scene.camera.calc_matrix_camera(bpy.context.evaluated_depsgraph_get(), x=160, y=96)
                offscreen.draw_view3d(scene, bpy.context.view_layer, space, bpy.context.region,
                                     scene.camera.matrix_world.inverted(), projection,
                                     do_color_management=False, draw_background=True)
                pixels = np.array(offscreen.texture_color.read()).reshape(96, 160, 4)
                if abs(pixels[48, 80, 0] - .8) < .01:
                    # Camera framing varies with the host View3D. Probe five pixels past its edge.
                    if probe_x is None:
                        probe_x = int(np.flatnonzero(pixels[48, :, 0] > .4)[-1]) + 5
                        assert 85 < probe_x < 160
                    if abs(pixels[48, probe_x, 0] - expected) < .01:
                        break
                time.sleep(.02)
            else:
                raise AssertionError((radius, mask, shift, expected, probe_x, pixels[48, 80]))
            print('MARGIN_VIEWPORT', radius, mask, shift, pixels[48, probe_x], flush=True)
    finally:
        offscreen.free()


def run():
    try:
        window = bpy.context.window_manager.windows[0]
        area = next(a for a in window.screen.areas if a.type == 'VIEW_3D')
        region = next(r for r in area.regions if r.type == 'WINDOW')
        with bpy.context.temp_override(window=window, area=area, region=region):
            check_viewport()
        print('NPR_SCREEN_MARGIN_VIEWPORT_OK', gpu.platform.backend_type_get(), flush=True)
    except Exception:
        traceback.print_exc()
        sys.stderr.flush()
        os._exit(1)
    bpy.ops.wm.quit_blender()


if __name__ == '__main__':
    bpy.context.preferences.view.show_splash = False
    bpy.app.timers.register(run, first_interval=.3)
