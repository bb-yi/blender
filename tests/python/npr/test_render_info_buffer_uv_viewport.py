# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare absolute UV and current-pixel reads in the native Eevee camera view."""

import os
from pathlib import Path
import sys
import time
import traceback

import bpy
import gpu
import numpy as np
from bpy_extras.view3d_utils import location_3d_to_region_2d

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_render_info_buffer_uv import COLORS, OUT, refraction_scene


def viewport_test():
    assert not bpy.app.background
    bpy.context.preferences.view.show_splash = False
    bpy.context.preferences.use_preferences_save = False
    bpy.context.preferences.filepaths.use_auto_save_temporary_files = False
    window = bpy.context.window
    area = next(area for area in window.screen.areas if area.type == 'VIEW_3D')
    region = next(region for region in area.regions if region.type == 'WINDOW')
    with bpy.context.temp_override(window=window, area=area, region=region):
        scene, tree, source, output, info, sample = refraction_scene(reset=False)
    space = area.spaces.active
    space.use_local_camera = True
    space.camera = scene.camera
    space.overlay.show_overlays = False
    space.show_gizmo = False
    space.show_region_toolbar = space.show_region_ui = False
    rv3d = space.region_3d
    with bpy.context.temp_override(window=window, area=area, region=region):
        space.shading.type = 'RENDERED'
        space.shading.use_scene_world_render = space.shading.use_scene_lights_render = True
        if rv3d.view_perspective != 'CAMERA':
            bpy.ops.view3d.view_camera()
    rv3d.view_camera_zoom = -8

    # The legacy run deliberately uses the old wiring as the negative control.
    legacy = '--legacy-frag-coord' in sys.argv
    uv = info.outputs['Frag Coord' if legacy else 'Buffer UV']
    phases = iter((('initial', 'direct'), ('initial', 'uv'), ('initial', 'coordinates'),
                   ('zoom_offset', 'direct'), ('zoom_offset', 'uv'), ('zoom_offset', 'coordinates'),
                   ('resized', 'direct'), ('resized', 'uv'), ('resized', 'coordinates'),
                   ('half_resolution', 'direct'), ('half_resolution', 'uv')))
    layout, mode = next(phases)
    direct = None
    bounds = {}
    extents = {}
    frames = 0
    deadline = time.monotonic() + 150
    previous = None
    waiting = True

    def on_draw():
        nonlocal frames
        if bpy.context.area == area and bpy.context.region.type == 'WINDOW':
            frames += 1

    def capture(region):
        path = str(OUT / 'viewport.png')
        with bpy.context.temp_override(window=window, area=area, region=region):
            result = bpy.ops.screen.screenshot_area(filepath=path, use_drawn_frame=True)
        if result != {'FINISHED'}:
            return None
        image = bpy.data.images.load(path, check_existing=False)
        try:
            width, height = image.size
            assert (width, height) == (region.width, region.height), (width, height)
            return np.array(image.pixels[:], dtype=np.float32).reshape(height, width, 4)[..., :3]
        finally:
            bpy.data.images.remove(image)

    def tick():
        nonlocal frames, layout, mode, direct, previous, waiting
        try:
            assert time.monotonic() < deadline, (layout, mode, frames)
            area.tag_redraw()
            if frames < (24 if layout == 'half_resolution' else 8):
                return .1
            region = next(region for region in area.regions if region.type == 'WINDOW')
            pixels = capture(region)
            if pixels is None:
                return .1
            if previous is None or not np.array_equal(pixels, previous):
                previous = pixels
                return .1

            lower = np.array(location_3d_to_region_2d(region, rv3d, (-1, -2 / 3, 0)))
            upper = np.array(location_3d_to_region_2d(region, rv3d, (1, 2 / 3, 0)))
            assert np.all(upper > lower), (lower, upper)
            extent = np.array((region.width, region.height))
            if mode == 'direct':
                for index, camera_uv in enumerate(((.25, .25), (.75, .25), (.25, .75), (.75, .75))):
                    x, y = (lower + (upper - lower) * camera_uv).astype(int)
                    # PNG stores display values. Dominant channels identify all four tiles.
                    if not np.array_equal(np.argsort(pixels[y, x]), np.argsort(COLORS[index])):
                        if waiting:
                            print('BUFFER_UV_WAIT', layout, index, (x, y), pixels[y, x].tolist(),
                                  space.shading.type, rv3d.view_perspective, flush=True)
                            waiting = False
                        return .1
                direct = pixels
                bounds[layout] = np.concatenate((lower / extent, upper / extent))
                extents[layout] = extent.tolist()
                print('BUFFER_UV_CAMERA', layout, extents[layout], bounds[layout].tolist(), flush=True)
            elif mode == 'uv':
                error = np.abs(pixels - direct)
                changed = int(np.count_nonzero(np.max(error, axis=-1) > .02))
                print('BUFFER_UV_VIEWPORT_PIXELS', layout, float(error.max()), changed, flush=True)
                if legacy:
                    assert changed > 100, (layout, changed)
                else:
                    assert error.max() <= 1 / 255, (layout, changed, error.max())
            else:
                # Read Frag Coord at a camera-relative XY that differs from the region-relative XY.
                x, y = (lower + (upper - lower) * (.31, .63)).astype(int)
                display = pixels[y, x]
                linear = np.where(display <= .04045, display / 12.92, ((display + .055) / 1.055) ** 2.4)
                expected = (np.array((x, y)) + .5 - lower) / (upper - lower)
                np.testing.assert_allclose(linear[:2], expected, rtol=0, atol=.015)
                assert 0 < linear[2] <= 1, linear
                print('FRAG_COORD_CAMERA_PIXELS', layout, linear.tolist(), expected.tolist(), flush=True)

            old_layout = layout
            next_phase = next(phases, None)
            if next_phase is None:
                assert np.max(np.abs(bounds['zoom_offset'] - bounds['initial'])) > .08, bounds
                assert extents['resized'] != extents['zoom_offset'], extents
                bpy.types.SpaceView3D.draw_handler_remove(handler, 'WINDOW')
                print('RENDER_INFO_BUFFER_UV_VIEWPORT_PASS', gpu.platform.backend_type_get(),
                      'legacy' if legacy else 'buffer_uv', flush=True)
                bpy.ops.wm.quit_blender()
                return None
            layout, mode = next_phase
            if layout != old_layout:
                if layout == 'zoom_offset':
                    rv3d.view_camera_zoom = 11
                    rv3d.view_camera_offset = (.11, -.08)
                elif layout == 'resized':
                    existing = {other.as_pointer() for other in window.screen.areas}
                    space.shading.type = 'SOLID'
                    with bpy.context.temp_override(window=window, area=area, region=region):
                        assert bpy.ops.screen.area_split(direction='VERTICAL', factor=.77) == {'FINISHED'}
                    other = next(other for other in window.screen.areas if other.as_pointer() not in existing)
                    other.type = 'TEXT_EDITOR'
                    space.shading.type = 'RENDERED'
                elif layout == 'half_resolution':
                    scene.render.preview_pixel_size = '2'
            if mode == 'direct':
                tree.links.new(source, output)
            elif mode == 'uv':
                sample.offset_type = 'UV'
                tree.links.new(uv, sample.inputs['Offset'])
                tree.links.new(sample.outputs['Color'], output)
            else:
                tree.links.new(info.outputs['Frag Coord'], output)
            frames = 0
            previous = None
            waiting = True
            return .1
        except Exception:
            traceback.print_exc()
            sys.stderr.flush()
            os._exit(1)

    handler = bpy.types.SpaceView3D.draw_handler_add(on_draw, (), 'WINDOW', 'POST_PIXEL')
    bpy.app.timers.register(tick, first_interval=.1)


viewport_test()
