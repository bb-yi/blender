# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Drag from a uvec2 output and add each operation in a dedicated --enable-event-simulate window."""

import os
import sys
import traceback
from pathlib import Path

import bpy
import gpu

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, glsl


assert bpy.app.use_event_simulate and not bpy.app.background
print('ACTIVE_BACKEND=' + gpu.platform.backend_type_get(), flush=True)
bpy.context.preferences.view.show_splash = False
bpy.context.preferences.view.smooth_view = 0
bpy.context.preferences.view.language = 'en_US'
bpy.context.scene.render.engine = 'BLENDER_EEVEE'
material = bpy.data.materials.new('Link Search')
material.use_nodes = True
bpy.context.object.active_material = material
tree = material.node_tree
tree.nodes.clear()
source = glsl(tree, 'uvec2 data_source() { return uvec2(1, 2); }', 'data_source')
source.hide = True
source.location = (-300, 10)
window = bpy.context.window_manager.windows[0]
area = max(window.screen.areas, key=lambda a: a.width * a.height)
area.type = 'NODE_EDITOR'
area.spaces.active.tree_type = 'ShaderNodeTree'
area.spaces.active.pin = True
area.spaces.active.node_tree = tree
region = next(r for r in area.regions if r.type == 'WINDOW')


def events():
    with bpy.context.temp_override(window=window, area=area, region=region):
        bpy.ops.node.view_all()
    yield 0.3
    # Collapsing a single-output node centers the socket on the header.
    scale = bpy.context.preferences.system.ui_scale
    x, y = region.view2d.view_to_region((source.location.x + source.width) * scale, 0)
    x += region.x
    y += region.y
    target = x + min(180, (region.x + region.width - x) // 2)
    for name in ('Swizzle', 'Append', 'Cast'):
        window.event_simulate(type='MOUSEMOVE', value='NOTHING', x=x, y=y)
        yield 0.1
        window.event_simulate(type='LEFTMOUSE', value='PRESS', x=x, y=y)
        window.event_simulate(type='MOUSEMOVE', value='NOTHING', x=x + 30, y=y)
        yield 0.1
        window.event_simulate(type='MOUSEMOVE', value='NOTHING', x=target, y=y)
        window.event_simulate(type='LEFTMOUSE', value='RELEASE', x=target, y=y)
        yield 0.25
        for key in name.lower():
            window.event_simulate(type=key.upper(), value='PRESS', unicode=key, x=target, y=y)
            window.event_simulate(type=key.upper(), value='RELEASE', x=target, y=y)
        yield 0.2
        window.event_simulate(type='RET', value='PRESS', x=target, y=y)
        window.event_simulate(type='RET', value='RELEASE', x=target, y=y)
        yield 0.25
        window.event_simulate(type='LEFTMOUSE', value='PRESS', x=target, y=y)
        window.event_simulate(type='LEFTMOUSE', value='RELEASE', x=target, y=y)
        yield 0.2
        node = tree.nodes.active
        assert node and node.bl_idname == 'ShaderNode' + name, (name, tree.nodes.keys())
        assert node.input_type == 'UVEC2' and not node.error_message
        link = node.inputs[0].links[0]
        assert link.from_socket == source.outputs[0] and link.is_valid
        if name == 'Swizzle':
            assert node.mask == 'xy'
        elif name == 'Append':
            assert node.input_type_b == 'UINT'
        print('LINK_SEARCH', name, node.input_type, node.outputs[0].bl_idname, flush=True)
        tree.nodes.remove(node)
        yield 0.1


steps = events()


def tick():
    try:
        return next(steps)
    except StopIteration:
        print('SHADER_NUMERIC_LINK_SEARCH_OK', flush=True)
        bpy.ops.wm.quit_blender()
    except Exception:
        traceback.print_exc()
        with bpy.context.temp_override(window=window, area=area, region=region):
            bpy.ops.screen.screenshot(filepath=str(OUT / 'failure.png'))
        sys.stderr.flush()
        os._exit(1)


bpy.app.timers.register(tick, first_interval=0.5)
