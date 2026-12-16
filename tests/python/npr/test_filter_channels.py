# SPDX-License-Identifier: GPL-2.0-or-later
"""Missing overrides preserve channels, empty overrides clear them, links replace them."""
from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import new_filter_graph
from material_compat_test_utils import OUT, bpy, scene, render, center, near
from test_filter_graph_aov_output import read_multilayer_exr

s, _, emission = scene()
emission.inputs['Color'].default_value = (.8, .4, .2, 1)
g = new_filter_graph(s)
src = g.nodes.new('EeveeFilterGraphNodeSceneColor')
dst = g.nodes.new('EeveeFilterGraphNodeStageOutput')
dst.execution_stage = 'BEFORE_COMPOSITE'
dst.is_active_output = True
near(center(render('unconnected')), [0, 0, 0])
assert src.outputs.keys()[-3:] == ['Transparent', 'Outline', 'Geometry Line Image']
assert len(dst.inputs) == 2 and dst.inputs[-1].bl_idname == 'NodeSocketVirtual'
overrides = ('Outline', 'Geometry Line Image', 'Diffuse Color', 'Diffuse Light', 'Specular Color',
             'Specular Light', 'Emission', 'Shadow', 'AO', 'Environment', 'Volume Light',
             'Normal Image', 'Position Image', 'Depth Image', 'Vector', 'Transparent')
for name in overrides:
    assert name in src.outputs and name not in dst.inputs, name
    dst.set_channel(name, True)
    assert name in dst.inputs, name
assert len(dst.inputs) == 17 and all(i.type == 'IMAGE' for i in dst.inputs)
for name in overrides:
    dst.set_channel(name, False)
    assert name not in dst.inputs, name
assert dst.inputs[-1].bl_idname == 'NodeSocketVirtual'
g.links.new(src.outputs['Emission'], dst.inputs['Image'])
near(center(render('read_emission')), [.8, .4, .2])
g.links.remove(dst.inputs['Image'].links[0])
constant = g.nodes.new('EeveeFilterGraphNodeCreateImage')
constant.inputs['Value'].default_value = (.25, .5, .75, 1)
dst.set_channel('Emission', True)
g.links.new(constant.outputs[0], dst.inputs['Emission'])
bpy.context.view_layer.use_pass_emit = True
s.compositing_node_group = comp = bpy.data.node_groups.new('Channels', 'CompositorNodeTree')
layers = comp.nodes.new('CompositorNodeRLayers')
file = comp.nodes.new('CompositorNodeOutputFile')
file.directory = str(OUT)
file.file_name = 'channels'
file.format.file_format = 'OPEN_EXR_MULTILAYER'
file.file_output_items.clear()
for key in ('Image', 'Emission'):
    file.file_output_items.new('RGBA', key)
    comp.links.new(layers.outputs[key], file.inputs[key])
