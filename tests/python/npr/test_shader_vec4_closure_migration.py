# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Changing the GLSL interface must preserve the implementation inside a private Closure."""

import sys
from pathlib import Path

import bpy

sys.path[:0] = [str(Path(__file__).resolve().parents[i]) for i in (0, 1)]
from bl_node_glsl_function import make_synced_glsl_callback
from material_compat_test_utils import center, glsl, near, render, scene


for modified in (False, True):
    _, material, emission = scene()
    tree = material.node_tree
    node = glsl(tree, '''/* @glsl_closure v1
*/
vec4 sample_value(vec4 p) { return vec4(0.0); }
vec3 evaluate_sample() { return sample_value(vec4(0.25, 0.5, 0.0, 0.375)).xyw; }
''', 'evaluate_sample')
    entry, exit_node, status = make_synced_glsl_callback(tree, node, 'sample_value')
    assert status == {'FINISHED'}
    tree.links.new(entry.outputs[0], exit_node.inputs[0])
    w = entry.outputs[1]
    if modified:
        scale = tree.nodes.new('ShaderNodeMath')
        scale.operation = 'MULTIPLY'
        scale.inputs[1].default_value = 2.0
        tree.links.new(w, scale.inputs[0])
        w = scale.outputs[0]
    tree.links.new(w, exit_node.inputs[1])
    tree.links.new(node.outputs[0], emission.inputs[0])
    count = len(tree.nodes)
    for mode in ('NATIVE', 'LEGACY'):
        node.interface_mode = mode
        bpy.context.view_layer.update()
        assert node.interface_mode == mode
        vector_type = 'NodeSocketVector4D' if mode == 'NATIVE' else 'NodeSocketVector'
        assert entry.outputs[0].bl_idname == exit_node.inputs[0].bl_idname == vector_type
        assert all(link.is_valid for link in tree.links)
        near(center(render(f'zone_{modified}_{mode}')), (0.25, 0.5, 0.75 if modified else 0.375))
        if not modified or mode == 'LEGACY':
            assert len(tree.nodes) == count
    other = tree.nodes.new('ShaderNodeGLSLFunction')
    other.script = node.script
    other.function_name = node.function_name
    tree.links.new(exit_node.outputs[0], other.inputs[0])
    links = len(tree.links)
    node.interface_mode = 'NATIVE'
    assert node.interface_mode == 'LEGACY' and len(tree.links) == links
    assert len(tree.nodes) == count + 1 and entry.outputs[1].is_linked
print('SHADER_VEC4_CLOSURE_MIGRATION_OK', flush=True)
