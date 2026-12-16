# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check the projector cut on a plane independently of the projection UV border."""

from math import radians
from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import setup_scene, make_plane, render

scene = setup_scene()
bpy.context.view_layer.use_pass_emit = True
make_plane('Ground', bpy.data.materials.new('Base'), 0, 6)
bpy.ops.object.empty_add(type='DECAL')
decal = bpy.context.object
decal.decal_size = (3.6, 3.4, 1.2)
material = bpy.data.materials.new('Distance')
decal.decal_material = material
tree = material.node_tree
info = tree.nodes.new('ShaderNodeDecalInfo')
emission = tree.nodes.new('ShaderNodeEmission')
tree.links.new(emission.outputs[0], tree.nodes['Material Output'].inputs[0])
tree.links.new(info.outputs['Surface Edge Distance'], emission.inputs[0])

with tempfile.TemporaryDirectory() as folder:
    for name, angle, scale, z, width, height in (
            ('parallel', 0, (1, 1, 1), 0.5999, 1.8, 1.7),
            ('tilted', 30, (1, 1, 1), 0, 1.2, 1.7),
            ('mirrored', -30, (-1.5, 0.5, 0.75), 0, 0.9, 0.85),
            ('grazing', 89, (1, 1, 1), 0, 0.60009, 1.7)):
        decal.location.z = z
        decal.scale = scale
        decal.rotation_euler.y = radians(angle)
        passes = render(scene, Path(folder), name)
        x = np.abs(passes['Position']['X'])
        y = np.abs(passes['Position']['Y'])
        expected = np.maximum(0, np.minimum(width - x, height - y))
        np.testing.assert_allclose(passes['Emission']['R'], expected, atol=0.006, err_msg=name)
print('Decal edge distance passed', gpu.platform.backend_type_get())
