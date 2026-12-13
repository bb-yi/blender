# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify the shader color nodes with scene-linear renders and MaterialX export."""

from pathlib import Path
from types import SimpleNamespace
import sys

import bpy
from bl_ui import node_add_menu_shader

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, background_child, center, glsl, near, render, scene, socket


COLOR = (0.125, 0.25, 0.5, 0.625)


def color_constant(tree, rgba):
    node = tree.nodes.new('ShaderNodeRGB')
    node.outputs['Color'].default_value = rgba
    return node.outputs['Color']


def link(tree, source, node, target):
    tree.links.new(source, socket(node.inputs, target))


def check_rgba(tree, emission, source, expected, label):
    link(tree, source, emission, 'Color')
    # Eevee's half-float color target quantizes the HSV/HSL conversion results.
    near(center(render(label + '_rgb')), expected[:3], 5e-4)
    separate = tree.nodes.new('ShaderNodeSeparateColor')
    link(tree, source, separate, 'Color')
    link(tree, separate.outputs['Alpha'], emission, 'Color')
    near(center(render(label + '_alpha')), (expected[3],) * 3, 1e-5)
    tree.nodes.remove(separate)


def test_add_menu():
    for engine in ('BLENDER_EEVEE', 'CYCLES'):
        calls = {}
        menu = SimpleNamespace(
            layout=SimpleNamespace(separator=lambda: None),
            bl_label='Color',
            node_operator=lambda layout, kind, **kwargs: calls.update({kind: kwargs.get('poll', True)}),
            color_mix_node=lambda context, layout: None,
            draw_assets_for_catalog=lambda layout, label: None,
        )
        context = SimpleNamespace(engine=engine, space_data=SimpleNamespace(
            tree_type='ShaderNodeTree', shader_type='OBJECT', id_from=None))
        node_add_menu_shader.NODE_MT_shader_node_color_base.draw(menu, context)
        assert calls['ShaderNodeCombineColor'] and calls['ShaderNodeSeparateColor'], calls
        assert calls['ShaderNodeSetAlpha'] == (engine == 'BLENDER_EEVEE'), calls


def test_combine_separate():
    _, material, emission = scene()
    tree = material.node_tree
    source = color_constant(tree, COLOR)
    separate = tree.nodes.new('ShaderNodeSeparateColor')
    combine = tree.nodes.new('ShaderNodeCombineColor')
    assert combine.inputs['Alpha'].default_value == 1.0
    link(tree, source, separate, 'Color')
    for name in ('Red', 'Green', 'Blue', 'Alpha'):
        link(tree, socket(separate.outputs, name), combine, name)
    for mode in ('RGB', 'HSV', 'HSL'):
        separate.mode = combine.mode = mode
        check_rgba(tree, emission, combine.outputs['Color'], COLOR, mode.lower())


def test_nested_routing():
    _, material, emission = scene()
    tree = material.node_tree
    source = color_constant(tree, COLOR)
    target = (0.625, 0.5, 0.25, 0.125)
    mix = tree.nodes.new('ShaderNodeMix')
    mix.data_type = 'RGBA'
    mix.blend_type = 'MIX'
    socket(mix.inputs, 'Factor_Float').default_value = 0.25
    link(tree, source, mix, 'A_Color')
    link(tree, color_constant(tree, target), mix, 'B_Color')
    blended = tuple(a * 0.75 + b * 0.25 for a, b in zip(COLOR, target))
    check_rgba(tree, emission, socket(mix.outputs, 'Result_Color'), blended, 'blend')

    inner = bpy.data.node_groups.new('Alpha Inner', 'ShaderNodeTree')
    outer = bpy.data.node_groups.new('Alpha Outer', 'ShaderNodeTree')
    for group in (inner, outer):
        group.interface.new_socket(name='Color', in_out='INPUT', socket_type='NodeSocketColor')
        group.interface.new_socket(name='Color', in_out='OUTPUT', socket_type='NodeSocketColor')
    inner_in = inner.nodes.new('NodeGroupInput')
    inner_out = inner.nodes.new('NodeGroupOutput')
    reroute = inner.nodes.new('NodeReroute')
    inner.links.new(inner_in.outputs['Color'], reroute.inputs[0])
    selector = glsl(inner, 'int select_color(out bool use_color) { use_color = true; return 1; }', 'select_color')
    switch = inner.nodes.new('GeometryNodeSwitch')
    link(inner, socket(selector.outputs, 'use_color'), switch, 'Switch')
    inner.links.new(reroute.outputs[0], switch.inputs['True'])
    index = inner.nodes.new('GeometryNodeIndexSwitch')
    link(inner, selector.outputs['Result'], index, 'Index')
    inner.links.new(switch.outputs[0], index.inputs[2])
    repeat_out = inner.nodes.new('GeometryNodeRepeatOutput')
    repeat_out.repeat_items.clear()
    repeat_out.repeat_items.new('RGBA', 'Carry')
    repeat_in = inner.nodes.new('GeometryNodeRepeatInput')
    repeat_in.pair_with_output(repeat_out)
    repeat_in.inputs['Iterations'].default_value = 2
    inner.links.new(index.outputs[0], repeat_in.inputs['Carry'])
    alpha = inner.nodes.new('ShaderNodeSetAlpha')
    separate = inner.nodes.new('ShaderNodeSeparateColor')
    increment = inner.nodes.new('ShaderNodeMath')
    increment.operation = 'ADD'
    increment.inputs[1].default_value = 0.03125
    link(inner, repeat_in.outputs['Carry'], separate, 'Color')
    inner.links.new(separate.outputs['Alpha'], increment.inputs[0])
    link(inner, increment.outputs[0], alpha, 'Alpha')
    link(inner, repeat_in.outputs['Carry'], alpha, 'Color')
    inner.links.new(alpha.outputs['Color'], repeat_out.inputs['Carry'])
    inner.links.new(repeat_out.outputs['Carry'], inner_out.inputs['Color'])

    inner_node = outer.nodes.new('ShaderNodeGroup')
    inner_node.node_tree = inner
    outer_in = outer.nodes.new('NodeGroupInput')
    outer_out = outer.nodes.new('NodeGroupOutput')
    link(outer, outer_in.outputs['Color'], inner_node, 'Color')
    link(outer, inner_node.outputs['Color'], outer_out, 'Color')
    outer_node = tree.nodes.new('ShaderNodeGroup')
    outer_node.node_tree = outer
    link(tree, socket(mix.outputs, 'Result_Color'), outer_node, 'Color')
    expected = (*blended[:3], blended[3] + 0.0625)
    check_rgba(tree, emission, outer_node.outputs['Color'], expected, 'nested')

    material.name = 'Alpha Roundtrip'
    outer_node.name = 'Alpha Output Group'
    path = str(OUT / 'shader_color_alpha.blend')
    bpy.ops.wm.save_as_mainfile(filepath=path)
    output = background_child(__file__, ['--reopen', path])
    assert 'SHADER_COLOR_ALPHA_REOPEN_OK' in output.splitlines(), output


