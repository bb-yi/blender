# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify post-shading / post-NPR Final Color decals across blend modes, receivers, and linking."""

from pathlib import Path
import sys
import tempfile

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_gbuffer_output import emission_material, make_plane, make_world, material_tree, pixel, render, setup_scene


def rgb(passes, name='Combined', u=0.5, v=0.5):
    return np.array(pixel(passes, name, 'RGB', u=u, v=v))


def make_lit_receiver(name, color=(0.8, 0.8, 0.8)):
    mat = bpy.data.materials.new(name)
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (*color, 1.0)
    bsdf.inputs['Roughness'].default_value = 0.8
    bsdf.inputs['Specular IOR Level'].default_value = 0.0
    return mat


def make_final_color_decal_mat(name, color=(1.0, 0.0, 0.0), blend='MIX', use_emission=True, alpha=1.0):
    mat, tree, output = material_tree(name)
    if use_emission:
        em = tree.nodes.new('ShaderNodeEmission')
        em.inputs['Color'].default_value = (*color, 1.0)
        shader_out = em.outputs[0]
    else:
        bsdf = tree.nodes.new('ShaderNodeBsdfPrincipled')
        bsdf.inputs['Base Color'].default_value = (*color, 1.0)
        bsdf.inputs['Specular IOR Level'].default_value = 0.0
        bsdf.inputs['Emission Strength'].default_value = 0.0
        shader_out = bsdf.outputs[0]
    if alpha < 1.0:
        trans = tree.nodes.new('ShaderNodeBsdfTransparent')
        mix = tree.nodes.new('ShaderNodeMixShader')
        mix.inputs['Fac'].default_value = alpha
        tree.links.new(trans.outputs[0], mix.inputs[1])
        tree.links.new(shader_out, mix.inputs[2])
        shader_out = mix.outputs[0]
    tree.links.new(shader_out, output.inputs['Surface'])
    mat.decal_settings.target = 'FINAL_COLOR'
    mat.decal_settings.color_blend = blend
    return mat


def make_decal_obj(scene, name, mat, size=(2.0, 2.0, 1.0), location=(0.0, 0.0, 0.0)):
    obj = bpy.data.objects.new(name, None)
    scene.collection.objects.link(obj)
    obj.empty_display_type = 'DECAL'
    obj.decal_size = size
    obj.decal_material = mat
    obj.location = location
    return obj


