# SPDX-License-Identifier: GPL-2.0-or-later
"""Every stage shifts a texel. Editing the output must prune the now unreachable stages."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import capture_tree, render, scene_setup


def main():
    tree = capture_tree(scene_setup())
    new, link = tree.nodes.new, tree.links.new
    value = new('ShaderNodeNPR_Input').outputs[0]
    offset = new('ShaderNodeCombineXYZ')
    offset.inputs[0].default_value = 1
    stages = []
    for i in range(32):
        sample = new('ShaderNodeNPR_ImageSample')
        sample.offset_type = 'PIXEL'
        link(value, sample.inputs[0])
        link(offset.outputs[0], sample.inputs[1])
        stages.append(sample.outputs[0])
        if i != 31:
            store = new('ShaderNodeNPR_CaptureImage')
            link(sample.outputs[0], store.inputs[0])
            value = store.outputs[0]
    for count in (32, 8, 2, 1):
        link(stages[count-1], tree.nodes['NPR Output'].inputs[0])
        pixels = render()
        assert sum(pixels) == pixels[2080-count] == 1, (count, sum(pixels), pixels[2080-count])
    print('NPR_CAPTURE_CHAIN_OK', flush=True)


if __name__ == '__main__':
    main()