bpy.ops.render.render()
passes = read_multilayer_exr(next(OUT.glob('channels*.exr')))
near(center(passes['Image']), [0, 0, 0])
near(center(passes['Emission']), [.25, .5, .75])
s.compositing_node_group = None
dst.execution_stage = 'BEFORE_POSTFX'
final = g.nodes.new(dst.bl_idname)
final.execution_stage = 'BEFORE_COMPOSITE'
final.is_active_output = True
g.links.new(src.outputs['Emission'], final.inputs['Image'])
near(center(render('next_stage')), [.25, .5, .75])
path = str(OUT / 'channels.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
near(center(render('channels_reopen')), [.25, .5, .75])
g = bpy.context.scene.eevee.filter_graph
dst = next(n for n in g.nodes if n.bl_idname == 'EeveeFilterGraphNodeStageOutput'
           and n.execution_stage == 'BEFORE_POSTFX')
g.links.remove(dst.inputs['Emission'].links[0])
path = str(OUT / 'empty.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
g = bpy.context.scene.eevee.filter_graph
dst = next(n for n in g.nodes if n.bl_idname == 'EeveeFilterGraphNodeStageOutput'
           and n.execution_stage == 'BEFORE_POSTFX')
assert 'Emission' in dst.inputs and not dst.inputs['Emission'].is_linked
near(center(render('empty_override')), [0, 0, 0])
dst.set_channel('Emission', False)
near(center(render('removed_override')), [.8, .4, .2])

# A color-to-scalar write must select the correct array layer on both GPU backends.
s, mat, emission = scene()
emission.inputs['Color'].default_value = (.625, .25, .125, 1)
layer = bpy.context.view_layer
layer.use_pass_z = layer.use_pass_normal = layer.use_pass_position = True
layer.use_pass_vector = layer.use_pass_shadow = layer.use_pass_ambient_occlusion = True
layer.use_pass_emit = True
g = new_filter_graph(s)
src = g.nodes.new('EeveeFilterGraphNodeSceneColor')
dst = g.nodes.new('EeveeFilterGraphNodeStageOutput')
g.links.new(src.outputs['Color Image'], dst.inputs['Image'])
dst.execution_stage = 'BEFORE_COMPOSITE'
dst.is_active_output = True
constant = g.nodes.new('EeveeFilterGraphNodeCreateImage')
constant.inputs['Value'].default_value = (.125, .375, .5, .75)
for channel in ('Depth Image', 'Normal Image', 'Position Image', 'Vector', 'Shadow', 'AO'):
    dst.set_channel(channel, True)
    g.links.new(constant.outputs[0], dst.inputs[channel])
s.render.image_settings.media_type = 'MULTI_LAYER_IMAGE'
s.render.image_settings.file_format = 'OPEN_EXR_MULTILAYER'
s.render.filepath = str(OUT / 'data.exr')
bpy.ops.render.render(write_still=True)
data = read_multilayer_exr(OUT / 'data.exr')
near(center(data['ViewLayer.Combined']), [.625, .25, .125])
near(center(data['ViewLayer.Emission']), [.625, .25, .125])
for channel in ('Depth', 'Normal', 'Position', 'Vector', 'Shadow', 'Ambient Occlusion'):
    np.testing.assert_allclose(data['ViewLayer.' + channel][24, 32, 0], .125, atol=.003)

# Reading the outline must not enable the separate pass or change automatic compositing.
s, mat, emission = scene()
bpy.context.object.scale = (.26, .26, 1)
emission.inputs['Color'].default_value = (0, .1, .3, 1)
s.eevee.use_outline = True
control = mat.node_tree.nodes.new('ShaderNodeOutlineControl')
for key, value in {'Line Color': (1, 0, 0, 1), 'Line Width': 3, 'Line Alpha': 1,
                   'ID Edge': True, 'Outline ID': 1}.items():
    control.inputs[key].default_value = value
g = new_filter_graph(s)
src = g.nodes.new('EeveeFilterGraphNodeSceneColor')
dst = g.nodes.new('EeveeFilterGraphNodeStageOutput')
dst.execution_stage = 'BEFORE_POSTFX'
dst.is_active_output = True
assert render('combined_outline')[:, :, 0].max() > .5
g.links.new(src.outputs['Outline'], dst.inputs['Image'])
bpy.context.view_layer.eevee.use_pass_outline = True
raw = render('read_outline')
assert raw[:, :, 0].max() > .5 and center(raw).max() < .01
g.links.remove(dst.inputs['Image'].links[0])
constant = g.nodes.new('EeveeFilterGraphNodeCreateImage')
constant.inputs['Value'].default_value = (.1, .8, .2, 1)
dst.set_channel('Outline', True)
g.links.new(constant.outputs[0], dst.inputs['Outline'])
near(center(render('separate_outline')), [0, 0, 0])
bpy.context.view_layer.eevee.use_pass_outline = False
near(center(render('replace_outline')), [.1, .8, .2])
print('FILTER_CHANNELS_OK', flush=True)
