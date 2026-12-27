# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check captured height inputs and the lifetime of unconnected and shared fallback outputs."""

import math
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, background_child, bpy, center, near, render, scene


def height_source(tree, gain):
    begin = tree.nodes.new('NodeClosureInput')
    end = tree.nodes.new('NodeClosureOutput')
    begin.pair_with_output(end)
    end.input_items.new('VECTOR', 'UV')
    end.output_items.new('FLOAT', 'Height')
    separate = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(begin.outputs['UV'], separate.inputs[0])
    mul = tree.nodes.new('ShaderNodeMath')
    mul.operation = 'MULTIPLY'
    tree.links.new(separate.outputs['X'], mul.inputs[0])
    if isinstance(gain, float):
        mul.inputs[1].default_value = gain
    else:
        tree.links.new(gain, mul.inputs[1])
    tree.links.new(mul.outputs[0], end.inputs['Height'])
    return end.outputs[0]


def parallax(tree, source):
    node = tree.nodes.new('ShaderNodeParallax')
    node.inputs['Scale'].default_value = .2
    tree.links.new(source, node.inputs['Height Source'])
    return node.outputs['UV']


def test_height():
    s, material, emission = scene()
    s.camera.location = (0, -3, 3)
    s.camera.rotation_euler.x = math.pi / 4
    eevee = s.eevee
    eevee.use_raytracing = eevee.pathtracing_use_custom_samples = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_render_samples = 2
    tree = material.node_tree
    uv = tree.nodes.new('ShaderNodeTexCoord').outputs['UV']
    rgb = tree.nodes.new('ShaderNodeCombineXYZ')
    tree.links.new(rgb.outputs[0], emission.inputs['Color'])

    def check(label, first, second, offsets):
        for index, value in enumerate((first, second, uv)):
            separate = tree.nodes.new('ShaderNodeSeparateXYZ')
            tree.links.new(value, separate.inputs[0])
            tree.links.new(separate.outputs['Y'], rgb.inputs[index])
        bpy.context.view_layer.update()
        actual = center(render(label))
        print(label, actual, flush=True)
        near(actual[2], .5, .02)
        near(actual[:2] - actual[2], offsets, .02)

    consumer = bpy.data.node_groups.new('Consumer', 'ShaderNodeTree')
    consumer.interface.new_socket(name='Source', in_out='INPUT', socket_type='NodeSocketClosure')
    consumer.interface.new_socket(name='UV', in_out='OUTPUT', socket_type='NodeSocketVector')
    incoming = consumer.nodes.new('NodeGroupInput')
    outgoing = consumer.nodes.new('NodeGroupOutput')
    wire = consumer.nodes.new('NodeReroute')
    consumer.links.new(incoming.outputs[0], wire.inputs[0])
    consumer.links.new(parallax(consumer, wire.outputs[0]), outgoing.inputs[0])

    def through_group(source):
        instance = tree.nodes.new('ShaderNodeGroup')
        instance.node_tree = consumer
        tree.links.new(source, instance.inputs[0])
        return instance.outputs[0]

    # At 45 degrees, travel along V is scale * (1 - height). U stays close to .5.
    source = height_source(tree, .4)
    check('direct_and_group', parallax(tree, source), through_group(source), [.16, .16])

    provider = bpy.data.node_groups.new('Provider', 'ShaderNodeTree')
    provider.interface.new_socket(name='Gain', in_out='INPUT', socket_type='NodeSocketFloat')
    provider.interface.new_socket(name='Source', in_out='OUTPUT', socket_type='NodeSocketClosure')
    gain = provider.nodes.new('NodeGroupInput').outputs[0]
    output = provider.nodes.new('NodeGroupOutput').inputs[0]
    provider.links.new(height_source(provider, gain), output)
    instances = []
    for value in (.4, 1.6):
        node = tree.nodes.new('ShaderNodeGroup')
        node.node_tree = provider
        node.inputs[0].default_value = value
        instances.append(through_group(node.outputs[0]))
    check('captured_gains', *instances, [.16, .04])

    fallback = tree.nodes.new('ShaderNodeParallax')
    check('missing_source', fallback.outputs['UV'], uv, [0, 0])
    fallback.space = 'WORLD'
    fallback.use_shadow = True
    # Missing height gives full visibility and zero offset. Both shadow consumers must be safe.
    mix = tree.nodes.new('ShaderNodeMath')
    mix.operation = 'MULTIPLY_ADD'
    tree.links.new(fallback.outputs['Shadow'], mix.inputs[0])
    tree.links.new(fallback.outputs['Shadow'], mix.inputs[1])
    tree.links.new(fallback.outputs['Depth Offset'], mix.inputs[2])
    tree.links.new(mix.outputs[0], emission.inputs['Strength'])
    check('shared_fallback', fallback.outputs['UV'], uv, [0, 0])


if '--memory-child' in sys.argv:
    test_height()
    print('PARALLAX_CHILD_OK', flush=True)
else:
    output = background_child(Path(__file__).resolve(), ['--memory-child'], ['--debug-memory'])
    (OUT / 'parallax_closure.log').write_text(output, encoding='utf-8')
    assert 'PARALLAX_CHILD_OK' in output, output[-4000:]
    assert 'Switching to fully guarded memory allocator.' in output, output[-4000:]
    assert 'Not freed memory blocks' not in output, output[-4000:]
    assert 'negative refcount' not in output, output[-4000:]
    print('PARALLAX_CLOSURE_OK', flush=True)
