# SPDX-License-Identifier: GPL-2.0-or-later
"""Check single compositing of overlapping extensions against the original background."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import capture_tree, render, scene_setup


def band(material, intensity):
    tree = capture_tree(material, 2)
    extend = tree.nodes.new('ShaderNodeNPR_ImageExtend')
    extend.radius = 4
    tree.links.new(tree.nodes['Image Extend'].outputs[0], extend.inputs[0])
    mix = tree.nodes.new('ShaderNodeMixRGB')
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    tree.links.new(extend.outputs[0], sample.inputs[0])
    tree.links.new(info.outputs['Is Extended'], mix.inputs[0])
    tree.links.new(sample.outputs[0], mix.inputs[1])
    mix.inputs[2].default_value = (intensity, 0, 0, 1)
    paint = tree.nodes.new('ShaderNodeNPR_CaptureImage')
    opacity = tree.nodes.new('ShaderNodeSetAlpha')
    tree.links.new(mix.outputs[0], opacity.inputs[0])
    opacity.inputs['Alpha'].default_value = .5
    tree.links.new(opacity.outputs[0], paint.inputs[0])
    tree.links.new(paint.outputs[0], tree.nodes['NPR Output'].inputs[0])
    return opacity.inputs['Alpha'], tree


def main():
    material = scene_setup()
    left = bpy.context.object
    left.scale = (.25, .25, 1)
    left.location = (-.375, 0, .5)
    right = left.copy()
    right.data = left.data.copy()
    right.location = (.375, 0, 0)
    bpy.context.scene.collection.objects.link(right)
    right.data.materials[0] = material.copy()
    baseline = render()
    alpha, transfer = band(material, .75)
    band(right.data.materials[0], .25)
    for z, opacity, expected in [(.5, .5, .75), (-.5, .5, .25), (.5, 0, .25)]:
        left.location.z = z
        alpha.default_value = opacity
        pixels = render()
        for x in range(30, 34):
            index = 32 * 64 + x
            target = .5 * (expected + baseline[index])
            assert abs(pixels[index] - target) < .002, (z, opacity, x, pixels[index], target)
    # Inspect a pixel in the left band outside the competing right region.
    index = 32 * 64 + 9
    alpha.default_value = .5
    socket = transfer.nodes['NPR Output'].inputs['Alpha']
    for factor in (0, .5, 1):
        socket.default_value = factor
        value = render()[index]
        expected = .75 * .5 * factor + baseline[index] * (1 - .5 * factor)
        assert abs(value - expected) < .002, (factor, value, expected)
    override = transfer.nodes.new('ShaderNodeValue')
    override.outputs[0].default_value = .75
    transfer.links.new(override.outputs[0], socket)
    value = render()[index]
    expected = .75 * .75 + baseline[index] * .25
    assert abs(value - expected) < .002, (value, expected)
    print('NPR_CAPTURE_OVERLAP_OK')


if __name__ == '__main__':
    main()
