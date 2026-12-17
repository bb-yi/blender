# SPDX-License-Identifier: GPL-2.0-or-later
"""One shader group called with two offsets must yield two independent captured images."""
import os
import sys
import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import capture_tree, render, scene_setup


def main():
    mat = scene_setup()
    tree = capture_tree(mat)
    group = bpy.data.node_groups.new('Shift', 'ShaderNodeTree')
    for name, direction, kind in [('Source', 'INPUT', 'NodeSocketImage'),
                                  ('Direction', 'INPUT', 'NodeSocketVector'),
                                  ('Result', 'OUTPUT', 'NodeSocketImage')]:
        group.interface.new_socket(name=name, in_out=direction, socket_type=kind)
    start = group.nodes.new('NodeGroupInput')
    end = group.nodes.new('NodeGroupOutput')
    sample = group.nodes.new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'PIXEL'
    group.links.new(start.outputs['Source'], sample.inputs[0])
    group.links.new(start.outputs['Direction'], sample.inputs[1])
    capture = group.nodes.new('ShaderNodeNPR_CaptureImage')
    group.links.new(sample.outputs[0], capture.inputs[0])
    group.links.new(capture.outputs[0], end.inputs['Result'])
    source = tree.nodes.new('ShaderNodeNPR_Input')
    add = tree.nodes.new('ShaderNodeVectorMath')
    add.operation = 'ADD'
    for index in range(2):
        call = tree.nodes.new('ShaderNodeGroup')
        call.node_tree = group
        call.inputs['Direction'].default_value = (1-index, index, 0)
        tree.links.new(source.outputs[0], call.inputs[0])
        reroute = tree.nodes.new('NodeReroute')
        tree.links.new(call.outputs[0], reroute.inputs[0])
        pixel = tree.nodes.new('ShaderNodeNPR_ImageSample')
        tree.links.new(reroute.outputs[0], pixel.inputs[0])
        tree.links.new(pixel.outputs[0], add.inputs[index])
    output = tree.nodes['NPR Output'].inputs[0]
    tree.links.new(add.outputs[0], output)
    for offset in (1, 3):
        call.inputs['Direction'].default_value = (0, offset, 0)
        pixels = render()
        for i, value in enumerate(pixels):
            assert abs(value - int(i in (2079, 2080-offset*64))) < .002, (i, value)
    tree.links.new(source.outputs[0], output)
    pixels = render()
    assert pixels[2080] == sum(pixels) == 1
    print('NPR_CAPTURE_GROUPS_OK', flush=True)


if __name__ == '__main__':
    main()
