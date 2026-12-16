# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""A projected surface must match the same BSDF tree applied to a mesh."""

from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import setup_scene, make_plane, render, pixel

scene = setup_scene()
bpy.context.view_layer.use_pass_emit = True
bpy.context.view_layer.use_pass_diffuse_color = True
bpy.ops.object.light_add(type='SUN', rotation=(0.2, 0.1, 0))
bpy.context.object.data.energy = 2
base = bpy.data.materials.new('Base')
base.node_tree.nodes['Principled BSDF'].inputs['Base Color'].default_value = (0, 0, 1, 1)
plane = make_plane('Ground', base, 0, 6)
paint = bpy.data.materials.new('Surface')
nodes = paint.node_tree.nodes
link = paint.node_tree.links.new
out = nodes.get('Material Output').inputs['Surface']
diffuse = nodes.new('ShaderNodeBsdfDiffuse')
diffuse.inputs['Color'].default_value = (1, 0.15, 0, 1)
glossy = nodes.new('ShaderNodeBsdfAnisotropic')
glossy.inputs['Roughness'].default_value = 0.35
mix = nodes.new('ShaderNodeMixShader')
mix.inputs[0].default_value = 0.3
link(diffuse.outputs[0], mix.inputs[1])
link(glossy.outputs[0], mix.inputs[2])
link(mix.outputs[0], out)
decal = bpy.data.objects.new('Projector', None)
scene.collection.objects.link(decal)
decal.empty_display_type = 'DECAL'
decal.decal_size = (3, 3, 1)
decal.decal_material = paint


def compare(label):
    plane.data.materials[0] = paint
    decal.hide_render = True
    reference = render(scene, directory, label + '-mesh')
    plane.data.materials[0] = base
    decal.hide_render = False
    projected = render(scene, directory, label + '-decal')
    for name, channels in [('Combined', 'RGB'), ('Emission', 'RGB'), ('Normal', 'XYZ')]:
        np.testing.assert_allclose(pixel(projected, name, channels), pixel(reference, name, channels),
                                   atol=0.012, rtol=0.025, err_msg=label + ' ' + name)
    return projected


with tempfile.TemporaryDirectory() as folder:
    directory = Path(folder)
    compare('mixed')
    emission = nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (1, 0.25, 0, 1)
    emission.inputs['Strength'].default_value = 8
    add = nodes.new('ShaderNodeAddShader')
    link(mix.outputs[0], add.inputs[0])
    link(emission.outputs[0], add.inputs[1])
    link(add.outputs[0], out)
    compare('addition')
    mask = nodes.new('ShaderNodeMixShader')
    mask.inputs[0].default_value = 0.5
    link(nodes.new('ShaderNodeBsdfTransparent').outputs[0], mask.inputs[1])
    link(add.outputs[0], mask.inputs[2])
    link(mask.outputs[0], out)
    decal.decal_opacity = 0.5
    quarter = render(scene, directory, 'quarter')
    np.testing.assert_allclose(pixel(quarter, 'Emission', 'RGB'), (2, 0.5, 0), atol=0.01)

    receiver = base.node_tree.nodes['Principled BSDF']
    receiver.inputs['Emission Color'].default_value = (0, 0, 1, 1)
    receiver.inputs['Emission Strength'].default_value = 4
    paint.decal_settings.add_emission = True
    decal.decal_override_emission = True
    decal.decal_settings.add_emission = True
    decal.decal_settings.emission = 0.5
    summed = render(scene, directory, 'sum')
    np.testing.assert_allclose(pixel(summed, 'Emission', 'RGB'), (1, 0.25, 4), atol=0.01)
    decal.decal_override_emission = False
    inherited = render(scene, directory, 'inherited')
    np.testing.assert_allclose(pixel(inherited, 'Emission', 'RGB'), (2, 0.5, 4), atol=0.01)
    paint.decal_settings.add_emission = False
    replaced = render(scene, directory, 'replace')
    np.testing.assert_allclose(pixel(replaced, 'Emission', 'RGB'), (2, 0.5, 3), atol=0.01)

# Emission overrides must not change the sampling of competing reflection lobes.
scene = setup_scene()
scene.eevee.taa_render_samples = 8
bpy.context.view_layer.use_pass_glossy_direct = True
bpy.ops.object.light_add(type='SUN', rotation=(0.12, 0.17, 0.2))
bpy.context.object.data.energy = 3
ground = bpy.data.materials.new('Ground')
projected = bpy.data.materials.new('Projected')
for material, roughness in ((ground, 0.12), (projected, 0.86)):
    shader = material.node_tree.nodes['Principled BSDF']
    shader.inputs['Roughness'].default_value = roughness
    shader.inputs['Metallic'].default_value = 0.85
make_plane('Surface', ground, 0, 6)
bpy.ops.object.empty_add(type='DECAL')
decal = bpy.context.object
decal.decal_size = (6, 6, 1)
decal.decal_material = projected
decal.decal_opacity = 0.5
with tempfile.TemporaryDirectory() as folder:
    directory = Path(folder)
    reference = render(scene, directory, 'reference')['Glossy Direct']['R']
    assert np.max(reference) > 0.01
    decal.decal_override_emission = True
    decal.decal_settings.write_emission = False
    changed = render(scene, directory, 'emission-only')['Glossy Direct']['R']
    np.testing.assert_allclose(changed, reference, atol=0.001)

print('Decal surface passed', gpu.platform.backend_type_get())
