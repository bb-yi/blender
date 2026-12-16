# SPDX-License-Identifier: GPL-2.0-or-later
"""Check actual EEVEE pass sampling against a separable one-pixel impulse response."""
import os
import sys
import tempfile

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph import make_graph, make_pass_tree


def scene_setup():
    bpy.ops.object.select_all(action='SELECT')
    bpy.ops.object.delete()
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.eevee.taa_render_samples = 1
    scene.world.use_nodes = False
    scene.world.color = (0, 0, 0)
    bpy.ops.object.camera_add(location=(0, 0, 5), rotation=(0, 0, 0))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 2
    bpy.ops.mesh.primitive_plane_add(size=2, location=(0, 0, 0), rotation=(0, 0, 0))
    material = bpy.data.materials.new('Impulse')
    bpy.context.object.data.materials.append(material)
    tree = material.node_tree
    image = bpy.data.images.new('Impulse', 64, 64, float_buffer=True)
    pixels = [0, 0, 0, 1] * 4096
    index = 4 * (64 * 32 + 32)
    pixels[index:index + 3] = [1, 1, 1]
    image.pixels[:] = pixels
    image.pack()
    tex = tree.nodes.new('ShaderNodeTexImage')
    tex.image = image
    tex.interpolation = 'Closest'
    emission = tree.nodes.new('ShaderNodeEmission')
    tree.links.new(tex.outputs[0], emission.inputs[0])
    tree.links.new(emission.outputs[0], tree.nodes['Material Output'].inputs[0])
    return material


def render():
    scene = bpy.context.scene
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    with tempfile.TemporaryDirectory() as directory:
        path = os.path.join(directory, 'response.exr')
        bpy.ops.render.render()
        bpy.data.images['Render Result'].save_render(path)
        image = bpy.data.images.load(path, check_existing=False)
        try:
            return list(image.pixels[:])[::4]
        finally:
            bpy.data.images.remove(image)


def kernel():
    tree = make_pass_tree('Three taps')
    source = next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeNPR_PassInput')
    source.location = (-900, 0)
    output = tree.nodes['NPR Output']
    output.location = (530, 0)

    def math_node(operation, a, b, x, y):
        node = tree.nodes.new('ShaderNodeVectorMath')
        node.operation = operation
        node.location = (x, y)
        tree.links.new(a, node.inputs[0])
        if operation == 'SCALE':
            node.inputs['Scale'].default_value = b
        else:
            tree.links.new(b, node.inputs[1])
        return node.outputs[0]

    color = None
    for i, weight in [(-1, .25), (0, .5), (1, .25)]:
        sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
        sample.location = (-420, -270 * i)
        sample.offset_type = 'PIXEL'
        tree.links.new(source.outputs['Image'], sample.inputs[0])
        if i:
            offset = math_node('SCALE', source.outputs['Offset'], i, -670, -270 * i)
            tree.links.new(offset, sample.inputs[1])
        tap = math_node('SCALE', sample.outputs[0], weight, -200, -270 * i)
        color = tap if color is None else math_node('ADD', color, tap, 40 + i * 210, -140 * i)
    tree.links.new(color, output.inputs['Color'])
    return tree


def check(label, pixels, weights):
    expected = [0.0] * 4096
    for y, row in enumerate(weights):
        for x, value in enumerate(row):
            expected[(31 + y) * 64 + x + 31] = value
    error = max(abs(a - b) for a, b in zip(expected, pixels, strict=True))
    actual = [pixels[i*64+31:i*64+34] for i in range(31, 34)]
    print(label, actual, 'max error', error, flush=True)
    assert error < .005, (label, actual, error)


def main():
    material = scene_setup()
    check('Input', render(), [[0, 0, 0], [0, 1, 0], [0, 0, 0]])
    graph, start, end = make_graph(material)
    start.location = (-520, 0)
    end.location = (440, 0)
    tree = kernel()
    previous = start
    for axis, offset in [('X', (1, 0, 0)), ('Y', (0, 1, 0))]:
        node = graph.nodes.new('NPRGraphNodePass')
        node.name = axis
        node.location = (-300 if axis == 'X' else 30, 0)
        node.node_tree = tree
        node.inputs['Offset'].default_value = offset
        graph.links.new(previous.outputs[0], node.inputs['Image'])
        graph.links.new(node.outputs[0], end.inputs[0])
        previous = node
        if axis == 'X':
            check(axis, render(), [[0, 0, 0], [.25, .5, .25], [0, 0, 0]])
        else:
            check(axis, render(), [[.0625, .125, .0625], [.125, .25, .125], [.0625, .125, .0625]])
    if path := os.getenv('NPR_GRAPH_EXAMPLE'):
        bpy.ops.wm.save_as_mainfile(filepath=path)
    print('NPR_GRAPH_RENDER_OK')


if __name__ == '__main__':
    main()
