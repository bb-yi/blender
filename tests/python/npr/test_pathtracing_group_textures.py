# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare a reflected Principled surface with the same shader inside nested groups."""

import json
import os
from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pathtracing_surface as surface


def grouped_shader(tree, levels, values, with_math):
    if levels == 0:
        return tree.nodes.new('ShaderNodeBsdfPrincipled')
    instance = tree.nodes.new('ShaderNodeGroup')
    group = instance.node_tree = bpy.data.node_groups.new('Layer', 'ShaderNodeTree')
    for key in values:
        socket_type = 'NodeSocketColor' if 'Color' in key else 'NodeSocketFloat'
        group.interface.new_socket(name=key, in_out='INPUT', socket_type=socket_type)
    group.interface.new_socket(name='Surface', in_out='OUTPUT', socket_type='NodeSocketShader')
    source = group.nodes.new('NodeGroupInput')
    target = group.nodes.new('NodeGroupOutput')
    shader = grouped_shader(group, levels - 1, values, with_math)
    for key in values:
        if levels == 1 and key == 'Fac':
            continue
        value = source.outputs[key]
        if with_math and levels == 1 and key in ('Base Color', 'Roughness'):
            # A neutral operation must not lose the outer instance's inputs.
            node = group.nodes.new('ShaderNodeGamma' if key == 'Base Color' else 'ShaderNodeMath')
            if key == 'Roughness':
                node.operation = 'MULTIPLY'
            node.inputs[1].default_value = 1
            group.links.new(value, node.inputs[0])
            value = node.outputs[0]
        group.links.new(value, shader.inputs[key])
    if levels == 1 and 'Fac' in values:
        other = group.nodes.new('ShaderNodeBsdfPrincipled')
        mix = group.nodes.new('ShaderNodeMixShader')
        group.links.new(source.outputs['Fac'], mix.inputs[0])
        group.links.new(other.outputs[0], mix.inputs[1])
        group.links.new(shader.outputs[0], mix.inputs[2])
        shader = mix
    group.links.new(shader.outputs[0], target.inputs['Surface'])
    return instance


def reflected_strand(scene, image, directory):
    # Reflect a ribbon behind the camera. Its root sits just left of the texel boundary.
    curves = bpy.data.hair_curves.new('Ribbon')
    curves.add_curves([2])
    curves.set_types(type='POLY')
    strand = bpy.data.objects.new('Ribbon', curves)
    scene.collection.objects.link(strand)
    for i, point in enumerate(curves.points):
        point.position = (0, 4 * i - 2, 6)
        point.radius = .35
    uv = curves.attributes.new('surface_uv_coordinate', 'FLOAT2', 'CURVE')
    uv.data[0].vector = (.45, .5)
    material = bpy.data.materials.new('Ribbon')
    curves.materials.append(material)
    tree = material.node_tree
    texture = tree.nodes.new('ShaderNodeTexImage')
    texture.image = image
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    tree.links.new(texture.outputs['Color'], diffuse.inputs['Color'])
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    bpy.ops.object.light_add(type='POINT', location=(1, 0, 4))
    bpy.context.object.data.energy = 100
    samples = {}
    for mode in ('Linear', 'Closest'):
        texture.interpolation = mode
        rgb = surface.render(scene, directory / f'ribbon-{mode}.exr', 8)
        samples[mode] = rgb[36:60, 45:51].mean(axis=(0, 1))
        print('PT_CURVE_TEXTURE', mode, samples[mode], flush=True)
    return samples


