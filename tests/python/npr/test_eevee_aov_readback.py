# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""EEVEE final readback must preserve mixed scalar/color layer views and their order."""

import sys
from pathlib import Path

import bpy
import gpu
import numpy as np
import OpenImageIO as oiio

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, scene


def check_readback():
    s, material, _ = scene()
    s.render.use_compositing = False
    s.render.image_settings.media_type = 'MULTI_LAYER_IMAGE'
    s.render.image_settings.color_depth = '32'
    s.render.filepath = str(OUT / "mixed.exr")
    expected = {}
    for i in range(8):
        aov = bpy.context.view_layer.aovs.add()
        aov.name = f"Probe{i}"
        aov.type = 'VALUE' if i % 2 else 'COLOR'
        output = material.node_tree.nodes.new('ShaderNodeOutputAOV')
        output.aov_name = aov.name
        value = (i + 1) / 16
        if aov.type == 'VALUE':
            output.inputs['Value'].default_value = value
            expected[aov.name] = [value]
        else:
            rgba = [value, 1.0 - value, 2.0 * value, 1.0]
            output.inputs['Color'].default_value = rgba
            expected[aov.name] = rgba
    bpy.ops.render.render(write_still=True)
    image = oiio.ImageInput.open(s.render.filepath)
    assert image, oiio.geterror()
    try:
        index = 0
        while image.seek_subimage(index, 0):
            name = image.spec().get_string_attribute("oiio:subimagename").split('.')[-1]
            if name in expected:
                pixels = image.read_image(format=oiio.FLOAT)
                target = expected.pop(name)
                assert pixels.shape == (48, 64, len(target)), (name, pixels.shape)
                np.testing.assert_allclose(pixels, np.broadcast_to(target, pixels.shape), atol=0.0005)
            index += 1
    finally:
        image.close()
    assert not expected, expected


if __name__ == '__main__':
    gpu.init()
    check_readback()
    print("EEVEE_AOV_READBACK_OK")
