# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Decals shade the underlying receiver before its NPR tree reads the lit surface."""

from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import make_plane, pixel, render, setup_scene


def rgb(passes, name='Combined', u=0.5):
    return np.array(pixel(passes, name, 'RGB', u=u))


def main(directory):
    scene = setup_scene()
    bpy.context.view_layer.use_pass_diffuse_color = True
    bpy.context.view_layer.use_pass_emit = True
    bpy.ops.object.light_add(type='SUN', rotation=(0.3, 0.1, 0))
    bpy.context.object.data.energy = 2
    receiver = bpy.data.materials.new('Receiver')
    receiver.node_tree.nodes['Principled BSDF'].inputs['Base Color'].default_value = (0, 0, 1, 1)
    ground = make_plane('Receiver', receiver, 0, 6)
    paint = bpy.data.materials.new('Paint')
    bsdf = paint.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (1, 0, 0, 1)
    bsdf.inputs['Roughness'].default_value = 0.25
    normal = paint.node_tree.nodes.new('ShaderNodeCombineXYZ')
    normal.inputs['X'].default_value = 0.6
    normal.inputs['Z'].default_value = 0.8
    paint.node_tree.links.new(normal.outputs[0], bsdf.inputs['Normal'])
    bsdf.inputs['Emission Color'].default_value = (0.2, 0.1, 0, 1)
    bsdf.inputs['Emission Strength'].default_value = 1
    decal = bpy.data.objects.new('Decal', None)
    scene.collection.objects.link(decal)
    decal.empty_display_type = 'DECAL'
    decal.decal_size = (2, 2, 1)
    decal.decal_material = paint
    reference = render(scene, directory, 'surface')
    assert rgb(reference, 'Diffuse Color')[0] > 0.85
    assert rgb(reference, 'Emission')[0] > 0.15
    assert pixel(reference, 'Normal', 'XYZ')[0] > 0.5

    tree = bpy.data.node_groups.new('Receiver NPR', 'ShaderNodeTree')
    source = tree.nodes.new('ShaderNodeNPR_Input')
    target = tree.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    tree.links.new(source.outputs['Combined Color'], target)
    output = receiver.node_tree.nodes['Material Output']
    output.nprtree = tree
    identity = render(scene, directory, 'identity')
    for name, channels in [('Combined', 'RGB'), ('Diffuse Color', 'RGB'), ('Emission', 'RGB'),
                           ('Normal', 'XYZ'), ('Depth', 'Z')]:
        np.testing.assert_allclose(pixel(identity, name, channels), pixel(reference, name, channels),
                                   atol=0.005, err_msg=name)

    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    tree.links.new(source.outputs['Combined Color'], sample.inputs['Image'])
    scale = tree.nodes.new('ShaderNodeVectorMath')
    scale.operation = 'SCALE'
    scale.inputs['Scale'].default_value = 0.5
    tree.links.new(sample.outputs['Color'], scale.inputs[0])
    tree.links.new(scale.outputs[0], target)
    graded = render(scene, directory, 'grade')
    for u in (0.5, 0.1):
        np.testing.assert_allclose(rgb(graded, u=u), rgb(reference, u=u) * 0.5, atol=0.005)

    tree.links.new(source.outputs['Diffuse Color'], target)
    expected = rgb(reference, 'Diffuse Color')
    background = rgb(reference, 'Diffuse Color', 0.1)
    np.testing.assert_allclose(rgb(render(scene, directory, 'diffuse')), expected, atol=0.005)
    receiver.decal_receive_diffuse = False
    np.testing.assert_allclose(rgb(render(scene, directory, 'masked')), background, atol=0.005)
    receiver.decal_receive_diffuse = True
    ground.receives_decals = False
    np.testing.assert_allclose(rgb(render(scene, directory, 'disabled')), background, atol=0.005)
    ground.receives_decals = True
    decal.decal_mode = 'MESH'
    decal.decal_source = make_plane('Source', paint, 0, 2)
    decal.decal_source.hide_render = True
    for projection in ('ORTHOGRAPHIC', 'SCREEN'):
        decal.decal_mesh_projection = projection
        np.testing.assert_allclose(rgb(render(scene, directory, projection)), expected, atol=0.005)
    tree.links.new(source.outputs['Emission'], target)
    np.testing.assert_allclose(rgb(render(scene, directory, 'emission')),
                               rgb(reference, 'Emission'), atol=0.005)
    tree.links.new(source.outputs['Normal'], target)
    np.testing.assert_allclose(rgb(render(scene, directory, 'normal')),
                               pixel(reference, 'Normal', 'XYZ'), atol=0.01)
    # The local pass must also work when the user has not requested any auxiliary passes.
    bpy.context.view_layer.use_pass_normal = False
    bpy.context.view_layer.use_pass_diffuse_color = False
    bpy.context.view_layer.use_pass_emit = False
    capture = tree.nodes.new('ShaderNodeNPR_CaptureImage')
    # Force a local image pass instead of folding the capture into geometry shading.
    capture.resolution = 'HALF'
    tree.links.new(sample.outputs['Color'], capture.inputs['Color'])
    extend = tree.nodes.new('ShaderNodeNPR_ImageExtend')
    tree.links.new(capture.outputs['Image'], extend.inputs['Image'])
    tree.links.new(extend.outputs['Image'], target)
    for name in ('Combined Color', 'Diffuse Color', 'Emission', 'Normal'):
        tree.links.new(source.outputs[name], sample.inputs['Image'])
        pass_name = 'Combined' if name == 'Combined Color' else name
        expected = pixel(reference, pass_name, 'XYZ' if name == 'Normal' else 'RGB')
        np.testing.assert_allclose(rgb(render(scene, directory, 'capture-' + pass_name)),
                                   expected, atol=0.01, err_msg='capture ' + name)
    output.nprtree = None
    np.testing.assert_allclose(rgb(render(scene, directory, 'detached')), rgb(reference), atol=0.01)

    # Roughness modifies the receiver's specular lighting before the NPR postpass.
    paint.node_tree.nodes.remove(normal)
    decal.decal_mode = 'PROJECT'
    receiver.node_tree.nodes['Principled BSDF'].inputs['Roughness'].default_value = 0.85
    tree.links.new(source.outputs['Specular Direct'], target)
    output.nprtree = tree
    glossy = rgb(render(scene, directory, 'glossy'))
    receiver.decal_receive_roughness = False
    rough = rgb(render(scene, directory, 'rough'))
    assert np.max(np.abs(glossy - rough)) > 0.01, (glossy, rough)
    receiver.decal_receive_roughness = True
    np.testing.assert_allclose(rgb(render(scene, directory, 'restored')), glossy, atol=0.005)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder))
    print('DECAL_NPR_RECEIVER_OK', gpu.platform.backend_type_get(), flush=True)
