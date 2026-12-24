# SPDX-License-Identifier: GPL-2.0-or-later
"""Raw scalar and XY intermediate images must retain signed HDR data independently of alpha."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import capture_tree, render, scene_setup


def main():
    material = scene_setup()
    tree = capture_tree(material)
    new, link = tree.nodes.new, tree.links.new
    capture = new('ShaderNodeNPR_CaptureImage')
    assert capture.resolution == 'FULL'
    for preset, scale in [('HALF', .5), ('QUARTER', .25), ('EIGHTH', .125), ('FULL', 1)]:
        capture.resolution = preset
        assert capture.scale == scale and capture.resolution == preset
    capture.resolution = 'CUSTOM'
    capture.scale = .75
    assert capture.resolution == 'CUSTOM'
    capture.resolution = 'FULL'
    sample = new('ShaderNodeNPR_ImageSample')
    assert 'Value' not in sample.outputs and 'Vector' not in sample.outputs
    link(capture.outputs[0], sample.inputs[0])
    split = new('ShaderNodeSeparateXYZ')
    link(sample.outputs['Color'], split.inputs[0])
    bias = new('ShaderNodeMath')
    bias.operation = 'ADD'
    bias.inputs[1].default_value = 1
    link(bias.outputs[0], tree.nodes['NPR Output'].inputs['Color'])
    for kind, dtype, default, expected in [
            ('VALUE', 'VALUE', -.75, (-.75, 0, 0)),
            ('VECTOR_2D', 'VECTOR', (-.75, 2.5), (-.75, 2.5, 0)),
            ('VECTOR', 'VECTOR', (-.75, 2.5, .625), (-.75, 2.5, .625)),
            ('COLOR', 'RGBA', (.25, .75, .5, 0), (0, 0, 0))]:
        capture.image_format = kind
        bpy.context.view_layer.update()
        assert len(capture.inputs) == 1 and capture.inputs[0].type == dtype, (kind, capture.inputs[0].type)
        capture.inputs[0].default_value = default
        for axis, reference in enumerate(expected):
            link(split.outputs[axis], bias.inputs[0])
            pixels = render()
            error = max(abs(v - 1 - reference) for v in pixels)
            assert error < .003, (kind, axis, pixels[2080], reference, error)
    print('NPR_CAPTURE_DATA_OK')


if __name__ == '__main__':
    main()
