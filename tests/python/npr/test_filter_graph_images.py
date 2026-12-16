# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify channel counts, initialization, image references and explicit resizing on the GPU."""

import sys
from pathlib import Path
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import new_filter_graph
from material_compat_test_utils import OUT, bpy, center, near, render, scene

s, _, _ = scene()
graph = new_filter_graph(s)
create = graph.nodes.new('EeveeFilterGraphNodeCreateImage')
create.size_mode = 'FIXED'
create.inputs['Width'].default_value = 31
create.inputs['Height'].default_value = 17
create.inputs['Value'].default_value = (.125, .25, .5, 1)
resize = graph.nodes.new('EeveeFilterGraphNodeResize')
resize.inputs['Width'].default_value = 13
resize.inputs['Height'].default_value = 21
graph.links.new(create.outputs['Image'], resize.inputs['Image'])
stage = graph.nodes.new('EeveeFilterGraphNodeStageOutput')
stage.execution_stage = 'BEFORE_COMPOSITE'
stage.is_active_output = True
graph.links.new(resize.outputs[0], stage.inputs['Image'])
for channels, expected in [('R', [.125, 0, 0]), ('RG', [.125, .25, 0]), ('RGBA', [.125, .25, .5])]:
    for precision in ['16F', '32F']:
        create.format = channels + precision
        near(center(render('create_' + create.format)), expected)
texture = graph.nodes.new('EeveeFilterGraphNodeImageTexture')
graph.links.new(texture.outputs[0], resize.inputs['Image'])
for i, color in enumerate([(.25, .5, .75), (.5, .125, .25)]):
    image = bpy.data.images.new(f'Generated {i}', width=11, height=7, float_buffer=True)
    image.generated_color = (*color, 1)
    texture.image = image
    # Generated color is specified in sRGB. Compare against Blender's scene-linear pixels.
    expected = image.pixels[:3]
    near(expected, [((c + .055) / 1.055) ** 2.4 for c in color])
    near(center(render(f'external_{i}')), expected)

s.eevee.taa_samples = 1
s.eevee.use_taa_reprojection = False
gpu.init()
area = next(a for a in bpy.context.screen.areas if a.type == 'VIEW_3D')
region = next(r for r in area.regions if r.type == 'WINDOW')
space = area.spaces.active
space.shading.type = 'RENDERED'
space.overlay.show_overlays = False
viewport = gpu.types.GPUOffScreen(128, 96, format='RGBA16F')
try:
    for color in [(.125, .25, .75, 1), (.5, .75, .25, 1)]:
        image.pixels[:] = list(color) * 77
        image.update()
        bpy.context.view_layer.update()
        depsgraph = bpy.context.evaluated_depsgraph_get()
        projection = s.camera.calc_matrix_camera(depsgraph, x=128, y=96)
        viewport.draw_view3d(s, bpy.context.view_layer, space, region,
                             s.camera.matrix_world.inverted(), projection,
                             do_color_management=False, draw_background=True)
        pixels = np.array(viewport.texture_color.read()).reshape(96, 128, 4)
        near(center(pixels), color[:3])
finally:
    viewport.free()
path = OUT / 'source.exr'
image.save_render(str(path), scene=s)
external = bpy.data.images.load(str(path))
texture.image = external
near(center(render('file')), color[:3])
image.pixels[:] = [.75, .125, .25, 1] * 77
image.update()
image.save_render(str(path), scene=s)
external.reload()
near(center(render('reload')), [.75, .125, .25])
external.pack()
bpy.ops.wm.save_as_mainfile(filepath=str(OUT / 'packed.blend'))
bpy.ops.wm.open_mainfile(filepath=str(OUT / 'packed.blend'))
near(center(render('packed')), [.75, .125, .25])
print('FILTER_GRAPH_IMAGES_OK', flush=True)
