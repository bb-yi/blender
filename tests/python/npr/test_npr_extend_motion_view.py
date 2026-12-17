# SPDX-License-Identifier: GPL-2.0-or-later
"""Live temporal reprojection test. Off-screen draws disable interactive TAA."""
import sys
import time
import traceback
from pathlib import Path

import bpy
import gpu
import numpy as np
import OpenImageIO as oiio
from bpy_extras.view3d_utils import location_3d_to_region_2d as screen

sys.path.insert(0, str(Path(__file__).parent))
from npr_extend_motion_utils import build, root, unit


def quit_test():
    bpy.ops.wm.quit_blender()


def start():
    window = bpy.context.window_manager.windows[0]
    area = next(a for a in window.screen.areas if a.type == 'VIEW_3D')
    region = next(r for r in area.regions if r.type == 'WINDOW')
    space = area.spaces.active
    context = dict(window=window, area=area, region=region)
    with bpy.context.temp_override(**context):
        scene, camera, extension, reference = build()
        scene.eevee.use_taa_reprojection = False
        space.overlay.show_overlays = False
        space.show_gizmo = False
        space.show_region_toolbar = space.show_region_ui = False
        space.use_local_camera = True
        space.camera = camera
        space.shading.type = 'RENDERED'
        space.shading.use_scene_world_render = space.shading.use_scene_lights_render = True
        view = space.region_3d
        view.view_perspective = 'CAMERA'
        view.view_camera_zoom = 0
        view.view_camera_offset = (0, 0)

    def redraw(count=1):
        area.tag_redraw()
        with bpy.context.temp_override(**context):
            bpy.ops.wm.redraw_timer(type='DRAW_WIN_SWAP', iterations=count)

    def measure():
        path = str(root / 'viewport.png')
        with bpy.context.temp_override(**context):
            if bpy.ops.screen.screenshot_area(filepath=path, use_drawn_frame=True) != {'FINISHED'}:
                return None
        image = oiio.ImageInput.open(path)
        try:
            pixels = image.read_image(format=oiio.FLOAT)[::-1, :, :3]
        finally:
            image.close()
        assert pixels.shape[:2] == (region.height, region.width)
        rows = []
        for obj in (extension, reference):
            u, v = screen(region, view, obj.location)
            x, y = int(round(u)), int(round(v))
            rows.append(pixels[y-6:y+6, x-64:x+64].mean(0))
        return np.array(rows)

    def pixels_per_unit():
        return screen(region, view, (1, 0, 0)).x - screen(region, view, (0, 0, 0)).x

    deadline = time.monotonic() + 120

    def evaluate():
        try:
            assert time.monotonic() < deadline, 'No stable rendered viewport'
            redraw(2)
            camera.data.lens *= unit / pixels_per_unit()
            bpy.context.view_layer.update()
            redraw(4)
            assert abs(pixels_per_unit() - unit) < .02
            frame = measure()
            if frame is None or frame[:, 64, 1].min() < .9 or frame[:, 102, 0].min() < .9:
                return .2
            print('VIEW', gpu.platform.backend_type_get(), region.width, region.height, flush=True)
            for case in ('object', 'camera'):
                for mode in (False, True):
                    scene.eevee.use_taa_reprojection = mode
                    for obj in (extension, reference, camera):
                        obj.location.x = 0
                    bpy.context.view_layer.update()
                    redraw(10)
                    series = []
                    for j in range(16):
                        dx = (j + 1) * 3 / unit
                        if case == 'camera':
                            camera.location.x = -dx
                        else:
                            extension.location.x = reference.location.x = dx
                        bpy.context.view_layer.update()
                        redraw()
                        frame = measure()
                        assert frame is not None and frame[:, 64, 1].min() > .9
                        series.append(frame)
                    rows = np.array(series)
                    np.save(root / (case + str(mode) + '.npy'), rows)
                    # Track both outer edges; the inner material boundary is not geometry.
                    band = np.r_[16:24, 104:112]
                    error = float(abs(rows[2:, 0, band, 0] - rows[2:, 1, band, 0]).mean())
                    print('TAA', case, mode, error, flush=True)
                    assert error < (.045 if mode else .01), (case, mode, error)
            print('DONE', flush=True)
        except Exception:
            traceback.print_exc()
        bpy.app.timers.register(quit_test, first_interval=.2)

    bpy.app.timers.register(evaluate, first_interval=.7)


bpy.context.preferences.view.show_splash = False
try:
    start()
except Exception:
    traceback.print_exc()
    bpy.app.timers.register(quit_test, first_interval=.2)
