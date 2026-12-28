# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""A diffuse receiver must see the lighting branch of a ray-dependent world."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pathtracing_surface as surface


def check_world_groups(scene, tree, directory):
    # NPR worlds can use a different background for camera and glossy rays. The selected
    # group output and its instance inputs must survive nesting and edits, including black.
    group = bpy.data.node_groups.new('Two backgrounds', 'ShaderNodeTree')
    group.interface.new_socket(name='Light', in_out='INPUT', socket_type='NodeSocketColor')
    group.interface.new_socket(name='Preview', in_out='OUTPUT', socket_type='NodeSocketShader')
    group.interface.new_socket(name='Surface', in_out='OUTPUT', socket_type='NodeSocketShader')
    inputs = group.nodes.new('NodeGroupInput')
    outputs = group.nodes.new('NodeGroupOutput')
    diffuse = group.nodes.new('ShaderNodeBackground')
    camera = group.nodes.new('ShaderNodeBackground')
    diffuse.inputs['Strength'].default_value = camera.inputs['Strength'].default_value = 1
    camera.inputs['Color'].default_value = (0, 0, 1, 1)
    group.links.new(inputs.outputs['Light'], diffuse.inputs['Color'])
    path = group.nodes.new('ShaderNodeLightPath')
    add = group.nodes.new('ShaderNodeMath')
    add.operation = 'ADD'
    group.links.new(path.outputs['Is Camera Ray'], add.inputs[0])
    group.links.new(path.outputs['Is Glossy Ray'], add.inputs[1])
    mix = group.nodes.new('ShaderNodeMixShader')
    group.links.new(add.outputs[0], mix.inputs[0])
    group.links.new(diffuse.outputs[0], mix.inputs[1])
    group.links.new(camera.outputs[0], mix.inputs[2])
    group.links.new(camera.outputs[0], outputs.inputs['Preview'])
    group.links.new(mix.outputs[0], outputs.inputs['Surface'])

    def check_output(label, instance, output, lighting, expected):
        instance.inputs['Light'].default_value = (*lighting, 1)
        tree.links.new(instance.outputs[output], tree.nodes['World Output'].inputs['Surface'])
        rgb = surface.render(scene, directory / f'{label}.exr', 8)
        receiver = rgb[32:64, 32:64].mean(axis=(0, 1))
        background = rgb[4:16, 4:16].mean(axis=(0, 1))
        print('PT_WORLD_GROUP', label, receiver, background, flush=True)
        np.testing.assert_allclose(receiver, expected, atol=.005, rtol=.05)
        np.testing.assert_allclose(background, [0, 0, 1], atol=.03)

    instance = tree.nodes.new('ShaderNodeGroup')
    instance.node_tree = group
    check_output('group', instance, 'Surface', [1, 0, 0], [1, 0, 0])
    check_output('alternate', instance, 'Preview', [1, 0, 0], [0, 0, 1])
    check_output('black', instance, 'Surface', [0, 0, 0], [0, 0, 0])

    wrapper = bpy.data.node_groups.new('Nested world', 'ShaderNodeTree')
    wrapper.interface.new_socket(name='Light', in_out='INPUT', socket_type='NodeSocketColor')
    wrapper.interface.new_socket(name='Surface', in_out='OUTPUT', socket_type='NodeSocketShader')
    child = wrapper.nodes.new('ShaderNodeGroup')
    child.node_tree = group
    wrapper.links.new(wrapper.nodes.new('NodeGroupInput').outputs[0], child.inputs['Light'])
    wrapper.links.new(child.outputs['Surface'], wrapper.nodes.new('NodeGroupOutput').inputs[0])
    nested = tree.nodes.new('ShaderNodeGroup')
    nested.node_tree = wrapper
    dim = [.019, .020, .027]
    check_output('nested', nested, 'Surface', dim, dim)
    check_output('nested_edit', nested, 'Surface', [0, 2, 0], [0, 2, 0])


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = surface.SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_diffuse = True
    eevee.pathtracing_use_specular = False
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 8
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    panel, _ = surface.plane('Receiver', 0, 2)
    tree = panel.active_material.node_tree
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (1, 1, 1, 1)
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])

    scene.world = bpy.data.worlds.new('Two backgrounds')
    tree = scene.world.node_tree
    first = tree.nodes['Background']
    second = tree.nodes.new('ShaderNodeBackground')
    first.inputs['Color'].default_value = (1, 0, 0, 1)
    second.inputs['Color'].default_value = (0, 0, 1, 1)
    first.inputs['Strength'].default_value = second.inputs['Strength'].default_value = 1
    mix = tree.nodes.new('ShaderNodeMixShader')
    tree.links.new(first.outputs[0], mix.inputs[1])
    tree.links.new(second.outputs[0], mix.inputs[2])
    tree.links.new(mix.outputs[0], tree.nodes['World Output'].inputs['Surface'])
    path = tree.nodes.new('ShaderNodeLightPath')
    add = tree.nodes.new('ShaderNodeMath')
    add.operation = 'ADD'
    tree.links.new(path.outputs['Is Camera Ray'], add.inputs[0])
    tree.links.new(path.outputs['Is Glossy Ray'], add.inputs[1])

    cases = {'camera': path.outputs['Is Camera Ray'],
             'camera_glossy': add.outputs[0],
             'diffuse': path.outputs['Is Diffuse Ray']}
    results = {}
    backgrounds = {}
    for label, factor in cases.items():
        tree.links.new(factor, mix.inputs[0])
        rgb = surface.render(scene, directory / f'{label}.exr', 8)
        results[label] = rgb[32:64, 32:64].mean(axis=(0, 1))
        backgrounds[label] = rgb[4:16, 4:16].mean(axis=(0, 1))
        print('PT_WORLD_LIGHT_PATH', label, results[label], backgrounds[label], flush=True)

    # Force a GPU world capture and keep the camera/glossy branch blue.
    tree.links.new(add.outputs[0], mix.inputs[0])
    combine = tree.nodes.new('ShaderNodeCombineXYZ')
    combine.inputs['X'].default_value = 1
    tree.links.new(combine.outputs[0], first.inputs['Color'])
    rgb = surface.render(scene, directory / 'captured.exr', 8)
    captured = rgb[32:64, 32:64].mean(axis=(0, 1))
    captured_background = rgb[4:16, 4:16].mean(axis=(0, 1))
    print('PT_WORLD_CAPTURE', captured, captured_background, flush=True)

    # A linear ramp driven by |Z| gives a white Lambert receiver 2/3 of its peak.
    # Averaging the two color stops instead would incorrectly return 1/2.
    coords = tree.nodes.new('ShaderNodeTexCoord')
    split = tree.nodes.new('ShaderNodeSeparateXYZ')
    absolute = tree.nodes.new('ShaderNodeMath')
    absolute.operation = 'ABSOLUTE'
    ramp = tree.nodes.new('ShaderNodeValToRGB')
    ramp.color_ramp.elements[1].color = (1, 0, 0, 1)
    tree.links.new(coords.outputs['Generated'], split.inputs[0])
    tree.links.new(split.outputs['Z'], absolute.inputs[0])
    tree.links.new(absolute.outputs[0], ramp.inputs[0])
    tree.links.new(ramp.outputs['Color'], first.inputs['Color'])
    tree.links.new(first.outputs[0], tree.nodes['World Output'].inputs['Surface'])
    rgb = surface.render(scene, directory / 'ramp.exr', 8)
    directional = rgb[32:64, 32:64].mean(axis=(0, 1))
    print('PT_WORLD_DIRECTIONAL_RAMP', directional, flush=True)

    np.testing.assert_allclose(results['camera'], [1, 0, 0], atol=0.05)
    np.testing.assert_allclose(results['camera_glossy'], results['camera'], atol=0.03)
    np.testing.assert_allclose(results['diffuse'], [0, 0, 1], atol=0.05)
    for label in cases:
        expected = [1, 0, 0] if label == 'diffuse' else [0, 0, 1]
        np.testing.assert_allclose(backgrounds[label], expected, atol=0.03)
    np.testing.assert_allclose(captured, [1, 0, 0], atol=0.05)
    np.testing.assert_allclose(captured_background, [0, 0, 1], atol=0.03)
    np.testing.assert_allclose(directional, [2 / 3, 0, 0], atol=0.04)
    check_world_groups(scene, tree, directory)
    tree.links.new(first.outputs[0], tree.nodes['World Output'].inputs['Surface'])
    restored = surface.render(scene, directory / 'restored.exr', 8)
    np.testing.assert_allclose(restored[32:64, 32:64].mean(axis=(0, 1)), directional, atol=.03)
    print('PT_WORLD_LIGHT_PATH_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory))
