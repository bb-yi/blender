# SPDX-License-Identifier: GPL-2.0-or-later
"""Branch commutativity, image coverage, anchored sampling and the public node interface."""
import os
import sys
import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import scene_setup, capture_tree, render


def main():
    mat = scene_setup()
    bpy.context.scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    bpy.context.object.scale = (.25, .25, 1)
    tree = capture_tree(mat)
    new, link = tree.nodes.new, tree.links.new
    out = tree.nodes['NPR Output']

    def capture(socket):
        node = new('ShaderNodeNPR_CaptureImage')
        link(socket, node.inputs[0])
        return node

    def sample(image, index=0):
        node = new('ShaderNodeNPR_ImageSample')
        link(image, node.inputs[0])
        return node.outputs[index]

    def extend(image, radius):
        node = new('ShaderNodeNPR_ImageExtend')
        link(image, node.inputs[0])
        node.radius = radius
        return node.outputs[0]

    def result(socket):
        link(socket, out.inputs[0])
        return render()

    color = new('ShaderNodeRGB').outputs[0]
    color.default_value = (.25, .25, .25, 1)
    a = capture(color)
    pixel = sample(a.outputs[0])
    for alpha in (1, .5, 0):
        out.inputs['Alpha'].default_value = alpha
        plain = result(color)[2080]
        stored = result(pixel)[2080]
        assert plain == stored == .25 * alpha, (alpha, plain, stored)
    out.inputs['Alpha'].default_value = 1
    semi = new('ShaderNodeRGB').outputs[0]
    semi.default_value = (.25, .25, .25, .5)
    b = capture(semi)
    split = new('ShaderNodeSeparateColor')
    link(sample(b.outputs[0]), split.inputs[0])
    for scale in (1, .5):
        b.scale = scale
        assert result(split.outputs[0])[2080] == .25
        assert result(sample(b.outputs[0], 1))[2080] == .5
    b.scale = 1
    pair = new('ShaderNodeMath')
    pair.operation = 'ADD'

    def plus(x, y):
        link(x, pair.inputs[0])
        link(y, pair.inputs[1])
        return result(pair.outputs[0])

    other = sample(b.outputs[0])
    assert plus(pixel, other)[2080] == plus(other, pixel)[2080] == .5
    first = extend(a.outputs[0], 3)
    second = extend(extend(extend(a.outputs[0], 1), 1), 1)
    x, y = sample(first), sample(second)
    add = new('ShaderNodeMath')
    add.operation = 'ADD'
    info = new('ShaderNodeNPR_RegionInfo')
    link(info.outputs['Is Extended'], add.inputs[0])
    link(pair.outputs[0], add.inputs[1])
    link(add.outputs[0], out.inputs[0])
    for p, q in ((x, y), (y, x)):
        link(p, pair.inputs[0])
        link(q, pair.inputs[1])
        pixels = render()
        assert sum(v > .01 for v in pixels) == 464
        assert pixels[41*64+41] == 1
    assert 'Region' not in out.inputs
    info2 = new('ShaderNodeNPR_RegionInfo')
    link(first, info.inputs['Image'])
    link(second, info2.inputs['Image'])
    masks = plus(info.outputs['Is Extended'], info2.outputs['Is Extended'])
    assert masks[41*64+41] == 1 and masks[32*64+40] == 2
    original = new('ShaderNodeNPR_Input')
    link(extend(original.outputs[0], 3), info.inputs[0])
    assert sum(result(info.outputs['Is Extended'])) == 208
    assert result(sample(extend(original.outputs[1], 2))) == result(sample(original.outputs[1]))
    mesh = mat.node_tree
    tex = mesh.nodes.new('ShaderNodeTexCoord')
    xyz = mesh.nodes.new('ShaderNodeSeparateXYZ')
    mesh.links.new(tex.outputs['Generated'], xyz.inputs[0])
    threshold = mesh.nodes.new('ShaderNodeMath')
    threshold.operation = 'GREATER_THAN'
    threshold.inputs[1].default_value = .5
    mesh.links.new(xyz.outputs[0], threshold.inputs[0])
    mesh.links.new(threshold.outputs[0], mesh.nodes['Emission'].inputs[0])
    emission = original.outputs['Emission']
    direct = result(sample(emission))
    assert direct[2084] > .9 and direct[2076] < .01
    assert result(sample(extend(emission, 2))) == direct
    half = capture(sample(original.outputs[0]))
    grown = extend(half.outputs[0], 0)
    lookup = sample(grown)
    for scale in (.5, .25, .4):
        half.scale = scale
        grown.node.radius = 0
        reference = result(lookup)
        assert reference[2084] > .9
        for radius in (1, 2, 5):
            grown.node.radius = radius
            pixels = render()
            assert max(abs(reference[64*y+x]-pixels[64*y+x])
                       for x in range(26, 38) for y in range(26, 38)) < .003, (scale, radius)
    lookup.node.offset_type = 'PIXEL'
    lookup.node.inputs['Offset'].default_value = (1, 0)
    assert len(lookup.node.inputs['Offset'].default_value) == 2
    half.resolution = 'FULL'
    grown.node.radius = 0
    shifted = render()
    assert shifted[2079] > .9 and shifted[2078] < .01 and shifted[2087] < .01
    print('NPR_CAPTURE_P01_OK', flush=True)


if __name__ == '__main__':
    main()