def test_cycles():
    scn, material, emission = scene()
    scn.render.engine = 'CYCLES'
    scn.cycles.device = 'CPU'
    scn.cycles.samples = 1
    scn.cycles.use_denoising = False
    tree = material.node_tree
    alpha = tree.nodes.new('ShaderNodeSetAlpha')
    alpha.inputs['Alpha'].default_value = 0.375
    link(tree, color_constant(tree, COLOR), alpha, 'Color')
    check_rgba(tree, emission, alpha.outputs['Color'], (*COLOR[:3], 1.0), 'cycles')


def test_materialx():
    from pxr import Usd, UsdShade

    _, material, _ = scene()
    tree = material.node_tree
    combine = tree.nodes.new('ShaderNodeCombineColor')
    for name, value in zip(('Red', 'Green', 'Blue', 'Alpha'), COLOR):
        combine.inputs[name].default_value = value
    alpha = tree.nodes.new('ShaderNodeSetAlpha')
    alpha.inputs['Alpha'].default_value = 0.375
    link(tree, combine.outputs['Color'], alpha, 'Color')
    separate = tree.nodes.new('ShaderNodeSeparateColor')
    link(tree, alpha.outputs['Color'], separate, 'Color')
    principled = tree.nodes.new('ShaderNodeBsdfPrincipled')
    link(tree, alpha.outputs['Color'], principled, 'Base Color')
    link(tree, separate.outputs['Alpha'], principled, 'Roughness')
    out = next(node for node in tree.nodes if node.bl_idname == 'ShaderNodeOutputMaterial')
    link(tree, principled.outputs[0], out, 'Surface')
    path = str(OUT / 'shader_color_alpha.usda')
    assert bpy.ops.wm.usd_export(filepath=path, export_materials=True,
                                 generate_materialx_network=True) == {'FINISHED'}
    stage = Usd.Stage.Open(path)
    exported, = [UsdShade.Material(prim) for prim in stage.Traverse() if prim.IsA(UsdShade.Material)]
    surface, _, _ = exported.ComputeSurfaceSource('mtlx')
    assert surface, exported
    roughness = surface.GetInput('specular_roughness')
    assert roughness.Get() == 1.0 and not roughness.HasConnectedSource(), roughness
    base_color = surface.GetInput('base_color')
    color_source, = base_color.GetValueProducingAttributes()
    color = UsdShade.Shader(color_source.GetPrim())
    assert color.GetIdAttr().Get() == 'ND_combine3_color3', color
    near(tuple(color.GetInput(f'in{i}').Get() for i in (1, 2, 3)), COLOR[:3], 1e-5)


if '--reopen' in sys.argv:
    bpy.ops.wm.open_mainfile(filepath=sys.argv[sys.argv.index('--reopen') + 1], use_scripts=False)
    tree = bpy.data.materials['Alpha Roundtrip'].node_tree
    emission = next(node for node in tree.nodes if node.bl_idname == 'ShaderNodeEmission')
    source = tree.nodes['Alpha Output Group'].outputs['Color']
    check_rgba(tree, emission, source, (0.25, 0.3125, 0.4375, 0.5625), 'reopened')
    print('SHADER_COLOR_ALPHA_REOPEN_OK', flush=True)
elif 'cycles' in sys.argv:
    test_cycles()
    print('SHADER_COLOR_ALPHA_CYCLES_OK', flush=True)
elif '--materialx' in sys.argv:
    test_materialx()
    print('SHADER_COLOR_ALPHA_MATERIALX_OK', flush=True)
else:
    test_add_menu()
    test_combine_separate()
    test_nested_routing()
    print('SHADER_COLOR_ALPHA_EEVEE_OK', flush=True)
