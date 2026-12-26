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
    print("CURVE_LENGTH_INTERCEPT_OK", flush=True)


if __name__ == "__main__":
    main()