def check_color_inputs(scene, panel, directory, dump):
    tree = panel.active_material.node_tree
    tree.nodes.clear()
    output = tree.nodes.new('ShaderNodeOutputMaterial')
    shader = tree.nodes.new('ShaderNodeBsdfPrincipled')
    tree.links.new(shader.outputs[0], output.inputs['Surface'])
    ramp = tree.nodes.new('ShaderNodeValToRGB')
    ramp.inputs[0].default_value = .25
    ramp.color_ramp.interpolation = 'CONSTANT'
    ramp.color_ramp.elements[0].color = (1, 0, 0, .25)
    ramp.color_ramp.elements[1].color = (0, 1, 0, .8)
    reroute = tree.nodes.new('NodeReroute')
    tree.links.new(ramp.outputs['Alpha'], reroute.inputs[0])
    tree.links.new(reroute.outputs[0], shader.inputs['Roughness'])
    hsv = tree.nodes.new('ShaderNodeHueSaturation')
    hsv.inputs['Hue'].default_value = 2 / 3
    hsv.inputs['Saturation'].default_value = .5
    hsv.inputs['Value'].default_value = .75
    hsv.inputs['Factor'].default_value = .5
    tree.links.new(ramp.outputs['Color'], hsv.inputs['Color'])
    mix = tree.nodes.new('ShaderNodeMix')
    mix.data_type = 'RGBA'
    mix.blend_type = 'MULTIPLY'
    mix.inputs[0].default_value = .5
    tree.links.new(hsv.outputs['Color'], mix.inputs[6])
    mix.inputs[7].default_value = (.5, 1, .25, 1)
    tree.links.new(mix.outputs[2], shader.inputs['Base Color'])
    surface.render(scene, directory / 'color_inputs.exr', 1)
    materials = json.loads(dump.read_text(encoding='utf-8'))['materials']
    record = next(m for m in materials if m['name'] == 'Panel')
    print('PT_COLOR_INPUTS', record, flush=True)
    # Red -> half-strength HSV rotation toward yellow -> multiply at 50%.
    np.testing.assert_allclose(record['base_color'], [.65625, .375, .1171875], atol=1e-5)
    np.testing.assert_allclose(record['roughness'], .25, atol=1e-5)


