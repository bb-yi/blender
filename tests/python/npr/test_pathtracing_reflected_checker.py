# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare off-camera material graphs in a planar reflection against their analytic edges."""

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
    size = surface.SIZE = 320
    scene.render.resolution_x = scene.render.resolution_y = size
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
    scene.camera.data.ortho_scale = 4.8
    _, mirror = surface.plane('Mirror', 0, 20)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Roughness'].default_value = 0
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)
    plane, _ = surface.plane('Off-camera material', 6, 2)
    plane.scale = (7.873, 7.873, 7.873)
    plane.rotation_euler.x = np.pi
    tree = plane.active_material.node_tree
    bpy.ops.object.light_add(type='AREA', location=(0, 0, 3), rotation=(np.pi, 0, 0))
    bpy.context.object.data.energy = 450
    bpy.context.object.data.size = 4
    errors = []
    for psr, scale, pattern in ((False, 43.5, 'checker'), (True, 43.5, 'checker'),
                                (True, 29.25, 'checker'), (True, 43.5, 'mapped'),
                                (False, 43.5, 'stripes'), (True, 43.5, 'stripes')):
        eevee.pathtracing_use_psr = psr
        tree.nodes.clear()
        bsdf = tree.nodes.new('ShaderNodeBsdfPrincipled')
        output = tree.nodes.new('ShaderNodeOutputMaterial')
        tree.links.new(bsdf.outputs[0], output.inputs['Surface'])
        if pattern != 'checker':
            coord = tree.nodes.new('ShaderNodeTexCoord')
            mapping = tree.nodes.new('ShaderNodeMapping')
            tree.links.new(coord.outputs['Generated'], mapping.inputs['Vector'])
        if pattern != 'stripes':
            checker = tree.nodes.new('ShaderNodeTexChecker')
            checker.inputs[1].default_value = (1, 0.01, 0, 1)
            checker.inputs[2].default_value = (0.01, 1, 0, 1)
            tree.links.new(checker.outputs['Color'], bsdf.inputs['Base Color'])
            checker.inputs['Scale'].default_value = scale
            if pattern == 'mapped':
                tree.links.new(mapping.outputs['Vector'], checker.inputs['Vector'])
        else:
            xyz = tree.nodes.new('ShaderNodeSeparateXYZ')
            tree.links.new(mapping.outputs['Vector'], xyz.inputs[0])
            previous = xyz.outputs[0]
            for op, value in [('MULTIPLY', scale * np.pi), ('SINE', 0), ('GREATER_THAN', 0)]:
                math_node = tree.nodes.new('ShaderNodeMath')
                math_node.operation = op
                tree.links.new(previous, math_node.inputs[0])
                math_node.inputs[1].default_value = value
                previous = math_node.outputs[0]
            ramp = tree.nodes.new('ShaderNodeValToRGB')
            ramp.color_ramp.elements[0].color = (1, 0, 0, 1)
            ramp.color_ramp.elements[1].color = (0, 1, 0, 1)
            tree.links.new(previous, ramp.inputs[0])
            tree.links.new(ramp.outputs[0], bsdf.inputs['Emission Color'])
            bsdf.inputs['Emission Strength'].default_value = 3
            bsdf.inputs['Base Color'].default_value = (0, 0, 0, 1)
        rgb = surface.render(scene, directory / f'{pattern}-{scale}-{psr}.exr', 12)
        # The checker has a constant Z slice. Measure phase independently of parity.
        axis = ((np.arange(size) + 0.5) / size - 0.5) * scene.camera.data.ortho_scale
        xy = (axis / (2.0 * plane.scale.x) + 0.5) * scale
        parity = np.floor(xy).astype(int) % 2
        ref = parity[None, :] != parity[::-1, None]
        if pattern == 'stripes':
            ref = parity[None, :].astype(bool)
        color = rgb[:, :, 0] - rgb[:, :, 1]
        error = (color > 0) != ref
        if error.mean() > 0.5:
            error = ~error
        distance = abs(xy - np.round(xy)) * (size - 1) / np.ptp(xy)
        if pattern == 'stripes':
            interior = np.broadcast_to(distance[None, :] > 1.1, error.shape)
        else:
            interior = np.minimum(distance[None, :], distance[::-1, None]) > 1.1
        errors.append((error.mean(), error[interior].mean()))
        print('PT_PATTERN', pattern, psr, scale, errors[-1], np.std(color), flush=True)
        assert np.std(color) > 0.08
    for total, interior in errors:
        assert total < 0.025 and interior < 0.003, errors

    # Compare both halves of a procedural step with uniform reference materials. Leave
    # the transition out of the comparison so this only tests the physical channels.
    size = surface.SIZE = scene.render.resolution_x = scene.render.resolution_y = 128
    tree.nodes.clear()
    bsdf = tree.nodes.new('ShaderNodeBsdfPrincipled')
    output = tree.nodes.new('ShaderNodeOutputMaterial')
    tree.links.new(bsdf.outputs[0], output.inputs['Surface'])
    coord = tree.nodes.new('ShaderNodeTexCoord')
    xyz = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(coord.outputs['Generated'], xyz.inputs[0])
    step = tree.nodes.new('ShaderNodeMath')
    step.operation = 'GREATER_THAN'
    step.inputs[1].default_value = 0.5
    tree.links.new(xyz.outputs['X'], step.inputs[0])
    image = bpy.data.images.new('Packed channels', width=64, height=16, float_buffer=True)
    image.pixels[:] = ([1, 0, 1, 1] * 32 + [0, 1, 0, 1] * 32) * 16
    image.update()
    texture = tree.nodes.new('ShaderNodeTexImage')
    texture.image = image
    split = tree.nodes.new('ShaderNodeSeparateColor')
    tree.links.new(texture.outputs['Color'], split.inputs[0])
    for key in ('Roughness', 'Metallic', 'Transmission Weight'):
        bsdf.inputs['Metallic'].default_value = float(key == 'Roughness')
        bsdf.inputs['Roughness'].default_value = 0.35
        for psr in (False, True):
            eevee.pathtracing_use_psr = psr
            link = tree.links.new(step.outputs[0], bsdf.inputs[key])
            actual = surface.render(scene, directory / f'{key}-{psr}.exr', 16)
            tree.links.remove(link)
            link = tree.links.new(split.outputs['Green'], bsdf.inputs[key])
            packed = surface.render(scene, directory / f'packed-{key}-{psr}.exr', 16)
            tree.links.remove(link)
            for value, columns in enumerate((slice(0, size // 2 - 4), slice(size // 2 + 4, size))):
                bsdf.inputs[key].default_value = value
                reference = surface.render(scene, directory / 'reference.exr', 16)
                for mode, result in (('graph', actual), ('packed', packed)):
                    np.testing.assert_allclose(result[:, columns].mean(), reference[:, columns].mean(),
                                               rtol=0.05, atol=0.002, err_msg=f'{mode} {key} {psr} {value}')


if __name__ == '__main__':
    gpu.init()
    if bpy.context.scene.eevee.is_hardware_raytracing_supported:
        check(Path(os.environ['BLENDER_TEST_OUTPUT_DIR']))
        print('PT_REFLECTED_CHECKER_OK')
    else:
        print('Skipping PT checker test without hardware ray tracing')
