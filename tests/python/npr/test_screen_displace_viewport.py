# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Run in a factory startup UI process. Exercise the rendered viewport and the final camera."""

from pathlib import Path
import sys
import traceback

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_outline_viewport_resolution import image
from test_outline_performance import build_scene, exr_pixels, outline_channels
from test_screen_displace import OUT, connect, translated


def final_passes(label):
    path = OUT / (label + '.exr')
    bpy.context.scene.render.filepath = str(path)
    bpy.ops.render.render(write_still=True)
    pixels, names = exr_pixels(path)
    rgba = [i for i, name in enumerate(names) if '.Combined.' in name]
    assert len(rgba) == 4, names
    outline = outline_channels(pixels, names) if bpy.context.scene.eevee.use_outline else None
    return pixels[::-1, :, rgba], outline


def run():
    try:
        size = (256, 144)
        s, control = build_scene(2, size, plane_only=True, reset=False)
        surface = control.id_data
        tree = bpy.data.node_groups.new('Viewport displacement', 'ShaderNodeTree')
        source = tree.nodes.new('ShaderNodeNPR_Input').outputs['Combined Color']
        output = tree.nodes.new('ShaderNodeNPR_Output').inputs['Color']
        tree.links.new(source, output)
        surface.nodes['Material Output'].nprtree = tree
        original, outline = final_passes('outline_before')
        assert outline[..., 3].max() > .5
        node = connect(tree, source, output)
        shifted, after = final_passes('outline_after')
        assert np.array_equal(outline, after) and not np.array_equal(original, shifted)
        s.eevee.use_outline = False
        node.inputs['Scale'].default_value = 0
        base, _ = final_passes('final_zero')
        node.inputs['Scale'].default_value = 1
        final, _ = final_passes('final_shift')
        translated(final, base, 8, 0)
        viewport = image(s, size, draw_background=False)
        np.save(OUT / 'viewport.npy', viewport)
        translated(viewport, final, 0, 0)
        node.inputs['Scale'].default_value = -1
        translated(image(s, size, draw_background=False), base, -8, 0)
        node.inputs['Scale'].default_value = 0
        translated(image(s, size, draw_background=False), base, 0, 0)
        print('NPR_SCREEN_DISPLACE_VIEWPORT_OK', gpu.platform.backend_type_get(), flush=True)
    except Exception:
        traceback.print_exc()
        print('VIEWPORT_FAILED', flush=True)
    finally:
        bpy.app.timers.register(quit_after_test, first_interval=.1)


def quit_after_test():
    bpy.ops.wm.quit_blender()


if __name__ == '__main__':
    bpy.context.preferences.view.show_splash = False
    bpy.app.timers.register(run, first_interval=.3)
