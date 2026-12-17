# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise live changes to local images in a factory-startup, windowed Blender process."""

import json
import os
from pathlib import Path
import re
import sys
import time
import traceback


import bpy
import gpu
import numpy as np


sys.path.insert(0, str(Path(__file__).parent))
from npr_capture_utils import scene_setup, capture_tree


def verify(report):
    material = scene_setup()
    scene = bpy.context.scene
    scene.eevee.taa_samples = 1
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_taa_reprojection = False
    bpy.context.view_layer.update()
    report['camera'] = [list(row) for row in scene.camera.matrix_world]
    report['objects'] = [ob.name for ob in scene.objects]
    tree = capture_tree(material)
    new, link = tree.nodes.new, tree.links.new
    source = new('ShaderNodeNPR_Input')
    first = new('ShaderNodeNPR_ImageSample')
    link(source.outputs[0], first.inputs[0])
    capture = new('ShaderNodeNPR_CaptureImage')
    link(first.outputs[0], capture.inputs[0])
    sample = new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'PIXEL'
    link(capture.outputs[0], sample.inputs[0])
    node = new('ShaderNodeCombineXYZ')
    link(node.outputs[0], sample.inputs[1])
    link(sample.outputs[0], tree.nodes['NPR Output'].inputs[0])
    space = bpy.context.space_data
    space.shading.type = 'RENDERED'
    space.shading.use_scene_world_render = True
    space.overlay.show_overlays = False
    space.show_gizmo = False
    space.region_3d.view_perspective = 'CAMERA'

    target = gpu.types.GPUOffScreen(64, 64, format='RGBA16F')
    try:
        report['pass_misses'] = []
        for offset in [(1, 0, 0), (0, 1, 0), (0, 0, 0), (2, 0, 0), (0, 3, 0), (1, 0, 0)]:
            for i in range(3):
                node.inputs[i].default_value = offset[i]
            for attempt in range(120):
                bpy.context.view_layer.update()
                projection = scene.camera.calc_matrix_camera(
                    bpy.context.evaluated_depsgraph_get(), x=64, y=64)
                target.draw_view3d(scene, bpy.context.view_layer, space, bpy.context.region,
                                   scene.camera.matrix_world.inverted(), projection,
                                   do_color_management=False, draw_background=True)
                pixels = np.array(target.texture_color.read()).reshape(64, 64, 4)[:, :, 0]
                expected = np.zeros_like(pixels)
                expected[32 - offset[1], 32 - offset[0]] = 1
                error = float(np.max(np.abs(pixels - expected)))
                if error < .005:
                    break
                time.sleep(.02)
            else:
                raise AssertionError((offset, error, pixels.min(), pixels.max(), pixels[31:34, 31:34]))
            report['pixels'].append([offset, error])
            text = scene.eevee.performance_profiler_viewport_report
            match = re.search(r'pass_misses=([0-9]+)', text)
            assert match, text[:200]
            report['pass_misses'].append(int(match[1]))
        assert not any(report['pass_misses'][1:]), report['pass_misses']
    finally:
        target.free()
    area = next(a for a in bpy.context.screen.areas if a.type == 'PROPERTIES')
    area.type = 'NODE_EDITOR'
    area.ui_type = 'ShaderNodeTree'
    editor = area.spaces.active
    editor.shader_type = 'NPR'
    bpy.ops.wm.redraw_timer(type='DRAW_WIN_SWAP', iterations=2)
    assert editor.edit_tree == tree, (editor.edit_tree, tree)
    for item in tree.nodes:
        item.select = item == capture
    tree.nodes.active = capture
    region = next(r for r in area.regions if r.type == 'WINDOW')
    with bpy.context.temp_override(window=bpy.context.window_manager.windows[0],
                                   area=area, region=region):
        assert bpy.ops.node.group_make() == {'FINISHED'}
        assert editor.edit_tree != tree
        assert bpy.ops.node.group_edit(exit=True) == {'FINISHED'}
        group = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeGroup')
        assert group.inputs[0].is_linked and group.outputs[0].is_linked
        assert bpy.ops.node.group_ungroup() == {'FINISHED'}
        assert any(n.bl_idname == 'ShaderNodeNPR_CaptureImage' for n in tree.nodes)
        report['grouping'] = True
        assert bpy.ops.ed.undo_push(message='Before capture') == {'FINISHED'}
        assert bpy.ops.node.add_node(type='ShaderNodeNPR_CaptureImage') == {'FINISHED'}
        assert bpy.ops.ed.undo_push(message='Add capture') == {'FINISHED'}
        assert bpy.ops.ed.undo() == {'FINISHED'}
    restored = bpy.context.object.active_material.node_tree.nodes['Material Output'].nprtree
    assert sum(n.bl_idname == 'ShaderNodeNPR_CaptureImage' for n in restored.nodes) == 1
    report['undo'] = True


def run():
    report = dict(passed=False, pixels=[])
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
        print('NPR_CAPTURE_VIEWPORT_OK', report['backend'], flush=True)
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
