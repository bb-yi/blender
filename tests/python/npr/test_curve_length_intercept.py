# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise EEVEE curve attributes independently and together after a position-only pass."""

import os
from pathlib import Path
import sys

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def main():
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    scene = fixture(96, mode='NATIVE_BSDF')
    bpy.data.objects["Blocker"].hide_render = True
    bpy.data.objects["Receiver"].hide_render = True
    scene.render.hair_type = 'STRIP'
    scene.eevee.use_shadows = False
    curves = bpy.data.hair_curves.new("Test length")
    curves.add_curves([4])
    strand = bpy.data.objects.new("Strand", curves)
    scene.collection.objects.link(strand)
    for i, point in enumerate(curves.points):
        point.position = (0, i - 1.5, 1)
        point.radius = 0.3
    material = bpy.data.materials.new("Strand properties")
    curves.materials.append(material)
    tree = material.node_tree
    tree.nodes.clear()
    hair = tree.nodes.new("ShaderNodeHairInfo")
    rgb = tree.nodes.new("ShaderNodeCombineXYZ")
    rgb.inputs[2].default_value = 1.0
    emit = tree.nodes.new("ShaderNodeEmission")
    output = tree.nodes.new("ShaderNodeOutputMaterial")
    tree.links.new(rgb.outputs[0], emit.inputs["Color"])
    tree.links.new(emit.outputs[0], output.inputs["Surface"])
    for index, (length, intercept) in enumerate(((False, False), (True, False),
                                                 (False, True), (True, True))):
        for channel, (name, enabled) in enumerate((("Length", length), ("Intercept", intercept))):
            socket = rgb.inputs[channel]
            if enabled and not socket.is_linked:
                tree.links.new(hair.outputs[name], socket)
            elif not enabled and socket.is_linked:
                tree.links.remove(socket.links[0])
        pixels, _ = render_mask(scene, directory / f"strand-{index}.exr")
        samples = pixels[[24, 48, 72], 48]
        expected = np.array([[3.0 if length else 0.0, t if intercept else 0.0, 1.0]
                             for t in (0.2, 0.5, 0.8)])
        print("CURVE_PROPERTIES", length, intercept, samples.tolist(), flush=True)
        np.testing.assert_allclose(samples, expected, atol=0.025)
    # Equal point counts allow direct indexing. Give each strand a different physical
    # length, then add an off-camera strand to exercise indirect indexing on the same data.
    curves.add_curves([4, 4])
    for strand_index, x in enumerate((-1.0, 1.0), start=1):
        for i in range(4):
            point = curves.points[strand_index * 4 + i]
            point.position = (x, (i - 1.5) * (1.0 - strand_index * 0.2), 1)
            point.radius = 0.16
    direct = {}
    for shape in ("STRAND", "STRIP", "CYLINDER"):
        scene.render.hair_type = shape
        pixels, _ = render_mask(scene, directory / f"uniform-{shape}.exr")
        for lo, hi, expected in ((10, 32, 2.4), (34, 62, 3.0), (64, 86, 1.8)):
            region = pixels[:, lo:hi]
            lengths = region[region[:, :, 2] > 0.5, 0]
            assert len(lengths) > 10, f"Missing {shape} strand at {lo}"
            np.testing.assert_allclose(lengths, expected, atol=0.025)
        direct[shape] = pixels

    curves.add_curves([3])
    for i in range(3):
        curves.points[12 + i].position = (8, i, 1)
    for shape, expected in direct.items():
        scene.render.hair_type = shape
        pixels, _ = render_mask(scene, directory / f"mixed-{shape}.exr")
        np.testing.assert_allclose(pixels, expected, atol=0.001, err_msg=shape)
    print("CURVE_LENGTH_INTERCEPT_OK", flush=True)


if __name__ == "__main__":
    main()
