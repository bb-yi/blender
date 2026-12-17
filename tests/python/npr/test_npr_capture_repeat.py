# SPDX-License-Identifier: GPL-2.0-or-later
"""Check ordinary repeat zones reading a fixed image, with a real capture between loops."""
import os
import sys
import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import capture_tree, render, scene_setup


def main():
    tree = capture_tree(scene_setup())
    new = tree.nodes.new
    link = tree.links.new
    source = new('ShaderNodeNPR_Input').outputs[0]

    def axis_sum(image, axis):
        end = new('GeometryNodeRepeatOutput')
        end.repeat_items.clear()
        end.repeat_items.new('VECTOR', 'Sum')
        loop = new('GeometryNodeRepeatInput')
        loop.pair_with_output(end)
        loop.inputs['Iterations'].default_value = 3
        loop.inputs['Sum'].default_value = (0, 0, 0)
        index = new('ShaderNodeMath')
        index.operation = 'SUBTRACT'
        index.inputs[1].default_value = 1
        link(loop.outputs['Iteration'], index.inputs[0])
        xyz = new('ShaderNodeCombineXYZ')
        link(index.outputs[0], xyz.inputs[axis])
        sample = new('ShaderNodeNPR_ImageSample')
        sample.offset_type = 'PIXEL'
        link(xyz.outputs[0], sample.inputs['Offset'])
        link(image, sample.inputs[0])
        add = new('ShaderNodeVectorMath')
        add.operation = 'ADD'
        link(loop.outputs['Sum'], add.inputs[0])
        link(sample.outputs['Color'], add.inputs[1])
        link(add.outputs[0], end.inputs['Sum'])
        return end.outputs['Sum'], loop

    horizontal, _ = axis_sum(source, 0)
    capture = new('ShaderNodeNPR_CaptureImage')
    link(horizontal, capture.inputs[0])
    vertical, loop = axis_sum(capture.outputs[0], 1)
    link(vertical, tree.nodes['NPR Output'].inputs[0])
    for count in (0, 1, 3):
        loop.inputs['Iterations'].default_value = count
        pixels = render()
        for i, actual in enumerate(pixels):
            expected = int(abs(i % 64 - 32) <= 1 and 33-count < i // 64 <= 33)
            assert abs(actual - expected) < .002, (count, i, actual, expected)
    print('NPR_CAPTURE_REPEAT_OK', flush=True)


if __name__ == '__main__':
    main()
