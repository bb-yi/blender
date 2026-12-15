# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise live changes to local images in a factory-startup, windowed Blender process."""

import json
import os
from pathlib import Path
import sys
import time
import traceback

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
from test_npr_group_render import clear_scene, configure_scene, make_camera
from test_npr_local_coverage import plane


def verify(report):
    scene = bpy.context.scene
    clear_scene()
    scene.world = bpy.data.worlds.new('Black background')
    configure_scene()
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    scene.render.resolution_x, scene.render.resolution_y = 128, 96
    make_camera()
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 8
    obj, tree = plane('Viewport', 1.5, 0, (0.8, 0.2, 0.4, 1))
    extend = tree.nodes['Image Extend']
    shader = tree.nodes.new('ShaderNodeNPR_ImagePass')
    shader.domain = 'EXTENSION'
    material = bpy.data.materials.new('Local contour')
    material.eevee_domain = 'FILTER'
    shader.material = material
    ft = material.node_tree
    ft.nodes.clear()
    info = ft.nodes.new('ShaderNodeNPR_PassInfo')
    out = ft.nodes.new('ShaderNodeOutputFilter')
    ft.links.new(info.outputs['Color'], out.inputs['Color'])
    out.inputs['Alpha'].default_value = 0.5
    tree.links.new(extend.outputs[0], shader.inputs[0])
    tree.links.new(shader.outputs[0], tree.nodes['NPR Output'].inputs['Passes'])
    space = bpy.context.space_data
    space.shading.type = 'RENDERED'
    space.shading.use_scene_world_render = True
    space.overlay.show_overlays = False
    space.show_gizmo = False
    space.region_3d.view_perspective = 'CAMERA'

    def draw(target):
        bpy.context.view_layer.update()
        projection = scene.camera.calc_matrix_camera(
            bpy.context.evaluated_depsgraph_get(), x=target.width, y=target.height)
        target.draw_view3d(scene, bpy.context.view_layer, space, bpy.context.region,
                           scene.camera.matrix_world.inverted(), projection,
                           do_color_management=False, draw_background=True)

    target = gpu.types.GPUOffScreen(128, 96, format='RGBA16F')
    try:
        for radius, alpha, x, expected in [(6, .5, 107, .4), (2, .5, 107, 0), (6, .25, 107, .2),
                                            (6, .75, 107, .6), (6, .75, 110, 0)]:
            extend.radius = radius
            out.inputs['Alpha'].default_value = alpha
            for attempt in range(150):
                draw(target)
                pixels = np.array(target.texture_color.read()).reshape(96, 128, 4)
                actual = pixels[48, x, 0]
                if abs(pixels[48, 88, 0] - .8) < .02 and abs(actual - expected) < .02:
                    break
                time.sleep(.02)
            else:
                raise AssertionError((radius, alpha, x, actual, expected, pixels[48, 88]))
            report['pixels'].append([radius, alpha, x, float(actual)])
    finally:
        target.free()

    if not os.getenv('BLENDER_NPR_LOCAL_BENCH'):
        return
    # End-to-end draw plus one synchronous pixel readback. Includes viewport setup and CPU time.
    for size in [(1920, 1080), (2560, 1440), (3840, 2160)]:
        target = gpu.types.GPUOffScreen(*size, format='RGBA16F')
        try:
            for radius in (0, 4, 8, 16, 32):
                extend.radius = radius
                shader.mute = radius == 0
                samples = []
                for i in range(35):
                    obj.location.x = 1.5 + (i % 2) * .002
                    start = time.perf_counter()
                    draw(target)
                    with target.bind():
                        gpu.state.active_framebuffer_get().read_color(0, 0, 1, 1, 4, 0, 'FLOAT')
                    if i >= 5:
                        samples.append(1000 * (time.perf_counter() - start))
                report['timings'].append(dict(size=size, radius=radius, median_ms=float(np.median(samples)),
                                              p95_ms=float(np.percentile(samples, 95)), samples_ms=samples))
        finally:
            target.free()


def run():
    report = dict(passed=False, pixels=[], timings=[])
    try:
        gpu.init()
        report['backend'] = gpu.platform.backend_type_get()
        report['renderer'] = gpu.platform.renderer_get()
        window = bpy.context.window_manager.windows[0]
        area = next(a for a in window.screen.areas if a.type == 'VIEW_3D')
        region = next(r for r in area.regions if r.type == 'WINDOW')
        with bpy.context.temp_override(window=window, area=area, region=region):
            verify(report)
        report['passed'] = True
        print('NPR_LOCAL_VIEWPORT_OK', report['backend'], flush=True)
    except Exception:
        report['error'] = traceback.format_exc()
        print(report['error'], flush=True)
    finally:
        folder = Path(os.environ['BLENDER_TEST_OUTPUT_DIR'])
        (folder / 'viewport.json').write_text(json.dumps(report, indent=2), encoding='utf8')
        bpy.app.timers.register(quit_test, first_interval=.1)


def quit_test():
    bpy.ops.wm.quit_blender()


if __name__ == '__main__':
    bpy.context.preferences.view.show_splash = False
    bpy.app.timers.register(run, first_interval=.3)
