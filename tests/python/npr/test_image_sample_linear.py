# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check fractional NPR Combined samples in Pixel and absolute UV space."""

from pathlib import Path
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_screen_displace import fixture
from material_compat_test_utils import OUT, near, render


def warp(tree, source, target):
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    sample.offset_type = 'PIXEL'
    tree.links.new(source, sample.inputs['Image'])
    offset = tree.nodes.new('ShaderNodeCombineXYZ')
    offset.inputs['X'].default_value = -8
    tree.links.new(offset.outputs[0], sample.inputs['Offset'])
    tree.links.new(sample.outputs['Color'], target)
    return sample, offset


def test_sampling():
    scene, plane, tree, source, target = fixture()
    original = render('original')
    sample, offset = warp(tree, source, target)
    output = target.node
    assert output.screen_margin == 0 and sample.interpolation == 'CLOSEST'
    assert output.inputs[1].identifier == 'Exterior Mask' and not output.inputs[1].enabled
    assert output.inputs[1].default_value == 1
    clipped = render('clipped')
    near(clipped[48, 116], (0, 0, 0, 0))
    sample.interpolation = 'LINEAR'
    for fraction in (.25, .5, .75):
        for direction in (-1, 1):
            offset.inputs['X'].default_value = fraction * direction
            pixels = render(f'linear_{fraction}_{direction}')
            expected = (1 - fraction) * original + fraction * np.roll(original, -direction, 1)
            near(pixels, expected * original[..., 3:])
    sample.offset_type = 'UV'
    offset.inputs['Y'].default_value = .5
    for x in (0, 48, 80, 112, 160):
        offset.inputs['X'].default_value = x / 160
        expected = original[48, 80] * {48: .5, 80: 1, 112: .5}.get(x, 0)
        near(render(f'uv_{x}')[48, 80], expected)
    tree.links.new(source.node.outputs['Exterior Distance'], target)
    near(render('distance')[48, 80], (0, 0, 0, 1))
    output.screen_margin = 64
    assert output.screen_margin == 32 and output.inputs['Exterior Mask'].enabled
    path = str(OUT / 'sampling.blend')
    bpy.ops.wm.save_as_mainfile(filepath=path)
    bpy.ops.wm.open_mainfile(filepath=path)
    nodes = bpy.data.node_groups['Screen displacement'].nodes
    assert nodes['NPR Output'].screen_margin == 32
    assert nodes['Image Sample'].interpolation == 'LINEAR'


if __name__ == '__main__':
    test_sampling()
    print('NPR_LINEAR_SAMPLING_OK', flush=True)
