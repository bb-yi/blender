# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify Milestone M4 EEVEE Path Tracing features on Vulkan (ReSTIR PT-E Stage C2):
1. Indirect-only bounce room (RPTE ON vs OFF across NONE, NRD_SH, DLSS_RR):
   - Zero NaN/Inf, warm red indirect color-bleed on back wall (R > B * 1.4, R > 0.01).
   - Unbiased energy ratio at 8 spp NONE: 0.50 <= mean_on / mean_off <= 1.90.
   - Noise/variance reduction at 2 spp NONE after 4 frames: std_on < std_off * 0.95.
2. Hard camera cut reset (RPTE ON + Sequence Render System FAST_AI):
   - Frame 2 red-dominant (R > B * 1.6), Frame 3 immediately blue-dominant (B > R * 1.6).
3. Coexistence with Shadow Catcher (film_transparent ON) and Custom NPR Surface
   under NONE and DLSS_RR.
"""

import os
from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np


def parse_output_dir():
    if '--' in sys.argv:
        args = sys.argv[sys.argv.index('--') + 1:]
        if '--output-dir' in args:
            idx = args.index('--output-dir')
            if idx + 1 < len(args):
                out = Path(args[idx + 1])
                out.mkdir(parents=True, exist_ok=True)
                return out
    env = os.environ.get('BLENDER_TEST_OUTPUT_DIR')
    if env:
        out = Path(env)
        out.mkdir(parents=True, exist_ok=True)
        return out
    return Path(tempfile.mkdtemp(prefix='pt_m4_verify_'))


def load_exr_rgba(path, expected_w=None, expected_h=None):
    img = bpy.data.images.load(str(path), check_existing=False)
    try:
        w, h = img.size[0], img.size[1]
        if expected_w is not None:
            assert w == expected_w and h == expected_h, f'Expected {expected_w}x{expected_h}, got {w}x{h}'
        arr = np.array(img.pixels[:], dtype=np.float32).reshape(h, w, 4)
        assert np.all(np.isfinite(arr)), f'Non-finite pixels in {path}'
        return arr
    finally:
        bpy.data.images.remove(img)


def render_single_exr(scene, path):
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=False) == {'FINISHED'}
    bpy.data.images['Render Result'].save_render(str(path), scene=scene)
    return load_exr_rgba(path, scene.render.resolution_x, scene.render.resolution_y)


def base_scene(w=192, h=192, samples=4, denoiser='NONE', denoise=False, use_rpte=True):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = w
    scene.render.resolution_y = h
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'

    world = bpy.data.worlds.new('World')
    world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.0, 0.0, 0.0, 1.0)
    world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0.0
    scene.world = world

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_denoiser_backend = denoiser
    eevee.pathtracing_use_denoise = denoise
    eevee.pathtracing_use_restir_gi = use_rpte
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = True
    eevee.pathtracing_use_sss = False
    eevee.pathtracing_debug_view = 'COMPOSITE'
    eevee.taa_render_samples = samples
    eevee.pathtracing_max_bounces = 4
    return scene, eevee


def make_principled_mat(name, color, roughness=0.9, metallic=0.0):
    mat = bpy.data.materials.new(name)
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (*color, 1.0)
    bsdf.inputs['Roughness'].default_value = roughness
    bsdf.inputs['Metallic'].default_value = metallic
    return mat


def make_emissive_mat(name, color, strength=3.0):
    mat = bpy.data.materials.new(name)
    mat.pt_emission_mode = 'PHYSICAL'
    t = mat.node_tree
    t.nodes.clear()
    out = t.nodes.new('ShaderNodeOutputMaterial')
    em = t.nodes.new('ShaderNodeEmission')
    em.inputs['Color'].default_value = (*color, 1.0)
    em.inputs['Strength'].default_value = strength
    t.links.new(em.outputs[0], out.inputs['Surface'])
    return mat


def build_indirect_box(origin_x=0.0, accent_color=(0.9, 0.1, 0.08), samples=4, denoiser='NONE', denoise=False, use_rpte=True):
    scene, eevee = base_scene(160, 160, samples=samples, denoiser=denoiser, denoise=denoise, use_rpte=use_rpte)
    add_room(origin_x, accent_color)
    bpy.ops.object.camera_add(location=(origin_x, -1.8, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    return scene, eevee


def add_room(cx, accent_color, tag='Room', back_color=(0.8, 0.8, 0.8), accent_rough=0.95, accent_spec=0.5, spot_energy=800.0):
    back_mat = make_principled_mat(f'{tag}_Back', back_color, roughness=0.95)
    white = make_principled_mat(f'{tag}_White', (0.8, 0.8, 0.8), roughness=0.95)
    accent = make_principled_mat(f'{tag}_Accent', accent_color, roughness=accent_rough)
    if 'Specular IOR Level' in accent.node_tree.nodes['Principled BSDF'].inputs:
        accent.node_tree.nodes['Principled BSDF'].inputs['Specular IOR Level'].default_value = accent_spec

    # Closed matte box [-2, 2] x [-2, 2] x [-2, 2] centered at (cx, 0, 0).
    walls = (
        ('Back', (cx, 2.0, 0.0), (np.pi / 2, 0.0, 0.0), back_mat),
        ('Front', (cx, -2.0, 0.0), (-np.pi / 2, 0.0, 0.0), white),
        ('Left', (cx - 2.0, 0.0, 0.0), (0.0, np.pi / 2, 0.0), accent),
        ('Right', (cx + 2.0, 0.0, 0.0), (0.0, -np.pi / 2, 0.0), white),
        ('Floor', (cx, 0.0, -2.0), (0.0, 0.0, 0.0), white),
        ('Ceil', (cx, 0.0, 2.0), (np.pi, 0.0, 0.0), white),
    )
    for wname, loc, rot, mat in walls:
        bpy.ops.mesh.primitive_plane_add(size=4.0, location=loc, rotation=rot)
        obj = bpy.context.object
        obj.name = f'{tag}_{wname}'
        obj.data.materials.append(mat)

    # Narrow-beam SPOT aimed directly at the colored left wall (zero direct light hits back wall).
    bpy.ops.object.light_add(type='SPOT', location=(cx + 0.5, 0.0, 0.2), rotation=(0.0, np.pi / 2, 0.0))
    spot = bpy.context.object
    spot.name = f'{tag}_Spot'
    spot.data.energy = spot_energy
    spot.data.spot_size = np.radians(50.0)
    spot.data.spot_blend = 0.2
    spot.data.shadow_soft_size = 0.1


def test_1_indirect_room_rpte(out_dir):
    print('\n=== TEST 1: Indirect-Only Bounce Room (RPTE ON vs OFF) ===', flush=True)
    # 1a. Energy parity at 8 spp NONE.
    mean_vals = {}
    for flag, label in ((False, 'OFF'), (True, 'ON')):
        scene, _ = build_indirect_box(0.0, (0.9, 0.1, 0.08), samples=8, denoiser='NONE', denoise=False, use_rpte=flag)
        rgba = render_single_exr(scene, out_dir / f'rpte_box_8spp_{label}.exr')
        roi = rgba[56:104, 56:104, :3]
        rgb_m = roi.mean(axis=(0, 1))
        mean_vals[label] = float(rgb_m.mean())
        print(f'  BOX_8SPP RPTE_{label:3s}: roi_mean_rgb={rgb_m.round(4)} mean={mean_vals[label]:.4f} std={float(roi.mean(axis=2).std()):.4f}', flush=True)
        assert rgb_m[0] > rgb_m[2] * 1.4 and rgb_m[0] > 0.01, f'RPTE_{label}: expected warm red bounce, got {rgb_m}'

    ratio = mean_vals['ON'] / max(mean_vals['OFF'], 1e-6)
    print(f'  ENERGY_RATIO (ON/OFF @ 8spp NONE): {ratio:.3f}', flush=True)
    assert 0.50 <= ratio <= 1.90, f'RPTE energy ratio out of [0.50, 1.90]: {ratio:.3f}'

    # 1b. Temporal+Spatial variance reduction at 2 spp NONE after 4 frames.
    std_vals = {}
    for flag, label in ((False, 'OFF'), (True, 'ON')):
        scene, eevee = build_indirect_box(0.0, (0.9, 0.1, 0.08), samples=2, denoiser='NONE', denoise=False, use_rpte=flag)
        scene.frame_start = 1
        scene.frame_end = 4
        eevee.pathtracing_seq_enable = True
        eevee.pathtracing_seq_mode = 'FAST_AI'
        eevee.pathtracing_seq_samples = 2
        eevee.pathtracing_seq_warmup = 0
        sub_dir = out_dir / f'rpte_var_{label}'
        sub_dir.mkdir(parents=True, exist_ok=True)
        scene.render.filepath = str(sub_dir / 'frame_')
        assert bpy.ops.render.render(animation=True) == {'FINISHED'}
        rgba4 = load_exr_rgba(sub_dir / 'frame_0004.exr', 160, 160)
        roi4 = rgba4[56:104, 56:104, :3]
        std_vals[label] = float(roi4.mean(axis=2).std())
        print(f'  BOX_2SPP_F4 RPTE_{label:3s}: roi_mean_rgb={roi4.mean(axis=(0,1)).round(4)} std={std_vals[label]:.4f}', flush=True)
    print(f'  STD_RATIO (ON/OFF @ 2spp f4 NONE): {std_vals["ON"] / max(std_vals["OFF"], 1e-6):.3f}', flush=True)
    assert std_vals['ON'] < std_vals['OFF'] * 0.95, (
        f'Expected RPTE variance reduction (<0.95x), got {std_vals["ON"]:.4f} vs {std_vals["OFF"]:.4f}'
    )

    # 1c. NRD_SH and DLSS_RR backends with RPTE ON.
    for denoiser in ('NRD_SH', 'DLSS_RR'):
        scene, _ = build_indirect_box(0.0, (0.9, 0.1, 0.08), samples=4, denoiser=denoiser, denoise=True, use_rpte=True)
        rgba = render_single_exr(scene, out_dir / f'rpte_box_{denoiser}.exr')
        rgb_m = rgba[56:104, 56:104, :3].mean(axis=(0, 1))
        print(f'  BOX_4SPP {denoiser:7s} RPTE_ON: roi_mean_rgb={rgb_m.round(4)}', flush=True)
        assert rgb_m[0] > rgb_m[2] * 1.4 and rgb_m[0] > 0.01, f'{denoiser}: expected red bounce, got {rgb_m}'


def test_2_hard_cut_reset(out_dir):
    print('\n=== TEST 2: RPTE Hard Camera Cut Reset (Red Room -> Blue Room) ===', flush=True)
    scene, eevee = base_scene(160, 160, samples=2, denoiser='DLSS_RR', denoise=True, use_rpte=True)
    add_room(0.0, (0.95, 0.08, 0.05), tag='RedRoom')
    add_room(20.0, (0.05, 0.10, 0.95), tag='BlueRoom')

    scene.frame_start = 1
    scene.frame_end = 4
    eevee.pathtracing_seq_enable = True
    eevee.pathtracing_seq_mode = 'FAST_AI'
    eevee.pathtracing_seq_samples = 2
    eevee.pathtracing_seq_discard_first = 0
    eevee.pathtracing_seq_warmup = 4
    eevee.pathtracing_seq_cut_distance = 2.5
    eevee.pathtracing_seq_cut_angle = 35.0

    bpy.ops.object.camera_add(location=(0.0, -1.8, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    cam = bpy.context.object
    scene.camera = cam
    for f, x in ((1, 0.0), (2, 0.0), (3, 20.0), (4, 20.0)):
        cam.location = (x, -1.8, 0.0)
        cam.keyframe_insert(data_path='location', frame=f)
    action = cam.animation_data.action
    fcurves = list(action.fcurves) if hasattr(action, 'fcurves') else [
        fc for layer in action.layers for s in layer.strips if hasattr(s, 'channelbags')
        for cb in s.channelbags for fc in cb.fcurves
    ]
    for fc in fcurves:
        for kp in fc.keyframe_points:
            kp.interpolation = 'CONSTANT'

    cut_dir = out_dir / 'rpte_cut'
    cut_dir.mkdir(parents=True, exist_ok=True)
    scene.render.filepath = str(cut_dir / 'frame_')
    assert bpy.ops.render.render(animation=True) == {'FINISHED'}

    f2 = load_exr_rgba(cut_dir / 'frame_0002.exr', 160, 160)[56:104, 56:104, :3].mean(axis=(0, 1))
    f3 = load_exr_rgba(cut_dir / 'frame_0003.exr', 160, 160)[56:104, 56:104, :3].mean(axis=(0, 1))
    print(f'  RPTE_HARD_CUT f2={f2.round(4)} f3={f3.round(4)}', flush=True)
    assert f2[0] > f2[2] * 1.6 and f2[0] > 0.01, f'Frame 2 expected red bounce, got {f2}'
    assert f3[2] > f3[0] * 1.6 and f3[2] > 0.01, f'Frame 3 expected blue bounce after cut, got {f3}'


def test_3_coexistence_sc_and_npr(out_dir):
    print('\n=== TEST 3: RPTE Coexistence with Shadow Catcher & Custom NPR Surface ===', flush=True)
    for denoiser, denoise in (('NONE', False), ('DLSS_RR', True)):
        scene, _ = base_scene(192, 192, samples=4, denoiser=denoiser, denoise=denoise, use_rpte=True)
        scene.render.film_transparent = True
        scene.world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.15, 0.15, 0.15, 1.0)
        scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 1.0

        bpy.ops.object.camera_add(location=(0.0, -5.0, 5.0), rotation=(np.radians(45.0), 0.0, 0.0))
        scene.camera = bpy.context.object
        bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 8.0), rotation=(0.0, np.radians(-45.0), 0.0))
        bpy.context.object.data.energy = 6.0
        bpy.context.object.data.angle = 0.0

        bpy.ops.mesh.primitive_plane_add(size=14.0, location=(0.0, 0.0, 0.0))
        ground = bpy.context.object
        ground.is_shadow_catcher = True
        ground.data.materials.append(make_principled_mat('CatcherMat', (0.8, 0.8, 0.8), roughness=0.9))

        bpy.ops.mesh.primitive_cube_add(size=1.2, location=(-0.8, 0.0, 0.6))
        bpy.context.object.data.materials.append(make_principled_mat('CubeMat', (0.85, 0.25, 0.2), roughness=0.5))

        bpy.ops.mesh.primitive_uv_sphere_add(radius=0.65, location=(1.4, -0.6, 0.65))
        sph = bpy.context.object
        npr_mat = bpy.data.materials.new('CustomNPRMat')
        nt = npr_mat.node_tree
        nt.nodes.clear()
        out_n = nt.nodes.new('ShaderNodeOutputMaterial')
        npr = nt.nodes.new('ShaderNodeCustomNPRSurface')
        npr.inputs['Direct Shading'].default_value = (0.12, 0.45, 0.65, 1.0)
        npr.inputs['Diffuse Color'].default_value = (0.2, 0.75, 0.95, 1.0)
        npr.inputs['Roughness'].default_value = 0.35
        npr.inputs['Indirect Diffuse'].default_value = 1.0
        nt.links.new(npr.outputs['Shader'], out_n.inputs['Surface'])
        sph.data.materials.append(npr_mat)

        rgba = render_single_exr(scene, out_dir / f'rpte_sc_npr_{denoiser}.exr')
        a = rgba[:, :, 3]
        lit_ground_a = float(a[32:56, 28:56].mean())
        cube_a = float(a[92:108, 60:76].mean())
        shadow_peak_a = float(a[82:112, 88:132].max())
        npr_roi = rgba[86:110, 146:168, :3]
        npr_a = float(a[86:110, 146:168].mean())
        npr_lum = float(npr_roi.mean())
        print(f'  RPTE_SC_NPR {denoiser:7s}: lit_ground_a={lit_ground_a:.4f} shadow_peak_a={shadow_peak_a:.4f} '
              f'cube_a={cube_a:.4f} npr_a={npr_a:.4f} npr_lum={npr_lum:.4f}', flush=True)
        assert lit_ground_a < 0.05, f'{denoiser}: SC lit ground alpha too high ({lit_ground_a:.4f})'
        assert shadow_peak_a > 0.35, f'{denoiser}: SC shadow missing ({shadow_peak_a:.4f})'
        assert cube_a > 0.95, f'{denoiser}: cube alpha too low ({cube_a:.4f})'
        assert npr_a > 0.95, f'{denoiser}: Custom NPR Surface alpha too low ({npr_a:.4f})'
        assert npr_lum > 0.05, f'{denoiser}: Custom NPR Surface too dark ({npr_lum:.4f})'


def test_4_dark_and_saturated_albedo(out_dir):
    print('\n=== TEST 4: Dark & Saturated Back-Wall Albedo Parity (NONE & NRD_SH) ===', flush=True)
    cases = (
        ('dark_gray', (0.03, 0.03, 0.03), 'NONE', False, 1600.0),
        ('dark_gray', (0.03, 0.03, 0.03), 'NRD_SH', True, 1600.0),
        ('sat_red', (0.8, 0.02, 0.02), 'NONE', False, 1600.0),
        ('sat_red', (0.8, 0.02, 0.02), 'NRD_SH', True, 1600.0),
    )
    for label, back_col, denoiser, denoise, spot_e in cases:
        vals = {}
        for flag, tag in ((False, 'OFF'), (True, 'ON')):
            scene, _ = base_scene(160, 160, samples=8, denoiser=denoiser, denoise=denoise, use_rpte=flag)
            add_room(0.0, (0.85, 0.85, 0.85), tag=f'Alb_{label}_{tag}', back_color=back_col, spot_energy=spot_e)
            bpy.ops.object.camera_add(location=(0.0, -1.8, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
            scene.camera = bpy.context.object
            rgba = render_single_exr(scene, out_dir / f'rpte_alb_{label}_{denoiser}_{tag}.exr')
            vals[tag] = rgba[56:104, 56:104, :3].mean(axis=(0, 1))
        ratio = float(vals['ON'].mean()) / max(float(vals['OFF'].mean()), 1e-6)
        b_ratio = float(vals['ON'][2]) / max(float(vals['OFF'][2]), 1e-6)
        print(f'  ALB {label:9s} {denoiser:6s}: OFF={vals["OFF"].round(4)} ON={vals["ON"].round(4)} '
              f'mean_ratio={ratio:.3f} B_ratio={b_ratio:.3f}', flush=True)
        assert 0.65 <= ratio <= 1.45, f'{label}/{denoiser}: mean ratio out of [0.65,1.45]: {ratio:.3f}'
        assert 0.65 <= b_ratio <= 1.45, f'{label}/{denoiser}: dark B channel ratio out of [0.65,1.45]: {b_ratio:.3f}'


def test_5_multibounce_glossy_diffuse(out_dir):
    print('\n=== TEST 5: Multi-Bounce Glossy+Diffuse x1 Parity (8 spp NONE) ===', flush=True)
    vals = {}
    for flag, tag in ((False, 'OFF'), (True, 'ON')):
        scene, _ = base_scene(160, 160, samples=8, denoiser='NONE', denoise=False, use_rpte=flag)
        add_room(0.0, (0.9, 0.08, 0.05), tag=f'Gloss_{tag}', accent_rough=0.4, accent_spec=0.5, spot_energy=800.0)
        bpy.ops.object.camera_add(location=(0.0, -1.8, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
        scene.camera = bpy.context.object
        rgba = render_single_exr(scene, out_dir / f'rpte_gloss_{tag}.exr')
        vals[tag] = rgba[56:104, 56:104, :3].mean(axis=(0, 1))
    ratio = float(vals['ON'].mean()) / max(float(vals['OFF'].mean()), 1e-6)
    print(f'  GLOSS_DIFF_X1: OFF={vals["OFF"].round(4)} ON={vals["ON"].round(4)} ratio={ratio:.3f}', flush=True)
    assert 0.65 <= ratio <= 1.45, f'Glossy+diffuse x1 energy ratio out of [0.65, 1.45]: {ratio:.3f}'


def test_6_sequence_persistence_and_unbiased(out_dir):
    print('\n=== TEST 6: Cross-Frame 1-SPP Sequence Persistence, discard_first & UNBIASED_FINAL ===', flush=True)
    scene, eevee = build_indirect_box(0.0, (0.9, 0.1, 0.08), samples=1, denoiser='NONE', denoise=False, use_rpte=True)
    scene.frame_start = 1
    scene.frame_end = 4
    eevee.pathtracing_seq_enable = True
    eevee.pathtracing_seq_mode = 'FAST_AI'
    eevee.pathtracing_seq_samples = 1
    eevee.pathtracing_seq_discard_first = 1
    eevee.pathtracing_seq_warmup = 0
    sub_dir = out_dir / 'rpte_seq_1spp'
    sub_dir.mkdir(parents=True, exist_ok=True)
    scene.render.filepath = str(sub_dir / 'frame_')
    assert bpy.ops.render.render(animation=True) == {'FINISHED'}

    f1 = load_exr_rgba(sub_dir / 'frame_0001.exr', 160, 160)[56:104, 56:104, :3]
    f4 = load_exr_rgba(sub_dir / 'frame_0004.exr', 160, 160)[56:104, 56:104, :3]
    mean1, std1 = float(f1.mean()), float(f1.mean(axis=2).std())
    mean4, std4 = float(f4.mean()), float(f4.mean(axis=2).std())
    print(f'  SEQ_1SPP_DISCARD1 f1: mean={mean1:.4f} std={std1:.4f} | f4: mean={mean4:.4f} std={std4:.4f} '
          f'std_ratio={std4 / max(std1, 1e-6):.3f}', flush=True)
    assert mean1 > 0.01 and mean4 > 0.01, f'discard_first=1 with seq_samples=1 produced black frame: {mean1}, {mean4}'
    assert std4 < std1 * 0.85, f'Expected cross-frame 1-SPP RPTE persistence (std_f4 < 0.85*std_f1), got {std4:.4f} vs {std1:.4f}'

    # UNBIASED_FINAL with RPTE flag enabled must disable RPTE cleanly and output valid finite RGB.
    eevee.pathtracing_seq_mode = 'UNBIASED_FINAL'
    eevee.pathtracing_seq_samples = 8
    eevee.pathtracing_seq_discard_first = 0
    scene.frame_set(1)
    unb = render_single_exr(scene, out_dir / 'rpte_unbiased_final.exr')[56:104, 56:104, :3]
    unb_m = unb.mean(axis=(0, 1))
    print(f'  SEQ_UNBIASED_FINAL (RPTE flag ON): roi_mean_rgb={unb_m.round(4)}', flush=True)
    assert unb_m[0] > unb_m[2] * 1.4 and unb_m[0] > 0.01, f'UNBIASED_FINAL wrong bounce color: {unb_m}'


def test_7_rpte_multi_spp_accumulation(out_dir):
    print('\n=== TEST 7: ReSTIR PT-E Multi-SPP (pt_spp=4) Sub-Sample Merging ===', flush=True)
    vals = {}
    for flag, tag in ((False, 'OFF'), (True, 'ON')):
        scene, eevee = build_indirect_box(
            0.0, (0.9, 0.1, 0.08), samples=2, denoiser='NONE', denoise=False, use_rpte=flag
        )
        eevee.pathtracing_samples_per_pixel = 4
        rgba = render_single_exr(scene, out_dir / f'rpte_multispp_{tag}.exr')
        vals[tag] = rgba[56:104, 56:104, :3].mean(axis=(0, 1))
    ratio = float(vals['ON'].mean()) / max(float(vals['OFF'].mean()), 1e-6)
    print(f'  RPTE_MULTISPP4: OFF={vals["OFF"].round(4)} ON={vals["ON"].round(4)} ratio={ratio:.3f}',
          flush=True)
    assert vals['ON'][0] > vals['ON'][2] * 1.4 and vals['ON'][0] > 0.01, f'Bad RPTE multi-SPP tint: {vals["ON"]}'
    assert 0.65 <= ratio <= 1.45, f'RPTE multi-SPP energy ratio out of [0.65, 1.45]: {ratio:.3f}'


def diffuse_bounce_room(roughness, bounces, enabled, samples):
    scene, eevee = base_scene(160, 160, samples=samples, use_rpte=enabled)
    eevee.pathtracing_max_bounces = bounces
    eevee.pathtracing_diffuse_bounces = bounces
    eevee.pathtracing_use_rr = False
    eevee.pathtracing_samples_per_pixel = 1
    add_room(0.0, (0.9, 0.1, 0.08), accent_rough=roughness, accent_spec=0.0)
    for mat in bpy.data.materials:
        if mat.name.startswith('Room_'):
            mat.node_tree.nodes['Principled BSDF'].inputs['Specular IOR Level'].default_value = 0.0
    bpy.ops.object.camera_add(location=(0.0, -1.8, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    return scene, eevee


def test_canonical_coverage(out_dir):
    # Specular is zero. Changing the unsampled lobe's roughness must not remove diffuse NEE.
    # Four segments also exercise paths with both local and reconnectable contributions.
    for depth in (2, 4):
        for rough in (0.24, 0.26):
            means = []
            for enabled in (False, True):
                scene, _ = diffuse_bounce_room(rough, depth, enabled, 16)
                tag = f'coverage_{depth}_{rough:.2f}_{int(enabled)}'
                roi = render_single_exr(scene, out_dir / f'{tag}.exr')[56:104, 56:104, :3]
                means.append(float(roi.mean(axis=(0, 1)) @ [0.2126, 0.7152, 0.0722]))
            off, on = means
            print(f'RPTE_COVERAGE depth={depth} rough={rough} OFF={off:.6f} ON={on:.6f}', flush=True)
            assert off > 0.01 and abs(on - off) <= 0.10 * off, (depth, rough, means)


def test_light_change(out_dir):
    # Keep the lamp and camera in place. A change in radiance invalidates the cached
    # light suffix even when the primary surface, motion vectors and light count match.
    scene, eevee = diffuse_bounce_room(0.95, 2, True, 1)
    scene.frame_start = 1
    scene.frame_end = 10
    eevee.pathtracing_seq_enable = True
    eevee.pathtracing_seq_mode = 'FAST_AI'
    eevee.pathtracing_seq_samples = 1
    eevee.pathtracing_seq_discard_first = 0
    eevee.pathtracing_seq_warmup = 0
    lamp = bpy.data.objects['Room_Spot'].data
    for frame, power in ((1, 800.0), (4, 800.0), (5, 0.0), (10, 0.0)):
        lamp.energy = power
        lamp.keyframe_insert(data_path='energy', frame=frame)
    scene.frame_set(1)
    scene.render.filepath = str(out_dir / 'lamp_')
    assert bpy.ops.render.render(animation=True) == {'FINISHED'}
    frames = [load_exr_rgba(out_dir / f'lamp_{i:04d}.exr', 160, 160)[56:104, 56:104, :3]
              for i in range(4, 11)]
    lit = float(frames[0].mean())
    dark_max = float(np.max(np.abs(frames[1:])))
    print(f'RPTE_LIGHT_CHANGE lit={lit:.6f} dark_max={dark_max:.8g}', flush=True)
    assert lit > 0.01 and dark_max <= 1e-6, (lit, dark_max)


def emitter_panels(enabled, nee, filtered=False):
    # Partial workgroups exercise the spatial queue at both image boundaries.
    tint = (0.9, 0.4, 0.1)
    scene, eevee = base_scene(173, 155, samples=16, use_rpte=enabled)
    eevee.pathtracing_max_bounces = 2
    eevee.pathtracing_use_rr = False
    eevee.pathtracing_use_neeat = nee
    floor = make_principled_mat('Floor', (0.8, 0.8, 0.8))
    floor.node_tree.nodes['Principled BSDF'].inputs['Specular IOR Level'].default_value = 0.0
    panels = [(0.0, floor, 0.0), (3.0, make_emissive_mat('Light', (0.8,) * 3, 1.0), np.pi)]
    if filtered:
        film = bpy.data.materials.new('Filter')
        tree = film.node_tree
        tree.nodes.clear()
        layer = tree.nodes.new('ShaderNodeBsdfTransparent')
        layer.inputs['Color'].default_value = (*tint, 1.0)
        tree.links.new(layer.outputs[0], tree.nodes.new('ShaderNodeOutputMaterial').inputs['Surface'])
        panels.append((2.5, film, 0.0))
    for z, mat, rotation in panels:
        bpy.ops.mesh.primitive_plane_add(size=15.0, location=(0, 0, z), rotation=(rotation, 0, 0))
        bpy.context.object.data.materials.append(mat)
    bpy.ops.object.camera_add(location=(0, 0, 2))
    scene.camera = bpy.context.object
    return scene


def test_unified_nee(out_dir):
    # Adding NEE to the same path tree must retain energy and reuse the direct sample.
    values = []
    for enabled in (False, True):
        scene = emitter_panels(enabled, True)
        path = out_dir / f'unified_nee_{int(enabled)}.exr'
        roi = render_single_exr(scene, path)[53:101, 62:110, 0]
        values.append((float(roi.mean()), float(roi.std())))
    (off, off_std), (on, on_std) = values
    print(f'RPTE_UNIFIED_NEE mean={off:.6f}/{on:.6f} std={off_std:.6f}/{on_std:.6f}', flush=True)
    assert off > 0.1 and abs(off - on) < off * 0.05, values
    assert on_std < off_std * 0.65, values


def test_transparent_transport(out_dir):
    tint = np.array([0.9, 0.4, 0.1])
    for enabled in (False, True):
        means = []
        for filtered in (False, True):
            scene = emitter_panels(enabled, False, filtered)
            path = out_dir / f'transmission_{int(enabled)}_{int(filtered)}.exr'
            means.append(render_single_exr(scene, path)[53:101, 62:110, :3].mean(axis=(0, 1)))
        ratio = means[1] / means[0]
        print(f'RPTE_TRANSMISSION enabled={enabled} RGB={ratio}', flush=True)
        assert np.allclose(ratio, tint, rtol=0.06, atol=0.005), ratio


def test_offline_glossy_depth(out_dir):
    # Isolate the camera's rough specular lobe. Specular contributions from
    # the third and fourth segments must survive enabling diffuse reservoirs.
    means = []
    for enabled in (False, True):
        scene, eevee = base_scene(160, 160, samples=64, use_rpte=enabled)
        eevee.pathtracing_use_rr = False
        eevee.pathtracing_max_bounces = 4
        add_room(0.0, (0.85,) * 3, tag='Dark', back_color=(0.03,) * 3, spot_energy=1600.0)
        for mat in bpy.data.materials:
            if mat.name.startswith('Dark'):
                spec = 0.5 if mat.name == 'Dark_Back' else 0.0
                mat.node_tree.nodes['Principled BSDF'].inputs['Specular IOR Level'].default_value = spec
        bpy.ops.object.camera_add(location=(0.0, -1.8, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
        scene.camera = bpy.context.object
        path = out_dir / f'glossy_depth_{int(enabled)}.exr'
        means.append(float(render_single_exr(scene, path)[56:104, 56:104, :3].mean()))
    off, on = means
    print(f'RPTE_GLOSSY_DEPTH OFF={off:.6f} ON={on:.6f}', flush=True)
    assert off > 0.01 and abs(on - off) <= 0.05 * off, means


def main():
    out_dir = parse_output_dir()
    print(f'M4 Verification output dir: {out_dir}', flush=True)
    test_1_indirect_room_rpte(out_dir)
    test_2_hard_cut_reset(out_dir)
    test_3_coexistence_sc_and_npr(out_dir)
    test_4_dark_and_saturated_albedo(out_dir)
    test_5_multibounce_glossy_diffuse(out_dir)
    test_6_sequence_persistence_and_unbiased(out_dir)
    test_7_rpte_multi_spp_accumulation(out_dir)
    test_canonical_coverage(out_dir)
    test_light_change(out_dir)
    test_transparent_transport(out_dir)
    test_unified_nee(out_dir)
    test_offline_glossy_depth(out_dir)
    print('\nPT_M4_VERIFY_OK', flush=True)


if __name__ == '__main__':
    main()