def test_blend_modes_and_emission_pass(directory):
    scene = setup_scene()
    bpy.context.view_layer.use_pass_emit = True
    bpy.ops.object.light_add(type='SUN', rotation=(0.0, 0.0, 0.0))
    bpy.context.object.data.energy = 2.0
    receiver_mat = make_lit_receiver('WhiteReceiver', (0.9, 0.9, 0.9))
    ground = make_plane('Ground', receiver_mat, 0.0, 6.0)
    make_world(scene, (0.05, 0.1, 0.2, 1.0))

    base = render(scene, directory, 'base')
    dst = rgb(base, 'Combined')
    assert dst[0] > 0.3 and dst[1] > 0.3 and dst[2] > 0.3, dst

    decal_mat = make_final_color_decal_mat('BlendDecal', color=(0.5, 0.2, 0.4), blend='MIX')
    decal = make_decal_obj(scene, 'BlendDecal', decal_mat)
    decal.decal_opacity = 0.5

    cases = [
        ('MIX', dst * 0.5 + np.array([0.5, 0.2, 0.4]) * 0.5),
        ('ADD', dst + np.array([0.5, 0.2, 0.4]) * 0.5),
        ('MULTIPLY', dst * 0.5 + (dst * np.array([0.5, 0.2, 0.4])) * 0.5),
        ('SCREEN', dst * 0.5 + (dst + np.array([0.5, 0.2, 0.4]) -
                                np.minimum(dst, 1.0) * np.minimum(np.array([0.5, 0.2, 0.4]), 1.0)) * 0.5),
        ('SUBTRACT', np.maximum(dst - np.array([0.5, 0.2, 0.4]) * 0.5, 0.0)),
    ]
    for blend, expected in cases:
        decal_mat.decal_settings.color_blend = blend
        passes = render(scene, directory, f'blend_{blend}')
        np.testing.assert_allclose(rgb(passes, 'Combined'), expected, atol=0.01, err_msg=blend)
        # Final Color decals must NOT write to the Emission render pass.
        np.testing.assert_allclose(rgb(passes, 'Emission'), (0.0, 0.0, 0.0), atol=0.003,
                                   err_msg=f'{blend} emission pass')

    # Verify pure darkening with MULTIPLY at full opacity.
    decal.decal_opacity = 1.0
    decal_mat.decal_settings.color_blend = 'MULTIPLY'
    em = next(n for n in decal_mat.node_tree.nodes if n.type == 'EMISSION')
    em.inputs['Color'].default_value = (0.5, 0.5, 0.5, 1.0)
    dark = render(scene, directory, 'blend_multiply_dark')
    np.testing.assert_allclose(rgb(dark, 'Combined'), dst * 0.5, atol=0.01)

    # Pure black Emission(0,0,0) must stay black (no albedo fallback because no BSDF closure).
    em.inputs['Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    decal_mat.decal_settings.color_blend = 'MIX'
    black = render(scene, directory, 'blend_pure_black')
    np.testing.assert_allclose(rgb(black, 'Combined'), (0.0, 0.0, 0.0), atol=0.005)

    # Background/sky (outside receiver plane) must remain untouched.
    ground.scale = (0.4, 0.4, 1.0)
    decal.decal_size = (5.0, 5.0, 1.0)
    em.inputs['Color'].default_value = (1.0, 0.0, 0.0, 1.0)
    bg_check = render(scene, directory, 'background_untouched')
    np.testing.assert_allclose(rgb(bg_check, 'Combined', u=0.05, v=0.05), (0.05, 0.1, 0.2), atol=0.01)


def test_bsdf_fallback_and_emission_override(directory):
    scene = setup_scene()
    bpy.ops.object.light_add(type='SUN', rotation=(0.0, 0.0, 0.0))
    bpy.context.object.data.energy = 2.0
    make_plane('Ground', make_lit_receiver('Receiver', (0.1, 0.1, 0.8)), 0.0, 6.0)

    bsdf_decal_mat = make_final_color_decal_mat('BsdfFallback', color=(0.9, 0.1, 0.1),
                                                blend='MIX', use_emission=False)
    make_decal_obj(scene, 'FallbackDecal', bsdf_decal_mat)
    fallback_res = render(scene, directory, 'bsdf_fallback')
    np.testing.assert_allclose(rgb(fallback_res, 'Combined'), (0.9, 0.1, 0.1), atol=0.02)

    # Setting Emission Strength > 0 overrides the BSDF Base Color fallback.
    bsdf = next(n for n in bsdf_decal_mat.node_tree.nodes if n.type == 'BSDF_PRINCIPLED')
    bsdf.inputs['Emission Color'].default_value = (0.1, 0.9, 0.2, 1.0)
    bsdf.inputs['Emission Strength'].default_value = 1.0
    em_override = render(scene, directory, 'bsdf_emission_override')
    np.testing.assert_allclose(rgb(em_override, 'Combined'), (0.1, 0.9, 0.2), atol=0.02)


def test_receivers_npr_hybrid_sss(directory):
    scene = setup_scene()
    bpy.ops.object.light_add(type='SUN', rotation=(0.0, 0.0, 0.0))
    bpy.context.object.data.energy = 2.0
    decal_mat = make_final_color_decal_mat('GreenOverlay', color=(0.0, 1.0, 0.0), blend='MIX')
    decal = make_decal_obj(scene, 'Overlay', decal_mat)
    decal.decal_opacity = 0.5

    # 1. NPR Tree overwriting NPR Output with constant red.
    npr_mat = make_lit_receiver('NprTreeReceiver', (0.0, 0.0, 1.0))
    npr_tree = bpy.data.node_groups.new('ConstRedNPR', 'ShaderNodeTree')
    npr_out = npr_tree.nodes.new('ShaderNodeNPR_Output')
    const_red = npr_tree.nodes.new('ShaderNodeRGB')
    const_red.outputs[0].default_value = (1.0, 0.0, 0.0, 1.0)
    npr_tree.links.new(const_red.outputs[0], npr_out.inputs['Color'])
    npr_mat.node_tree.nodes['Material Output'].nprtree = npr_tree
    plane = make_plane('Receiver', npr_mat, 0.0, 6.0)
    res_npr_tree = render(scene, directory, 'recv_npr_tree')
    np.testing.assert_allclose(rgb(res_npr_tree), (0.5, 0.5, 0.0), atol=0.01)

    # 2. Principled NPR receiver.
    pnpr_mat, tree, output = material_tree('PrincipledNprReceiver')
    pnpr = tree.nodes.new('ShaderNodePrincipledNPR')
    pnpr.inputs['Base Color'].default_value = (0.0, 0.0, 1.0, 1.0)
    tree.links.new(pnpr.outputs[0], output.inputs['Surface'])
    plane.data.materials[0] = pnpr_mat
    decal.decal_opacity = 0.0
    base_pnpr = rgb(render(scene, directory, 'recv_pnpr_base'))
    decal.decal_opacity = 0.5
    res_pnpr = rgb(render(scene, directory, 'recv_pnpr'))
    np.testing.assert_allclose(res_pnpr, base_pnpr * 0.5 + np.array([0.0, 0.5, 0.0]), atol=0.02)

    # 3. Hybrid (Shader to RGB) receiver.
    hybrid_mat, tree, output = material_tree('HybridReceiver')
    bsdf = tree.nodes.new('ShaderNodeBsdfDiffuse')
    bsdf.inputs['Color'].default_value = (0.8, 0.2, 0.2, 1.0)
    s2rgb = tree.nodes.new('ShaderNodeShaderToRGB')
    em = tree.nodes.new('ShaderNodeEmission')
    tree.links.new(bsdf.outputs[0], s2rgb.inputs[0])
    tree.links.new(s2rgb.outputs['Color'], em.inputs['Color'])
    tree.links.new(em.outputs[0], output.inputs['Surface'])
    plane.data.materials[0] = hybrid_mat
    decal.decal_opacity = 0.0
    base_hybrid = rgb(render(scene, directory, 'recv_hybrid_base'))
    decal.decal_opacity = 0.5
    res_hybrid = rgb(render(scene, directory, 'recv_hybrid'))
    np.testing.assert_allclose(res_hybrid, base_hybrid * 0.5 + np.array([0.0, 0.5, 0.0]), atol=0.02)

    # 4. SSS receiver.
    sss_mat = make_lit_receiver('SssReceiver', (0.8, 0.4, 0.2))
    sss_mat.node_tree.nodes['Principled BSDF'].inputs['Subsurface Weight'].default_value = 1.0
    plane.data.materials[0] = sss_mat
    decal.decal_opacity = 0.0
    base_sss = rgb(render(scene, directory, 'recv_sss_base'))
    decal.decal_opacity = 0.5
    res_sss = rgb(render(scene, directory, 'recv_sss'))
    np.testing.assert_allclose(res_sss, base_sss * 0.5 + np.array([0.0, 0.5, 0.0]), atol=0.02)


def test_scene_color_node(directory):
    scene = setup_scene()
    receiver_mat = emission_material('TwoTone', (0.8, 0.2, 0.1, 1.0))
    left = make_plane('Left', receiver_mat, 0.0, 2.0)
    left.location.x = -1.0
    right_mat = emission_material('RightTone', (0.1, 0.6, 0.9, 1.0))
    right = make_plane('Right', right_mat, 0.0, 2.0)
    right.location.x = 1.0

    # Multiply Decal Info -> Scene Color by (0.5, 0.5, 0.5) inside the decal nodetree.
    mat, tree, output = material_tree('SceneColorDecal')
    info = tree.nodes.new('ShaderNodeDecalInfo')
    vec_math = tree.nodes.new('ShaderNodeVectorMath')
    vec_math.operation = 'SCALE'
    vec_math.inputs['Scale'].default_value = 0.5
    em = tree.nodes.new('ShaderNodeEmission')
    tree.links.new(info.outputs['Scene Color'], vec_math.inputs[0])
    tree.links.new(vec_math.outputs['Vector'], em.inputs['Color'])
    tree.links.new(em.outputs[0], output.inputs['Surface'])
    mat.decal_settings.target = 'FINAL_COLOR'
    mat.decal_settings.color_blend = 'MIX'

    decal = make_decal_obj(scene, 'SceneColorBox', mat, size=(5.0, 5.0, 1.0))
    passes = render(scene, directory, 'scene_color_box')
    np.testing.assert_allclose(rgb(passes, u=0.25), (0.4, 0.1, 0.05), atol=0.01)
    np.testing.assert_allclose(rgb(passes, u=0.75), (0.05, 0.3, 0.45), atol=0.01)

    # Also test Ortho and Screen mesh decal with Scene Color.
    source = make_plane('Source', mat, 0.0, 5.0)
    source.hide_render = True
    decal.decal_mode = 'MESH'
    decal.decal_source = source
    for proj in ('ORTHOGRAPHIC', 'SCREEN'):
        decal.decal_mesh_projection = proj
        passes = render(scene, directory, f'scene_color_{proj}')
        np.testing.assert_allclose(rgb(passes, u=0.25), (0.4, 0.1, 0.05), atol=0.01, err_msg=proj)
        np.testing.assert_allclose(rgb(passes, u=0.75), (0.05, 0.3, 0.45), atol=0.01, err_msg=proj)


def test_sort_override_and_linking(directory):
    scene = setup_scene()
    blue = (0.0, 0.0, 1.0)
    red = (1.0, 0.0, 0.0)
    green = (0.0, 1.0, 0.0)
    base_mat = emission_material('Base', (*blue, 1.0))
    left = make_plane('Left', base_mat, 0.0, 2.0)
    left.location.x = -1.0
    right = make_plane('Right', base_mat, 0.0, 2.0)
    right.location.x = 1.0

    # Shared material set to FINAL_COLOR MIX red.
    shared_mat = make_final_color_decal_mat('Shared', color=red, blend='MIX')
    d1 = make_decal_obj(scene, 'D1', shared_mat, size=(5.0, 5.0, 1.0))
    d1.decal_sort_order = 1

    # Receiver material disable.
    base_mat.decal_receive_final_color = False
    res = render(scene, directory, 'receive_disabled')
    np.testing.assert_allclose(rgb(res, u=0.25), blue, atol=0.005)
    base_mat.decal_receive_final_color = True

    # Object receives_decals disable.
    left.receives_decals = False
    res = render(scene, directory, 'object_disabled')
    np.testing.assert_allclose(rgb(res, u=0.25), blue, atol=0.005)
    np.testing.assert_allclose(rgb(res, u=0.75), red, atol=0.005)
    left.receives_decals = True

    # Decal linking include Left only.
    col = bpy.data.collections.new('OnlyLeft')
    col.objects.link(left)
    d1.light_linking.receiver_collection = col
    col.collection_objects[0].light_linking.link_state = 'INCLUDE'
    res = render(scene, directory, 'linking_include')
    np.testing.assert_allclose(rgb(res, u=0.25), red, atol=0.005)
    np.testing.assert_allclose(rgb(res, u=0.75), blue, atol=0.005)

    # Clear link and test sort_order + object override blend mode.
    d1.light_linking.receiver_collection = None
    d1.decal_opacity = 1.0
    green_mat = make_final_color_decal_mat('Green', color=green, blend='ADD')
    d2 = make_decal_obj(scene, 'D2', green_mat, size=(5.0, 5.0, 1.0))
    d2.decal_sort_order = 2
    res = render(scene, directory, 'sort_add')
    np.testing.assert_allclose(rgb(res, u=0.5), (1.0, 1.0, 0.0), atol=0.01)

    # Override D2 to MIX so green replaces red.
    d2.decal_override_final_color = True
    d2.decal_settings.target = 'FINAL_COLOR'
    d2.decal_settings.color_blend = 'MIX'
    res = render(scene, directory, 'override_mix')
    np.testing.assert_allclose(rgb(res, u=0.5), green, atol=0.01)


def test_pt_final_color_single_composite(directory):
    scene = setup_scene()
    if not scene.eevee.is_hardware_raytracing_supported:
        print('Skipping PT Final Color decal test: Vulkan ray queries are unavailable', flush=True)
        return
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = 'PATH_TRACING'
    scene.eevee.pathtracing_denoiser_backend = 'NONE'
    scene.eevee.pathtracing_use_denoise = False
    scene.eevee.pathtracing_use_sharc = False
    scene.eevee.pathtracing_debug_view = 'COMPOSITE'
    scene.eevee.taa_render_samples = 4

    base_col = np.array([0.2, 0.3, 0.4], dtype=np.float32)
    decal_col = np.array([0.4, 0.2, 0.1], dtype=np.float32)
    receiver_mat = emission_material('PTBase', (*base_col, 1.0))
    make_plane('Ground', receiver_mat, 0.0, 6.0)
    make_world(scene, (0.0, 0.0, 0.0, 1.0))

    base = render(scene, directory, 'pt_fc_base')
    dst = rgb(base, 'Combined')
    np.testing.assert_allclose(dst, base_col, atol=0.02)

    decal_mat = make_final_color_decal_mat('PTFinalColorDecal', color=tuple(decal_col), blend='ADD')
    decal = make_decal_obj(scene, 'PTFinalColorDecal', decal_mat)
    decal.decal_opacity = 0.5

    for blend, expected in (
        ('ADD', dst + decal_col * 0.5),
        ('MIX', dst * 0.5 + decal_col * 0.5),
        ('MULTIPLY', dst * 0.5 + (dst * decal_col) * 0.5),
    ):
        decal_mat.decal_settings.color_blend = blend
        passes = render(scene, directory, f'pt_fc_{blend}')
        np.testing.assert_allclose(
            rgb(passes, 'Combined'), expected, atol=0.02, err_msg=f'PT {blend}'
        )


def test_forward_receiver_skips_final_color_decal(directory):
    scene = setup_scene()
    blue = (0.0, 0.0, 1.0)
    red = (1.0, 0.0, 0.0)
    receiver_mat = emission_material('ForwardReceiver', (*blue, 1.0))
    receiver_mat.use_depth_write = False
    receiver_mat.decal_receive_final_color = True
    make_plane('ForwardGround', receiver_mat, 0.0, 6.0)

    decal_mat = make_final_color_decal_mat('ForwardSkipDecal', color=red, blend='MIX')
    make_decal_obj(scene, 'ForwardSkipDecal', decal_mat, size=(5.0, 5.0, 1.0))
    passes = render(scene, directory, 'forward_skip_fc')
    np.testing.assert_allclose(rgb(passes, 'Combined'), blue, atol=0.01)


def main(directory):
    test_blend_modes_and_emission_pass(directory)
    test_bsdf_fallback_and_emission_override(directory)
    test_receivers_npr_hybrid_sss(directory)
    test_scene_color_node(directory)
    test_sort_override_and_linking(directory)
    test_pt_final_color_single_composite(directory)
    test_forward_receiver_skips_final_color_decal(directory)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder))
    print('DECAL_FINAL_COLOR_OK', gpu.platform.backend_type_get(), flush=True)
