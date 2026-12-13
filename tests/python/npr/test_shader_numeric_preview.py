# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Preview every numeric width directly on Surface, with GPU and folded inputs."""

from pathlib import Path
import sys

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
surface = emission.outputs[0].links[0].to_socket


def preview(output, expected, label):
    link = tree.links.new(output, surface)
    bpy.context.view_layer.update()
    assert link.is_valid, (label, output.bl_idname)
    actual = center(render(label))
    print(label, actual, flush=True)
    near(actual, expected)


for base, prefix, lanes in [('float', '', (0.125, 0.5, 0.75, 0.25)),
                            ('int', 'i', (1, 2, 3, 4)), ('uint', 'u', (2, 3, 1, 4)),
                            ('bool', 'b', (True, False, True, False))]:
    for width in range(1, 5):
        kind = base if width == 1 else f'{prefix}vec{width}'
        values = lanes[:width]
        args = ', '.join(str(v).lower() + ('u' if base == 'uint' else '') for v in values)
        function = 'show_' + kind
        source = glsl(tree, f'{kind} {function}() {{ return {kind}({args}); }}', function)
        source.interface_mode = 'NATIVE'
        assert source.parse_status == 'READY', source.error_message
        rgb = values * 3 if width == 1 else (values + (0,))[:3]
        preview(source.outputs[0], rgb, 'gpu_' + kind)
        folded = tree.nodes.new('ShaderNodeSwizzle')
        folded.input_type = kind.upper()
        folded.mask = 'xyzw'[:width]
        folded.inputs[0].default_value = values[0] if width == 1 else values
        preview(folded.outputs[0], rgb, 'folded_' + kind)

color = tree.nodes.new('ShaderNodeRGB')
color.outputs[0].default_value = (0.125, 0.5, 0.75, 0.25)
preview(color.outputs[0], (0.125, 0.5, 0.75), 'color')
matrix = tree.nodes.new('FunctionNodeCombineMatrix')
link = tree.links.new(matrix.outputs[0], surface)
bpy.context.view_layer.update()
assert not link.is_valid
print('SHADER_NUMERIC_PREVIEW_OK', flush=True)
