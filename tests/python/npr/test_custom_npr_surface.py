# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify ShaderNodeCustomNPRSurface:
1. Socket/mode declaration and enum switching (SOLID_GLASS, THIN_GLASS, TRANSLUCENT).
2. Direct Shading override ignores analytic lamps (SUN energy 0 vs 10) in PT (NONE, NRD_SH, DLSS_RR)
   and native EEVEE SCREEN.
3. Indirect Diffuse scales linearly with Indirect Diffuse weight (0, 1, 2) from emissive meshes
   with zero analytic SUN duplication.
4. Indirect Reflection reflects a colored emissive wall with zero analytic SUN highlight.
5. Transmission modes (SOLID_GLASS, THIN_GLASS, TRANSLUCENT) transmit background color.
6. NPR Tree + NPR Input compatibility at true 1.0 scale.
7. DLSS-RR 50% silhouette edge test: Custom NPR Surface white sphere in front of white PBR wall
   shows no black-line bleed (bot_drop < 0.02 and top_drop < 0.02).
8. Dithered NPR coverage does not add the same shading twice over an opaque receiver.
9. Reconstructed indirect lobes respect their independent gains and preserve direct shading.
10. Sparse emitter hits retain the energy of the explicitly sampled light.
11. Dithered indirect lobes with overlapping colours recombine at the expected coverage.
"""

from pathlib import Path
import tempfile

import bpy
import numpy as np


def render_exr(scene, path, w=64, h=64):
    assert bpy.ops.render.render() == {'FINISHED'}
    if scene.eevee.pathtracing_denoiser_backend == 'OIDN3':
        active = scene.eevee.pathtracing_active_denoiser_backend
        assert active == 'OIDN3', active
    bpy.data.images['Render Result'].save_render(str(path), scene=scene)
    img = bpy.data.images.load(str(path), check_existing=False)
    try:
        arr = np.array(img.pixels[:], dtype=np.float32).reshape(h, w, 4)
        assert np.all(np.isfinite(arr)), 'Non-finite pixels detected'
        return arr[:, :, :3]
    finally:
        bpy.data.images.remove(img)


def setup_scene(res=64):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = res
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'

    world = bpy.data.worlds.new('Black')
    world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0.0
    scene.world = world

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = True
    eevee.taa_render_samples = 8

    bpy.ops.object.camera_add(location=(0.0, 0.0, 3.0))
    scene.camera = bpy.context.object
    return scene, eevee


def make_custom_npr_plane(size=8.0, loc=(0.0, 0.0, 0.0)):
    bpy.ops.mesh.primitive_plane_add(size=size, location=loc)
    obj = bpy.context.object
    mat = bpy.data.materials.new('CustomNPR')
    obj.data.materials.append(mat)
    tree = mat.node_tree
    tree.nodes.clear()
    out = tree.nodes.new('ShaderNodeOutputMaterial')
    node = tree.nodes.new('ShaderNodeCustomNPRSurface')
    tree.links.new(node.outputs['Shader'], out.inputs['Surface'])
    return obj, mat, tree, node, out


def make_emissive_plane(size, loc, rot, color, strength):
    bpy.ops.mesh.primitive_plane_add(size=size, location=loc, rotation=rot)
    obj = bpy.context.object
    mat = bpy.data.materials.new('Emitter')
    mat.pt_emission_mode = 'PHYSICAL'
    obj.data.materials.append(mat)
    t = mat.node_tree
    out = t.nodes['Material Output']
    em = t.nodes.new('ShaderNodeEmission')
    em.inputs['Color'].default_value = (*color, 1.0)
    em.inputs['Strength'].default_value = strength
    t.links.new(em.outputs[0], out.inputs['Surface'])
    return obj


def center_mean(rgb):
    h, w, _ = rgb.shape
    return rgb[h // 3:2 * h // 3, w // 3:2 * w // 3, :].mean(axis=(0, 1))


def setup_rr_plane(size, backend, samples=16):
    scene, eevee = setup_scene(size)
    eevee.pathtracing_denoiser_backend = backend
    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_res_scale_mode = '67'
    eevee.taa_render_samples = samples
    _, mat, _, node, _ = make_custom_npr_plane()
    return scene, eevee, mat, node


def check_dithered_npr(exr, backend):
    """A dark opaque receiver behind a dithered NPR surface must not repeat its shading."""
    size = 256
    scene, eevee, mat, node = setup_rr_plane(size, backend, samples=32)
    scene.render.film_transparent = True
    mat.surface_render_method = 'DITHERED'
    node.inputs['Alpha'].default_value = 0.45
    node.inputs['Direct Shading'].default_value = (0.8, 0.24, 0.06, 1)
    node.inputs['Indirect Reflection'].default_value = 0
    node.inputs['Indirect Diffuse'].default_value = 1
    empty = center_mean(render_exr(scene, exr, size, size))
    bpy.ops.mesh.primitive_plane_add(size=20, location=(0, 0, -2))
    bpy.context.object.data.materials.append(bpy.data.materials.new('Opaque wall'))
    wall = center_mean(render_exr(scene, exr, size, size))
    print('CHECK_NPR_DITHER', eevee.pathtracing_active_denoiser_backend, empty, wall, flush=True)
    np.testing.assert_allclose(empty, (0.36, 0.108, 0.027), atol=0.01)
    np.testing.assert_allclose(wall, empty, atol=0.01)


def check_rr_indirect(exr, backend):
    """The reconstruction can only change indirect light. Preserve independent lobe gains."""
    size = 192
    scene, eevee, mat, node = setup_rr_plane(size, backend)
    direct = np.array([0.0, 0.125, 0.0])
    node.inputs['Direct Shading'].default_value = (*direct, 1.0)
    node.inputs['Diffuse Color'].default_value = (1, 0, 0, 1)
    node.inputs['Specular Color'].default_value = (0, 0, 1, 1)
    node.inputs['Roughness'].default_value = 0.3
    scene.world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.5, 0.5, 0.5, 1)
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 1
    for diff, spec in ((1, 1), (2, 0.5), (0, 1), (1, 0)):
        node.inputs['Indirect Diffuse'].default_value = diff
        node.inputs['Indirect Reflection'].default_value = spec
        rgb = center_mean(render_exr(scene, exr, size, size))
        print('CHECK_RR_INDIRECT', eevee.pathtracing_active_denoiser_backend, diff, spec, rgb, flush=True)
        np.testing.assert_allclose(rgb, direct + [0.5 * diff, 0, 0.5 * spec], atol=0.035)

    # Keep both primary lobes sampled for Combined and for the split sockets.
    scene.view_layers[0].use_pass_diffuse_direct = True
    node.inputs['Indirect Diffuse'].default_value = 2
    node.inputs['Indirect Reflection'].default_value = 0.5
    combined = render_exr(scene, exr, size, size)
    npr = bpy.data.node_groups.new('InspectRR', 'ShaderNodeTree')
    sockets = npr.nodes.new('ShaderNodeNPR_Input').outputs
    destination = npr.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    mat.node_tree.nodes['Material Output'].nprtree = npr
    total = np.zeros_like(combined)
    for name in ('Diffuse Direct', 'Diffuse Indirect', 'Specular Direct', 'Specular Indirect'):
        npr.links.new(sockets[name], destination)
        total += render_exr(scene, exr, size, size)
    error = np.abs(combined - total).mean(axis=(0, 1))
    print('CHECK_RR_NPR_INPUT', error, flush=True)
    assert error.max() < 0.002, error


def check_rr_emitter(exr, backend):
    """The old peak filter rejected paths that reached an emitter without explicit sampling."""
    size = 288
    scene, eevee, _, node = setup_rr_plane(size, backend)
    node.inputs['Diffuse Color'].default_value = (1, 1, 1, 1)
    node.inputs['Specular Color'].default_value = (0, 0, 0, 1)
    node.inputs['Direct Shading'].default_value = (0.125, 0, 0, 1)
    node.inputs['Indirect Diffuse'].default_value = 1
    node.inputs['Indirect Reflection'].default_value = 0
    lamp = make_emissive_plane(2, (0.1, 0, 4), (np.pi, 0, 0), (0, 0.6, 1), 2)
    lamp.visible_shadow = False
    reference = center_mean(render_exr(scene, exr, size, size))
    assert reference[2] > 0.12, reference
    eevee.pathtracing_use_neeat = False
    for reuse in (False, True):
        eevee.pathtracing_use_restir_gi = reuse
        actual = center_mean(render_exr(scene, exr, size, size))
        print('CHECK_RR_EMITTER', eevee.pathtracing_active_denoiser_backend, reuse, reference, actual, flush=True)
        np.testing.assert_allclose(actual[0], 0.125, atol=0.001)
        np.testing.assert_allclose(actual[1:], reference[1:], atol=0.015)


def check_rr_dithered_split(exr, backend):
    """Overlapping lobe colours must add back to Combined and follow coverage only once."""
    size = 192
    scene, eevee, mat, node = setup_rr_plane(size, backend)
    eevee.pathtracing_render_scale = '75'
    if backend == 'DLSS_RR':
        eevee.pathtracing_dlss_preset = 'F'
    scene.render.film_transparent = True
    mat.surface_render_method = 'DITHERED'
    node.inputs['Direct Shading'].default_value = (0.0625, 0, 0, 1)
    node.inputs['Diffuse Color'].default_value = (0.55, 0.55, 0.55, 1)
    node.inputs['Specular Color'].default_value = (0.25, 0.25, 0.25, 1)
    node.inputs['Roughness'].default_value = 0.55
    node.inputs['Indirect Diffuse'].default_value = 2
    node.inputs['Indirect Reflection'].default_value = 0.5
    lamp = make_emissive_plane(1.3, (0.45, 0, 4), (np.pi, 0, 0), (0, 0.2, 1), 8)
    lamp.visible_shadow = False

    opaque = center_mean(render_exr(scene, exr, size, size))
    alpha = 0.35
    node.inputs['Alpha'].default_value = alpha
    combined = center_mean(render_exr(scene, exr, size, size))
    npr = bpy.data.node_groups.new('DitheredRR', 'ShaderNodeTree')
    sockets = npr.nodes.new('ShaderNodeNPR_Input').outputs
    destination = npr.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    mat.node_tree.nodes['Material Output'].nprtree = npr
    npr.links.new(sockets['Diffuse Indirect'], destination)
    diffuse = center_mean(render_exr(scene, exr, size, size))
    npr.links.new(sockets['Specular Indirect'], destination)
    specular = center_mean(render_exr(scene, exr, size, size))
    print('CHECK_RR_DITHERED_SPLIT', eevee.pathtracing_active_denoiser_backend,
          opaque, combined, diffuse, specular, flush=True)
    assert diffuse[2] > 0.06 and specular[2] > 0.01, (diffuse, specular)
    np.testing.assert_allclose(combined, opaque * alpha, atol=0.005)
    np.testing.assert_allclose(combined, diffuse + specular + [0.0625 * alpha, 0, 0], atol=0.002)


def check_glass_reflection(exr):
    scene, eevee = setup_scene()
    eevee.taa_render_samples = 32
    _, _, _, node, _ = make_custom_npr_plane()
    node.inputs['Indirect Diffuse'].default_value = 0.0
    node.inputs['Diffuse Color'].default_value = (0, 0, 0, 1)
    node.inputs['Specular Color'].default_value = (1, 1, 1, 1)
    node.inputs['Roughness'].default_value = 0.01
    # Red reaches the camera by reflection only, green by transmission only.
    front = make_emissive_plane(6, (0, 0, 4.5), (np.pi, 0, 0), (1, 0, 0), 0.01)
    front.visible_shadow = False
    make_emissive_plane(20, (0, 0, -3), (0, 0, 0), (0, 1, 0), 0.01)
    for mode in ('SOLID_GLASS', 'THIN_GLASS'):
        node.transmission_mode = mode
        for transmission in (1.0, 0.5):
            node.inputs['Transmission'].default_value = transmission
            for gain in (0.5, 1.0, 2.0):
                node.inputs['Indirect Reflection'].default_value = gain
                rgb = center_mean(render_exr(scene, exr))
                print('CHECK_GLASS', mode, transmission, gain, rgb, flush=True)
                np.testing.assert_allclose(rgb, (0.01 * gain, 0.01 * transmission, 0), atol=0.0002)


def run(temp_dir):
    exr = temp_dir / 'out.exr'

    # 1. Node declaration & transmission_mode switching.
    scene, eevee = setup_scene(64)
    plane, mat, tree, node, out = make_custom_npr_plane()
    assert node.transmission_mode == 'SOLID_GLASS'
    assert node.inputs['IOR'].enabled
    assert node.inputs['Transmission Roughness'].enabled
    node.transmission_mode = 'THIN_GLASS'
    assert node.inputs['IOR'].enabled
    node.transmission_mode = 'TRANSLUCENT'
    assert 'IOR' not in node.inputs
    assert 'Transmission Roughness' not in node.inputs
    node.transmission_mode = 'SOLID_GLASS'
    assert 'IOR' in node.inputs
    assert 'Transmission Roughness' in node.inputs
    print('CHECK_1_DECLARE_OK', flush=True)

    # A muted surface bypasses Alpha and passes only Direct Shading to Material Output.
    direct = tree.nodes.new('ShaderNodeRGB')
    direct.outputs[0].default_value = (0.25, 0.5, 0.75, 1)
    tree.links.new(direct.outputs[0], node.inputs['Direct Shading'])
    node.inputs['Alpha'].default_value = 0.0
    for method in ('SCREEN', 'PATH_TRACING'):
        eevee.ray_tracing_method = method
        for muted in (False, True, False):
            node.mute = muted
            color = center_mean(render_exr(scene, exr))
            expected = (0.25, 0.5, 0.75) if muted else (0, 0, 0)
            np.testing.assert_allclose(color, expected, atol=0.015, err_msg=f'{method} mute={muted}')
    tree.nodes.remove(direct)
    # Only Custom NPR Surface supplies a color when its bypass has no upstream link.
    other = tree.nodes.new('ShaderNodeBsdfDiffuse')
    other.inputs['Color'].default_value = (1, 0, 0, 1)
    other.mute = True
    for method in ('SCREEN', 'PATH_TRACING'):
        eevee.ray_tracing_method = method
        node.mute = True
        for rgb in ((0.25, 0.5, 0.75), (0.75, 0.125, 0.25)):
            node.inputs['Direct Shading'].default_value = (*rgb, 1)
            np.testing.assert_allclose(center_mean(render_exr(scene, exr)), rgb, atol=0.015)
        node.mute = False
        np.testing.assert_allclose(center_mean(render_exr(scene, exr)), 0, atol=0.015)
        tree.links.new(other.outputs[0], out.inputs['Surface'])
        np.testing.assert_allclose(center_mean(render_exr(scene, exr)), 0, atol=0.015)
        tree.links.new(node.outputs[0], out.inputs['Surface'])
    tree.nodes.remove(other)
    node.inputs['Alpha'].default_value = 1.0
    print('CHECK_DIRECT_MUTE_OK', flush=True)

    # 2. Direct Shading override: SUN 0 vs 10 must produce identical (0.3, 0.5, 0.7).
    node.inputs['Direct Shading'].default_value = (0.3, 0.5, 0.7, 1.0)
    node.inputs['Diffuse Color'].default_value = (0.8, 0.8, 0.8, 1.0)
    node.inputs['Indirect Diffuse'].default_value = 0.0
    node.inputs['Indirect Reflection'].default_value = 0.0
    node.inputs['Transmission'].default_value = 0.0
    bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 5.0))
    sun = bpy.context.object
    sun.data.angle = 0.0
    target = np.array([0.3, 0.5, 0.7], dtype=np.float32)

    for method, backend, denoise in [
        ('SCREEN', 'NONE', False),
        ('PATH_TRACING', 'NONE', False),
        ('PATH_TRACING', 'NRD_SH', True),
        ('PATH_TRACING', 'DLSS_RR', True),
    ]:
        eevee.ray_tracing_method = method
        eevee.pathtracing_denoiser_backend = backend
        eevee.pathtracing_use_denoise = denoise
        vals = {}
        for energy in (0.0, 10.0):
            sun.data.energy = energy
            vals[energy] = center_mean(render_exr(scene, exr))
        print(f'CHECK_2_DIRECT {method:12s} {backend:7s} E0={vals[0.0]} E10={vals[10.0]}', flush=True)
        np.testing.assert_allclose(vals[0.0], target, atol=0.015)
        np.testing.assert_allclose(vals[10.0], target, atol=0.015)

    # 3. Indirect Diffuse scales linearly with emissive mesh and ignores analytic SUN.
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_denoiser_backend = 'NONE'
    eevee.pathtracing_use_denoise = False
    emitter = make_emissive_plane(6.0, (0.0, 0.0, 4.5), (np.pi, 0.0, 0.0), (1.0, 0.5, 0.25), 4.0)
    emitter.visible_shadow = False
    sun.data.energy = 10.0
    node.inputs['Direct Shading'].default_value = (0.0, 0.0, 0.0, 1.0)
    ind_vals = {}
    for w in (0.0, 1.0, 2.0):
        node.inputs['Indirect Diffuse'].default_value = w
        ind_vals[w] = center_mean(render_exr(scene, exr))
    print(f'CHECK_3_IND_DIFF w0={ind_vals[0.0]} w1={ind_vals[1.0]} w2={ind_vals[2.0]}', flush=True)
    np.testing.assert_allclose(ind_vals[0.0], 0.0, atol=1e-4)
    assert ind_vals[1.0][0] > 0.3, ind_vals[1.0]
    np.testing.assert_allclose(ind_vals[2.0], ind_vals[1.0] * 2.0, rtol=0.05, atol=0.01)

    # 4. Indirect Reflection reflects emissive wall with zero SUN highlight.
    node.inputs['Indirect Diffuse'].default_value = 0.0
    node.inputs['Diffuse Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    node.inputs['Specular Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    node.inputs['Roughness'].default_value = 0.01
    node.inputs['Indirect Reflection'].default_value = 1.0
    emitter.location = (0.0, 0.0, 4.5)
    refl_on = center_mean(render_exr(scene, exr))
    node.inputs['Indirect Reflection'].default_value = 0.0
    refl_off = center_mean(render_exr(scene, exr))
    print(f'CHECK_4_IND_REFL on={refl_on} off={refl_off}', flush=True)
    assert refl_on[0] > 2.5 and refl_on[0] > refl_on[2] * 3.0, refl_on
    np.testing.assert_allclose(refl_off, 0.0, atol=1e-4)

    # 5. Transmission modes (SOLID_GLASS, THIN_GLASS, TRANSLUCENT) transmit background wall.
    emitter.hide_render = True
    sun.data.energy = 0.0
    bg_wall = make_emissive_plane(20.0, (0.0, 0.0, -3.0), (0.0, 0.0, 0.0), (0.2, 0.9, 0.4), 2.0)
    node.inputs['Indirect Reflection'].default_value = 0.0
    node.inputs['Diffuse Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    node.inputs['Transmission'].default_value = 1.0
    node.inputs['Transmission Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    node.inputs['Transmission Roughness'].default_value = 0.0
    node.inputs['IOR'].default_value = 1.05
    for mode in ('SOLID_GLASS', 'THIN_GLASS', 'TRANSLUCENT'):
        node.transmission_mode = mode
        tval = center_mean(render_exr(scene, exr))
        print(f'CHECK_5_TRANSMISSION {mode:11s} {tval}', flush=True)
        assert tval[1] > 0.8 and tval[1] > tval[0] * 2.5, (mode, tval)
    bpy.data.objects.remove(bg_wall, do_unlink=True)

    # 6. NPR Tree + NPR Input compatibility at true 1.0 scale.
    emitter.hide_render = False
    node.transmission_mode = 'SOLID_GLASS'
    node.inputs['Transmission'].default_value = 0.0
    node.inputs['Direct Shading'].default_value = (0.25, 0.35, 0.45, 1.0)
    node.inputs['Diffuse Color'].default_value = (0.8, 0.8, 0.8, 1.0)
    node.inputs['Indirect Diffuse'].default_value = 1.0
    node.inputs['Indirect Reflection'].default_value = 0.5
    npr = bpy.data.node_groups.new('InspectCustomNPR', 'ShaderNodeTree')
    nin = npr.nodes.new('ShaderNodeNPR_Input')
    nout = npr.nodes.new('ShaderNodeNPR_Output')
    out.nprtree = npr
    ch = {}
    for name in ('Diffuse Direct', 'Diffuse Indirect', 'Specular Indirect'):
        npr.links.new(nin.outputs[name], nout.inputs['Color'])
        ch[name] = center_mean(render_exr(scene, exr))
    print(f'CHECK_6_NPR_INPUT {ch}', flush=True)
    np.testing.assert_allclose(ch['Diffuse Direct'], [0.25, 0.35, 0.45], atol=0.015)
    assert ch['Diffuse Indirect'][0] > 0.3, ch['Diffuse Indirect']
    assert ch['Specular Indirect'][0] > 0.8, ch['Specular Indirect']

    # 7. DLSS-RR 50% zero black-line proof with Custom NPR Surface (no Mix 0.01 needed!).
    res = 256
    scene2, eevee2 = setup_scene(res)
    scene2.camera.location = (0.0, -5.0, 0.2)
    scene2.camera.rotation_euler = (np.pi / 2.0, 0.0, 0.0)
    scene2.camera.data.lens = 50.0
    scene2.world.node_tree.nodes['Background'].inputs['Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    scene2.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 1.0

    bpy.ops.mesh.primitive_plane_add(size=40.0, location=(0.0, 20.0, 0.0), rotation=(np.pi / 2.0, 0.0, 0.0))
    wall = bpy.context.object
    wmat = bpy.data.materials.new('WhiteWall')
    wall.data.materials.append(wmat)
    wb = wmat.node_tree.nodes['Principled BSDF']
    wb.inputs['Base Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    wb.inputs['Roughness'].default_value = 1.0
    wb.inputs['Specular IOR Level'].default_value = 0.0

    bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=1.0, location=(0.0, 0.0, 0.2))
    sp = bpy.context.object
    sp.visible_shadow = False
    smat = bpy.data.materials.new('WhiteCustomNPR')
    sp.data.materials.append(smat)
    st = smat.node_tree
    st.nodes.clear()
    sout = st.nodes.new('ShaderNodeOutputMaterial')
    sn = st.nodes.new('ShaderNodeCustomNPRSurface')
    sn.inputs['Direct Shading'].default_value = (1.0, 1.0, 1.0, 1.0)
    sn.inputs['Diffuse Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    sn.inputs['Indirect Diffuse'].default_value = 0.0
    sn.inputs['Indirect Reflection'].default_value = 0.0
    st.links.new(sn.outputs['Shader'], sout.inputs['Surface'])

    eevee2.pathtracing_denoiser_backend = 'DLSS_RR'
    eevee2.pathtracing_use_denoise = True
    eevee2.pathtracing_res_scale_mode = '50'
    for spp in (1, 16):
        eevee2.taa_render_samples = spp
        rgb = render_exr(scene2, exr, res, res)
        col = rgb[:, res // 2 - 4:res // 2 + 4, :].mean(axis=(1, 2))
        bg_v = float(np.median(col[5:25]))
        bot_drop = max(0.0, bg_v - float(col[30:90].min()))
        top_drop = max(0.0, bg_v - float(col[160:220].min()))
        print(f'CHECK_7_DLSS_RR_50 spp={spp:2d} bg={bg_v:.4f} bot_drop={bot_drop:.4f} top_drop={top_drop:.4f}', flush=True)
        assert bot_drop < 0.02, (spp, bot_drop)
        assert top_drop < 0.02, (spp, top_drop)

    backends = ['DLSS_RR']
    if 'OIDN3' in bpy.context.scene.eevee.bl_rna.properties['pathtracing_denoiser_backend'].enum_items:
        backends.append('OIDN3')
    for backend in backends:
        check_dithered_npr(exr, backend)
        check_rr_indirect(exr, backend)
        check_rr_emitter(exr, backend)
        check_rr_dithered_split(exr, backend)
    check_glass_reflection(exr)
    print('CUSTOM_NPR_SURFACE_OK', flush=True)


with tempfile.TemporaryDirectory() as tmp:
    run(Path(tmp))
