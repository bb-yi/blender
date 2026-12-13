# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Round-trip typed shader closures through both the zone and GPU callback interface."""

import sys
from pathlib import Path

import bpy

sys.path[:0] = [str(Path(__file__).resolve().parents[i]) for i in (0, 1)]
from bl_node_glsl_function import make_synced_glsl_callback, run_glsl_node_operator
from material_compat_test_utils import OUT, center, glsl, near, render, scene


_, material, emission = scene()
tree = material.node_tree
types = {
    'int': ('Int', '-16777217'), 'uint': ('IntUnsigned', '4294967295u'),
    'bool': ('Bool', 'true'), 'vec2': ('Vector2D', 'vec2(0.25, 0.75)'),
    'vec4': ('Vector4D', 'vec4(1, 2, 3, 4)'),
    'mat2': ('Matrix', 'mat2(1, 2, 3, 4)'),
    'mat3': ('Matrix', 'mat3(1, 2, 3, 4, 5, 6, 7, 8, 9)'),
    'mat4': ('Matrix', 'mat4(2.0)'),
}
for prefix, socket_type, lanes in (
        ('i', 'IntVector', ('16777217', '-16777217', '2147483647', '(-2147483647 - 1)')),
        ('u', 'IntVectorUnsigned', ('4294967295u', '2147483648u', '16777217u', '42u')),
        ('b', 'BoolVector', ('true', 'false', 'false', 'true'))):
    for n in (2, 3, 4):
        kind = f'{prefix}vec{n}'
        types[kind] = (f'{socket_type}{n}D', f"{kind}({', '.join(lanes[:n])})")

helpers, checks = [], []
for i, (kind, (_, value)) in enumerate(types.items()):
    helpers.append(f'''/* @glsl_closure v1
*/
{kind} relay{i}({kind} v) {{ return {kind}(0); }}''')
    checks.append(f'(relay{i}({value}) == {value})')
source = '\n'.join(helpers) + '\nfloat test_relay() { return (' + ' && '.join(checks) + ') ? 0.75 : 0.125; }'
node = glsl(tree, source, 'test_relay')
node.interface_mode = 'NATIVE'
node.name = 'Callback'
bpy.context.view_layer.update()
assert node.parse_status == 'READY', node.error_message
for i, (kind, (suffix, _)) in enumerate(types.items()):
    entry, exit_node, result = make_synced_glsl_callback(tree, node, f'relay{i}')
    assert result == {'FINISHED'}, kind
    entry.name = 'Entry ' + kind
    exit_node.name = 'Exit ' + kind
    assert entry.outputs[0].bl_idname == exit_node.inputs[0].bl_idname == 'NodeSocket' + suffix, (
        kind, entry.outputs[0].bl_idname, exit_node.inputs[0].bl_idname)
    tree.links.new(entry.outputs[0], exit_node.inputs[0])
    if kind == 'uvec4':
        evaluate = tree.nodes.new('NodeEvaluateClosure')
        tree.links.new(exit_node.outputs['Closure'], evaluate.inputs['Closure'])
        bpy.context.view_layer.update()
        assert run_glsl_node_operator(evaluate, tree, bpy.ops.node.sockets_sync) == {'FINISHED'}
        assert evaluate.inputs[1].bl_idname == evaluate.outputs[0].bl_idname == 'NodeSocket' + suffix
tree.links.new(node.outputs[0], emission.inputs['Color'])
path = str(OUT / 'typed-closure.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
tree = bpy.data.materials['Probe'].node_tree
for kind, (suffix, _) in types.items():
    assert tree.nodes['Entry ' + kind].outputs[0].bl_idname == 'NodeSocket' + suffix, kind
    assert tree.nodes['Exit ' + kind].inputs[0].bl_idname == 'NodeSocket' + suffix, kind
near(center(render('closure_connected')), (0.75,) * 3)
link = tree.nodes['Callback'].inputs['relay0'].links[0]
link.is_muted = True
near(center(render('closure_muted')), (0.125,) * 3)
link.is_muted = False
near(center(render('closure_reconnected')), (0.75,) * 3)
print('SHADER_NUMERIC_CLOSURE_OK', flush=True)
