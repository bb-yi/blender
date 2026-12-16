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
from types import SimpleNamespace

import bpy
import gpu
import numpy as np
from bl_ui import node_add_menu, node_add_menu_shader

sys.path.insert(0, str(Path(__file__).parent))
from test_npr_graph_render import scene_setup, kernel, make_graph


def verify(report):
    material = scene_setup()
    scene = bpy.context.scene
    scene.eevee.taa_samples = 1
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_taa_reprojection = False
    bpy.context.view_layer.update()
    report['camera'] = [list(row) for row in scene.camera.matrix_world]
    report['objects'] = [ob.name for ob in scene.objects]
    graph, start, end = make_graph(material)
    node = graph.nodes.new('NPRGraphNodePass')
    node.node_tree = kernel()
    graph.links.new(start.outputs[0], node.inputs['Image'])
    graph.links.new(node.outputs[0], end.inputs[0])
    graph.nodes.active = node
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
            node.inputs['Offset'].default_value = offset
            for attempt in range(120):
                bpy.context.view_layer.update()
                projection = scene.camera.calc_matrix_camera(
                    bpy.context.evaluated_depsgraph_get(), x=64, y=64)
                target.draw_view3d(scene, bpy.context.view_layer, space, bpy.context.region,
                                   scene.camera.matrix_world.inverted(), projection,
                                   do_color_management=False, draw_background=True)
                pixels = np.array(target.texture_color.read()).reshape(64, 64, 4)[:, :, 0]
                expected = np.zeros_like(pixels)
                expected[32, 32] = .5
                for sign in [-1, 1]:
                    expected[32 + offset[1]*sign, 32 + offset[0]*sign] += .25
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
    area.ui_type = 'NPRGraphNodeTree'
    editor = area.spaces.active
    for action, expected in [(None, graph), (False, node.node_tree), (True, graph)]:
        if action is not None:
            region = next(r for r in area.regions if r.type == 'WINDOW')
            with bpy.context.temp_override(window=bpy.context.window_manager.windows[0],
                                           area=area, region=region):
                assert bpy.context.space_data == editor
                assert bpy.ops.node.group_edit(exit=action) == {'FINISHED'}
        bpy.ops.wm.redraw_timer(type='DRAW_WIN_SWAP', iterations=2)
        assert editor.edit_tree == expected, (editor.tree_type, editor.edit_tree, expected)
    report['navigation'] = True
    for item in graph.nodes:
        item.select = item == node
    graph.nodes.active = node
    region = next(r for r in area.regions if r.type == 'WINDOW')
    with bpy.context.temp_override(window=bpy.context.window_manager.windows[0],
                                   area=area, region=region):
        assert bpy.ops.node.group_make() == {'FINISHED'}
        assert editor.edit_tree != graph
        assert editor.edit_tree.bl_idname == graph.bl_idname
        assert bpy.ops.node.group_edit(exit=True) == {'FINISHED'}
        assert editor.edit_tree == graph
        group = next(n for n in graph.nodes if n.bl_idname == 'NPRGraphNodeGroup')
        assert group.inputs[0].is_linked and group.outputs[0].is_linked
        assert bpy.ops.node.group_ungroup() == {'FINISHED'}
        assert any(n.bl_idname == 'NPRGraphNodePass' for n in graph.nodes)
        report['grouping'] = True
        assert bpy.ops.node.add_empty_group() == {'FINISHED'}
        group = graph.nodes.active
        assert group.bl_idname == 'NPRGraphNodeGroup' and group.node_tree.bl_idname == graph.bl_idname
        graph.nodes.active = next(n for n in graph.nodes if n.bl_idname == 'NPRGraphNodePass')
        assert bpy.ops.node.group_edit(exit=False) == {'FINISHED'}
        entries = []

        def operator(*args, **kwargs):
            props = SimpleNamespace()
            entries.append(props)
            return props

        menu = SimpleNamespace(bl_label='Input', layout=SimpleNamespace(operator=operator, separator=lambda: None),
                               node_operator=node_add_menu.AddNodeMenu.node_operator,
                               node_operator_with_outputs=node_add_menu.AddNodeMenu.node_operator_with_outputs,
                               draw_menu=lambda *args: None, draw_assets_for_catalog=lambda *args: None)
        node_add_menu_shader.NODE_MT_shader_node_input_base.draw(menu, bpy.context)
        types = [entry.type for entry in entries]
        for kind in ('ShaderNodeNPR_PassInput', 'ShaderNodeNPR_RegionInfo', 'ShaderNodeUVMap'):
            assert types.count(kind) == 1, (kind, types)
            assert bpy.ops.node.add_node(type=kind) == {'FINISHED'}
            assert editor.edit_tree.nodes.active.bl_idname == kind
        assert bpy.ops.node.group_edit(exit=True) == {'FINISHED'}
    report['add_menu'] = True
    assert bpy.ops.ed.undo_push(message='Before graph conversion') == {'FINISHED'}
    graph_name = graph.name
    assert bpy.ops.node.npr_graph_new() == {'FINISHED'}
    assert material.node_tree.nodes['Material Output'].nprtree != graph
    assert bpy.ops.ed.undo_push(message='New graph') == {'FINISHED'}
    assert bpy.ops.ed.undo() == {'FINISHED'}
    restored = bpy.context.object.active_material.node_tree.nodes['Material Output'].nprtree
    assert restored.name == graph_name and any(n.bl_idname == 'NPRGraphNodeGroup' for n in restored.nodes)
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
        print('NPR_GRAPH_VIEWPORT_OK', report['backend'], flush=True)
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
