# SPDX-License-Identifier: GPL-2.0-or-later
"""Read a captured impulse twice, join the branches and compare all pixels."""
import os
import sys
import tempfile

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import scene_setup, render, capture_tree


def main():
    material = scene_setup()
    tree = capture_tree(material)
    new = tree.nodes.new
    link = tree.links.new
    source = new("ShaderNodeNPR_Input").outputs["Combined Color"]
    output = tree.nodes["NPR Output"].inputs["Color"]

    def sample(image, dx=0, dy=0):
        node = new("ShaderNodeNPR_ImageSample")
        node.offset_type = "PIXEL"
        link(image, node.inputs[0])
        offset = new("ShaderNodeCombineXYZ")
        offset.inputs[0].default_value = dx
        offset.inputs[1].default_value = dy
        link(offset.outputs[0], node.inputs[1])
        return node.outputs[0]

    def add(a, b):
        node = new("ShaderNodeVectorMath")
        node.operation = "ADD"
        link(a, node.inputs[0])
        link(b, node.inputs[1])
        return node.outputs[0]

    def capture(color):
        node = new("ShaderNodeNPR_CaptureImage")
        link(color, node.inputs["Color"])
        return node.outputs["Image"]

    a = capture(add(sample(source), sample(source)))
    b = capture(sample(a, 1))
    c = capture(sample(a, 0, 1))
    d = capture(add(sample(b), sample(c)))
    link(add(sample(d), sample(a)), output)
    expected = [0.] * 4096
    for p in (2080, 2079, 2016):
        expected[p] = 2.
    pixels = render()
    assert max(abs(x-y) for x,y in zip(pixels, expected)) < .002, (sum(pixels), pixels[2080])
    assert not hasattr(bpy.types, "NPRGraphNodeTree")
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "capture.blend")
        bpy.ops.wm.save_as_mainfile(filepath=path)
        bpy.ops.wm.open_mainfile(filepath=path)
        assert render() == pixels
    print("NPR_CAPTURE_OK", flush=True)


if __name__ == "__main__":
    main()
