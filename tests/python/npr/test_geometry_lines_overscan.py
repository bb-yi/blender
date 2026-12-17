# SPDX-License-Identifier: GPL-2.0-or-later
"""Check Geometry Lines with overscan in background renders and native viewports."""

import json
import os
from pathlib import Path
import sys
import time
import traceback

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
from test_geometry_lines import mesh_object, render, reset, set_value, setup_lines
from test_geometry_lines_pre_fx import stage_pixels


def centroid(weights):
    y, x = np.indices(weights.shape)
    mass = weights.sum()
    assert mass > 0
    return np.array([(x * weights).sum(), (y * weights).sum()]) / mass


def fixture():
    scene = reset()
    scene.render.resolution_x, scene.render.resolution_y = 257, 161
    scene.camera.data.shift_x = .06
    scene.camera.data.shift_y = -.04
    quad = mesh_object(
        'Off-center quad', [(0.4, .1, 0), (1.4, .1, 0), (1.4, .95, 0), (0.4, .95, 0)],
        faces=[(0, 1, 2, 3)],
    )
    emission = next(node for node in quad.data.materials[0].node_tree.nodes if node.type == 'EMISSION')
    emission.inputs['Color'].default_value = (.08, .35, .8, 1)
    _, _, _, _, output = setup_lines([quad], ('outline',), color=(1, 0, 0, 1), width=4)
    return scene, output


def test_render(directory):
    scene, output = fixture()
    bpy.context.view_layer.use_pass_pre_fx = True
    results = {}
    for camera_type in ('ORTHO', 'PERSP'):
        scene.camera.data.type = camera_type
        for border in (False, True):
            scene.render.use_border = scene.render.use_crop_to_border = border
            scene.render.border_min_x, scene.render.border_max_x = .24, .93
            scene.render.border_min_y, scene.render.border_max_y = .15, .94
            label = f'{camera_type.lower()}_{"border" if border else "full"}'
            scene.eevee.use_overscan = False
            reference, reference_line = render(directory, label + '_reference')
            scene.eevee.use_overscan = True
            scene.eevee.overscan_size = 20
            overscan, overscan_line = render(directory, label + '_overscan')
            surface_shift = centroid(overscan[..., 1]) - centroid(reference[..., 1])
            line_shift = centroid(overscan_line[..., 3]) - centroid(reference_line[..., 3])
            width_ratio = float(overscan_line[..., 3].sum() / reference_line[..., 3].sum())
            results[label] = dict(surface_shift=surface_shift.tolist(), line_shift=line_shift.tolist(),
                                  coverage_ratio=width_ratio)
            print('GEOMETRY_LINES_OVERSCAN_PIXELS', json.dumps(results[label]), flush=True)
            assert np.linalg.norm(surface_shift) < 1.0, results
            assert np.linalg.norm(line_shift) < 1.0, results
            assert .95 < width_ratio < 1.05, results
            added_red = np.maximum(overscan[..., 0] - overscan[..., 1], 0)
            np.testing.assert_allclose(centroid(added_red), centroid(overscan_line[..., 3]), atol=.5)
            pre_fx = stage_pixels(directory / (label + '_overscan.exr'))
            pre_fx_red = np.maximum(pre_fx[..., 0] - pre_fx[..., 1], 0)
            np.testing.assert_allclose(centroid(pre_fx_red), centroid(overscan_line[..., 3]), atol=1)

    # Stage consumers work in the padded render buffer, while the pass is cropped to Film.
    set_value(output, 'composite', False)
    graph = bpy.data.node_groups.new('Geometry Line Overscan', 'EeveeFilterGraphNodeTree')
    scene.eevee.filter_graph = graph
    source = graph.nodes.new('EeveeFilterGraphNodeSceneColor')
    stage = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
    stage.execution_stage = 'BEFORE_POSTFX'
    stage.is_active_output = True
    graph.links.new(source.outputs['Geometry Line Image'], stage.inputs['Image'])
    filtered, raw = render(directory, 'overscan_filter')
    np.testing.assert_allclose(raw, overscan_line, atol=.002)
    np.testing.assert_allclose(filtered, raw, atol=.006)
    print('GEOMETRY_LINES_OVERSCAN_OK', json.dumps(results), flush=True)