def check_bundle_inputs(scene, panel, directory, dump):
    tree = panel.active_material.node_tree
    tree.nodes.clear()
    output = tree.nodes.new('ShaderNodeOutputMaterial')
    shader = tree.nodes.new('ShaderNodeCustomNPRSurface')
    shader.inputs['Direct Shading'].default_value = (0, 0, 1, 1)
    tree.links.new(shader.outputs[0], output.inputs['Surface'])
    texture = tree.nodes.new('ShaderNodeTexImage')
    image = bpy.data.images.new('Packed channels', 2, 2, alpha=True, float_buffer=True)
    image.pixels[:] = [.75, 0, 0, .75, 0, 1, 0, 1] * 2
    image.update()
    texture.image = image
    texture.interpolation = 'Closest'
    split = tree.nodes.new('ShaderNodeSeparateColor')
    tree.links.new(texture.outputs['Color'], split.inputs[0])
    normal = tree.nodes.new('ShaderNodeNormalMap')
    normal.inputs['Strength'].default_value = .1
    tree.links.new(texture.outputs['Color'], normal.inputs['Color'])
    fields = [
        ('Diffuse Color', 'RGBA', texture.outputs['Color']),
        ('Normal', 'VECTOR', normal.outputs[0]),
        ('Roughness', 'FLOAT', split.outputs['Green']),
        ('Alpha', 'FLOAT', texture.outputs['Alpha']),
        ('Transmission', 'FLOAT', split.outputs['Blue']),
    ]
    bpy.ops.object.light_add(type='POINT', location=(1, 0, 4))
    light = bpy.context.object
    light.data.energy = 200

    def sample(label):
        rgb = surface.render(scene, directory / f'{label}.exr', 8)
        materials = json.loads(dump.read_text(encoding='utf-8'))['materials']
        record = next(m for m in materials if m['name'] == 'Panel')
        print('PT_BUNDLE', label, record, rgb[32:64, 24:72].mean(axis=(0, 1)), flush=True)
        return record, rgb

    for name, _, source in fields:
        tree.links.new(source, shader.inputs[name])
    direct, reference = sample('direct')
    assert surface.contrast(reference) > .05

    combine = tree.nodes.new('NodeCombineBundle')
    separate = tree.nodes.new('NodeSeparateBundle')
    # Identifiers and ordering are local to each node. Only field names agree.
    for name, kind, source in fields:
        combine.bundle_items.new(kind, name)
        tree.links.new(source, combine.inputs[name])
    for name, kind, _ in reversed(fields):
        separate.bundle_items.new(kind, name)
        tree.links.new(separate.outputs[name], shader.inputs[name])
    reroute = tree.nodes.new('NodeReroute')
    tree.links.new(combine.outputs[0], reroute.inputs[0])
    tree.links.new(reroute.outputs[0], separate.inputs[0])
    packed, result = sample('packed')
    assert packed == direct, (direct, packed)
    np.testing.assert_allclose(result, reference, atol=1e-5)
    slots = ('tex_base', 'tex_rough', 'tex_norm', 'tex_alpha', 'tex_trans')
    assert all(direct[key] == direct['tex_base'] >= 0 for key in slots), direct
    assert direct['surface_channels'] == 0, direct

    # A group boundary between Combine and Separate must preserve the instance and hit UV.
    instance = tree.nodes.new('ShaderNodeGroup')
    group = instance.node_tree = bpy.data.node_groups.new('Packet', 'ShaderNodeTree')
    for direction in ('INPUT', 'OUTPUT'):
        group.interface.new_socket(name='Packet', in_out=direction, socket_type='NodeSocketBundle')
    source = group.nodes.new('NodeGroupInput')
    target = group.nodes.new('NodeGroupOutput')
    group.links.new(source.outputs[0], target.inputs[0])
    tree.links.new(combine.outputs[0], instance.inputs[0])
    tree.links.new(instance.outputs[0], separate.inputs[0])
    color = tree.nodes.new('NodeReroute')
    tree.links.new(texture.outputs['Color'], color.inputs[0])
    tree.links.new(color.outputs[0], combine.inputs['Diffuse Color'])
    grouped, result = sample('grouped_packet')
    assert grouped == direct, (direct, grouped)
    np.testing.assert_allclose(result, reference, atol=1e-5)

    proxy = tree.nodes.new('ShaderNodeBsdfPrincipled')
    ray = tree.nodes.new('ShaderNodeOutputRaySurface')
    tree.links.new(proxy.outputs[0], ray.inputs['Surface'])
    names = {'Diffuse Color': 'Base Color', 'Transmission': 'Transmission Weight'}
    for name, _, _ in fields:
        tree.links.new(separate.outputs[name], proxy.inputs[names.get(name, name)])
    proxy.inputs['Metallic'].default_value = .25
    override, _ = sample('ray_packet')
    assert override['metallic'] == .25 and override['surface_channels'] == 0, override
    assert all(override[key] == direct[key] for key in slots), override
    tree.nodes.remove(ray)

    # A procedural input has no image slot. It must still vary across secondary hits.
    checker = tree.nodes.new('ShaderNodeTexChecker')
    checker.inputs[1].default_value = (1, 0, 0, 1)
    checker.inputs[2].default_value = (0, 1, 0, 1)
    checker.inputs['Scale'].default_value = 4
    tree.links.new(checker.outputs['Color'], combine.inputs['Diffuse Color'])
    procedural, rgb = sample('procedural')
    assert procedural['tex_base'] == -1 and procedural['surface_channels'] != 0, procedural
    delta = rgb[:, :, 0] - rgb[:, :, 1]
    assert delta.min() < -.05 and delta.max() > .05, (delta.min(), delta.max())
    bpy.data.objects.remove(light, do_unlink=True)


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = surface.SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.world = None
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_psr = False
    eevee.pathtracing_max_bounces = 2
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    _, mirror = surface.plane('Mirror', 0, 10)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Roughness'].default_value = 0
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)
    panel, _ = surface.plane('Panel', 6, 4)
    panel.rotation_euler.x = np.pi
    tree = panel.active_material.node_tree
    image = bpy.data.images.new('Split', 2, 2, float_buffer=True)
    image.pixels[:] = [1, 0, 0, 1, 0, 1, 0, 1] * 2
    image.update()
    dump = directory / 'materials.json'
    os.environ['EEVEE_PT_DUMP_MATERIALS'] = str(dump)
    values = {'Base Color': (0.02, 0.01, 0.03, 1), 'Roughness': 0.23,
              'Metallic': 0.16, 'Emission Color': None, 'Emission Strength': 2.0}
    results = {}
    records = {}
    cases = {'Linear': 0, 'Closest': 0, 'single': 1, 'nested': 2,
             'mix': 2, 'reroute': 2, 'math': 2, 'outputs': 0}
    for label, levels in cases.items():
        tree.nodes.clear()
        output = tree.nodes.new('ShaderNodeOutputMaterial')
        texture = tree.nodes.new('ShaderNodeTexImage')
        texture.image = image
        texture.interpolation = 'Linear' if label == 'Linear' else 'Closest'
        inputs = dict(values, Fac=1.0) if label == 'mix' else values
        shader = grouped_shader(tree, levels, inputs, label == 'math')
        if label == 'outputs':
            # Only the second identically named output of the active node carries the normal map.
            instance = tree.nodes.new('ShaderNodeGroup')
            group = instance.node_tree = bpy.data.node_groups.new('Maps', 'ShaderNodeTree')
            for _ in range(2):
                group.interface.new_socket(name='Color', in_out='OUTPUT', socket_type='NodeSocketColor')
            group.nodes.new('NodeGroupOutput')
            target = group.nodes.new('NodeGroupOutput')
            target.is_active_output = True
            normal = group.nodes.new('ShaderNodeTexImage')
            normal.image = image
            group.links.new(normal.outputs['Color'], target.inputs[1])
            mapping = tree.nodes.new('ShaderNodeNormalMap')
            mapping.inputs['Strength'].default_value = 0
            tree.links.new(instance.outputs[1], mapping.inputs['Color'])
            tree.links.new(mapping.outputs[0], shader.inputs['Normal'])
        for key, value in inputs.items():
            if value is not None:
                shader.inputs[key].default_value = value
        tree.links.new(texture.outputs['Color'], shader.inputs['Emission Color'])
        if label == 'reroute':
            reroute = tree.nodes.new('NodeReroute')
            tree.links.new(shader.outputs[0], reroute.inputs[0])
            shader = reroute
        tree.links.new(shader.outputs[0], output.inputs['Surface'])
        rgb = surface.render(scene, directory / f'{label}.exr', 8)
        materials = json.loads(dump.read_text(encoding='utf-8'))['materials']
        record = next(m for m in materials if m['name'] == 'Panel')
        records[label] = record
        # Sample several pixels from the edge. Linear blends both texels here.
        bands = np.stack([rgb[24:72, x:x+4].mean(axis=(0, 1)) for x in (40, 52)])
        results[label] = bands
        print('PT_GROUP_TEXTURE', label, record, bands, flush=True)

    check_color_inputs(scene, panel, directory, dump)
    check_bundle_inputs(scene, panel, directory, dump)
    panel.hide_render = True
    strand = reflected_strand(scene, image, directory)
    for record in records.values():
        np.testing.assert_allclose(record['base_color'], values['Base Color'][:3], atol=1e-5)
        np.testing.assert_allclose([record['roughness'], record['metallic']], [0.23, 0.16], atol=1e-5)
    linear = results['Linear']
    closest = results['Closest']
    assert np.min(linear[:, :2]) > 0.35, linear
    assert closest[0, 0] > 1 and closest[1, 1] > 1, closest
    assert max(closest[0, 1], closest[1, 0]) < 0.15, closest
    assert records['outputs']['tex_norm'] >= 0, records['outputs']
    for label in cases.keys() - {'Linear', 'Closest'}:
        np.testing.assert_allclose(results[label], closest, atol=0.03, err_msg=label)
    assert strand['Linear'][1] > .02, strand
    assert strand['Closest'][0] > .05 and strand['Closest'][1] < .25 * strand['Linear'][1], strand
    print('PT_GROUP_TEXTURE_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory))
