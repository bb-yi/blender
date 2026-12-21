# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check reflected unlit layers against E + T * background, including off-camera back faces."""

from pathlib import Path
import os
import sys

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pathtracing_surface as surface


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
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_max_bounces = 3
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    _, mirror = surface.plane('Mirror', 0, 20)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Roughness'].default_value = 0
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)

    card, _ = surface.plane('Off-camera card', 7, 20)
    card.rotation_euler.x = np.pi
    tree = card.active_material.node_tree
    tree.nodes.clear()
    group = tree.nodes.new('ShaderNodeGroup')
    group.node_tree = bpy.data.node_groups.new('Pre-shaded color', 'ShaderNodeTree')
    group.node_tree.interface.new_socket(name='Result', in_out='OUTPUT', socket_type='NodeSocketColor')
    group.node_tree.nodes.new('NodeGroupOutput').inputs[0].default_value = (0.9, 0.03, 0.07, 1)
    tree.links.new(group.outputs[0], tree.nodes.new('ShaderNodeOutputMaterial').inputs['Surface'])

    layer, _ = surface.plane('Overlay', 6, 20)
    layer.active_material.surface_render_method = 'BLENDED'
    tree = layer.active_material.node_tree
    tree.nodes.clear()
    trans = tree.nodes.new('ShaderNodeBsdfTransparent')
    light = tree.nodes.new('ShaderNodeEmission')
    light.inputs[0].default_value = (0, 0.5, 0, 1)
    output = tree.nodes.new('ShaderNodeOutputMaterial')
    add = tree.nodes.new('ShaderNodeAddShader')
    tree.links.new(trans.outputs[0], add.inputs[0])
    tree.links.new(light.outputs[0], add.inputs[1])
    mix = tree.nodes.new('ShaderNodeMixShader')
    tree.links.new(trans.outputs[0], mix.inputs[1])
    tree.links.new(light.outputs[0], mix.inputs[2])
    mix.inputs[0].default_value = 0.4
    geometry = tree.nodes.new('ShaderNodeNewGeometry')

    def compare(name, node, expected):
        layer.hide_render = node is None
        if node:
            tree.links.new(node.outputs[0], output.inputs['Surface'])
        rgb = surface.render(scene, directory / f'{name}-{psr}.exr', 8)[20:-20, 20:-20]
        print('PT_LAYER', name, psr, rgb.mean((0, 1)), flush=True)
        np.testing.assert_allclose(rgb.mean((0, 1)), expected, atol=0.006)
        assert rgb.std((0, 1)).max() < 0.02

    for psr in (True, False):
        eevee.pathtracing_use_psr = psr
        layer.rotation_euler.x = np.pi
        compare('group', None, (0.9, 0.03, 0.07))
        compare('add', add, (0.9, 0.53, 0.07))
        compare('mix', mix, (0.54, 0.218, 0.042))
        link = tree.links.new(geometry.outputs['Backfacing'], mix.inputs[0])
        compare('front', mix, (0.9, 0.03, 0.07))
        layer.rotation_euler.x = 0
        compare('back', mix, (0, 0.5, 0))
        tree.links.remove(link)

    # One draw range can represent several instances of the same off-camera card. Their
    # object attributes must still be evaluated and addressed independently by reflected hits.
    layer.hide_render = True
    card.scale = (0.08, 0.08, 1)
    vertices = bpy.data.meshes.new('Two copies')
    vertices.from_pydata([(-1, 0, 0), (1, 0, 0)], [], [])
    parent = bpy.data.objects.new('Instancer', vertices)
    scene.collection.objects.link(parent)
    parent.instance_type = 'VERTS'
    card.parent = parent
    tree = card.active_material.node_tree
    tree.nodes.clear()
    info = tree.nodes.new('ShaderNodeObjectInfo')
    split = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(info.outputs['Location'], split.inputs[0])
    color = tree.nodes.new('ShaderNodeMixRGB')
    color.inputs[1].default_value = (1, 0, 0, 1)
    color.inputs[2].default_value = (0, 1, 0, 1)
    tree.links.new(split.outputs['X'], color.inputs[0])
    tree.links.new(color.outputs[0], tree.nodes.new('ShaderNodeOutputMaterial').inputs['Surface'])
    rgb = surface.render(scene, directory / 'instances.exr', 8)
    left, right = (rgb[40:56, x - 8:x + 8].mean((0, 1)) for x in (24, 72))
    print('PT_LAYER instances', left, right, flush=True)
    np.testing.assert_allclose(left, (1, 0, 0), atol=0.006)
    np.testing.assert_allclose(right, (0, 1, 0), atol=0.006)


if __name__ == '__main__':
    gpu.init()
    if bpy.context.scene.eevee.is_hardware_raytracing_supported:
        check(Path(os.environ['BLENDER_TEST_OUTPUT_DIR']))
        print('PT_REFLECTED_LAYERS_OK', flush=True)
    else:
        print('Skipping PT layer test without hardware ray tracing')