def test_viewport(directory):
    import gpu

    scene, output = fixture()
    bpy.context.preferences.view.show_splash = False
    bpy.context.preferences.use_preferences_save = False
    window = bpy.context.window_manager.windows[0]
    area = next(area for area in window.screen.areas if area.type == 'VIEW_3D')
    region = next(region for region in area.regions if region.type == 'WINDOW')
    space = area.spaces.active
    space.overlay.show_overlays = False
    space.show_gizmo = False
    scene.camera.data.passepartout_alpha = 1
    with bpy.context.temp_override(window=window, area=area, region=region):
        space.shading.type = 'RENDERED'
        if space.region_3d.view_perspective != 'CAMERA':
            bpy.ops.view3d.view_camera()

    cases = iter((mode, scale, overscan) for mode in ('FULL', 'FAST')
                 for scale in ('1', '2') for overscan in (False, True))
    case = None
    frames = 0
    reference = None
    previous = None
    deadline = time.monotonic() + 150

    def on_draw():
        nonlocal frames
        if bpy.context.area == area and bpy.context.region == region:
            frames += 1

    def tick():
        nonlocal case, frames, reference, previous
        try:
            assert time.monotonic() < deadline, (case, frames)
            area.tag_redraw()
            if frames < 8:
                return .1
            mode, scale, overscan = case
            path = str(directory / f'viewport_{mode}_{scale}_{overscan}.png')
            with bpy.context.temp_override(window=window, area=area, region=region):
                if bpy.ops.screen.screenshot_area(filepath=path, use_drawn_frame=True) != {'FINISHED'}:
                    return .1
            screenshot = bpy.data.images.load(path, check_existing=False)
            try:
                width, height = screenshot.size
                pixels = np.array(screenshot.pixels[:], dtype=np.float32).reshape(height, width, 4)
            finally:
                bpy.data.images.remove(screenshot)
            ink = np.maximum(pixels[..., 0] - pixels[..., 2] - .15, 0)
            surface = np.maximum(pixels[..., 2] - pixels[..., 0] - .15, 0)
            if not ink.any() or not surface.any() or previous is None or not np.array_equal(pixels, previous):
                previous = pixels
                return .1
            measurements = np.array([centroid(ink), centroid(surface)])
            if overscan:
                displacement = measurements - reference
                print('GEOMETRY_LINES_OVERSCAN_VIEWPORT_PIXELS', case, displacement.tolist(), flush=True)
                np.testing.assert_allclose(displacement, 0, atol=1.5)
            else:
                reference = measurements
            if advance():
                return .1
            bpy.types.SpaceView3D.draw_handler_remove(handler, 'WINDOW')
            print('GEOMETRY_LINES_OVERSCAN_VIEWPORT_OK', gpu.platform.backend_type_get(), flush=True)
            bpy.ops.wm.quit_blender()
            return None
        except Exception:
            traceback.print_exc()
            sys.stderr.flush()
            os._exit(1)

    def advance():
        nonlocal case, frames, previous
        case = next(cases, None)
        if case is None:
            return False
        output.mode, scene.render.preview_pixel_size, scene.eevee.use_overscan = case
        scene.eevee.overscan_size = 20
        frames = 0
        previous = None
        return True

    handler = bpy.types.SpaceView3D.draw_handler_add(on_draw, (), 'WINDOW', 'POST_PIXEL')
    advance()
    bpy.app.timers.register(tick, first_interval=.1)


if __name__ == '__main__':
    directory = Path(os.environ['BLENDER_TEST_OUTPUT_DIR'])
    directory.mkdir(parents=True, exist_ok=True)
    if bpy.app.background:
        test_render(directory)
    else:
        test_viewport(directory)
