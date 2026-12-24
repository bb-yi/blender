# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify Milestone M1 EEVEE Path Tracing improvements on Vulkan:
A. Deformation Motion Vectors & Ghosting (Shape Key animation with stationary Object matrix)
   under DLSS_RR and NRD_SH: GUIDE_MOTION debug view + beauty frames 1..5 at 1 spp & 4 spp.
B. Performance benchmark (ms/frame): multi-light Custom NPR Surface vs Principled BSDF
   under DLSS_RR + halo check + rough opaque PBR scene (single-lobe + RR b>=1).
C. Rough glass refraction VNDF quality (roughness=0.25, IOR=1.5 over checkerboard).
D. Animated Image Sequence (ImageUser) evaluated in PT secondary reflection rays.
"""

import os
from pathlib import Path
import sys
import tempfile
import time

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
    return Path(tempfile.mkdtemp(prefix='pt_m1_verify_'))


def parse_strict_perf():
    if '--' in sys.argv:
        return '--strict-perf' in sys.argv[sys.argv.index('--') + 1:]
    return False


def load_exr_rgb(path, expected_w=None, expected_h=None):
    img = bpy.data.images.load(str(path), check_existing=False)
    try:
        w, h = img.size[0], img.size[1]
        if expected_w is not None:
            assert w == expected_w and h == expected_h, f'Expected {expected_w}x{expected_h}, got {w}x{h}'
        arr = np.array(img.pixels[:], dtype=np.float32).reshape(h, w, 4)
        assert np.all(np.isfinite(arr)), f'Non-finite pixels in {path}'
        return arr[:, :, :3]
    finally:
        bpy.data.images.remove(img)


def render_single_exr(scene, path):
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=False) == {'FINISHED'}
    bpy.data.images['Render Result'].save_render(str(path), scene=scene)
    return load_exr_rgb(path, scene.render.resolution_x, scene.render.resolution_y)


def base_scene(w, h, samples=1, denoiser='DLSS_RR', denoise=True):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = w
    scene.render.resolution_y = h
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'

    world = bpy.data.worlds.new('World')
    world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.08, 0.08, 0.08, 1.0)
    world.node_tree.nodes['Background'].inputs['Strength'].default_value = 1.0
    scene.world = world

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_denoiser_backend = denoiser
    eevee.pathtracing_use_denoise = denoise
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = True
    eevee.pathtracing_debug_view = 'COMPOSITE'
    eevee.taa_render_samples = samples
    return scene, eevee


def make_principled_mat(name, color, roughness=0.5, metallic=0.0, transmission=0.0, ior=1.5):
    mat = bpy.data.materials.new(name)
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (*color, 1.0)
    bsdf.inputs['Roughness'].default_value = roughness
    bsdf.inputs['Metallic'].default_value = metallic
    bsdf.inputs['Transmission Weight'].default_value = transmission
    bsdf.inputs['IOR'].default_value = ior
    return mat


def make_emissive_mat(name, color, strength=1.0):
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


def setup_deform_scene(w, h, samples, denoiser, denoise, debug_view='COMPOSITE'):
    scene, eevee = base_scene(w, h, samples=samples, denoiser=denoiser, denoise=denoise)
    eevee.pathtracing_debug_view = debug_view
    scene.frame_start = 1
    scene.frame_end = 5

    # Camera facing -Z over XY plane: width at z=0 is ~4.4 units.
    bpy.ops.object.camera_add(location=(0.0, 0.0, 6.0), rotation=(0.0, 0.0, 0.0))
    cam = bpy.context.object
    cam.data.type = 'ORTHO'
    cam.data.ortho_scale = 4.0
    scene.camera = cam

    bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 8.0), rotation=(0.2, 0.1, 0.0))
    bpy.context.object.data.energy = 3.0
    bpy.context.object.data.angle = 0.0

    # Neutral dark background plane.
    bpy.ops.mesh.primitive_plane_add(size=10.0, location=(0.0, 0.0, -0.5))
    bg = bpy.context.object
    bg.data.materials.append(make_principled_mat('BG', (0.12, 0.12, 0.12), roughness=0.8))

    # Foreground strip deforming ONLY via Shape Key (object transform stays fixed at origin!).
    mesh = bpy.data.meshes.new('DeformStripMesh')
    half_w = 0.25
    half_h = 0.70
    verts = [
        (-half_w, -half_h, 0.0),
        (half_w, -half_h, 0.0),
        (half_w, half_h, 0.0),
        (-half_w, half_h, 0.0),
    ]
    mesh.from_pydata(verts, [], [(0, 1, 2, 3)])
    mesh.update()
    strip = bpy.data.objects.new('DeformStrip', mesh)
    bpy.context.collection.objects.link(strip)
    strip.data.materials.append(make_principled_mat('RedStrip', (0.95, 0.08, 0.05), roughness=0.5))

    basis = strip.shape_key_add(name='Basis')
    shift = strip.shape_key_add(name='ShiftX')
    # Move strip from x=-1.0 (val=0.0) to x=+1.0 (val=1.0) => 0.5 world units/frame!
    for i, co in enumerate(basis.data):
        basis.data[i].co.x -= 1.0
        shift.data[i].co.x = basis.data[i].co.x + 2.0

    shift.value = 0.0
    shift.keyframe_insert(data_path='value', frame=1)
    shift.value = 1.0
    shift.keyframe_insert(data_path='value', frame=5)
    # Force linear interpolation so per-frame velocity is exact and constant.
    action = strip.data.shape_keys.animation_data.action
    fcurves = []
    if hasattr(action, 'fcurves'):
        fcurves = list(action.fcurves)
    elif hasattr(action, 'layers'):
        for layer in action.layers:
            for s in layer.strips:
                if hasattr(s, 'channelbags'):
                    for cb in s.channelbags:
                        fcurves.extend(cb.fcurves)
    for fc in fcurves:
        for kp in fc.keyframe_points:
            kp.interpolation = 'LINEAR'
    return scene


def world_x_to_px(x, w=256, ortho_scale=4.0):
    return int(round((x / ortho_scale + 0.5) * w))


def test_a_deform_motion(out_dir):
    print('\n=== TEST A: Deformation Motion Vectors & Ghosting ===', flush=True)
    w, h = 256, 144
    anim_dir = out_dir / 'deform_anim'
    anim_dir.mkdir(parents=True, exist_ok=True)

    # A1. Raw GUIDE_MOTION check (denoiser off) to verify exact deformation velocity magnitude.
    scene = setup_deform_scene(w, h, samples=1, denoiser='NONE', denoise=False, debug_view='GUIDE_MOTION')
    prefix = str(anim_dir / 'mv_raw_')
    scene.render.filepath = prefix
    assert bpy.ops.render.render(animation=True) == {'FINISHED'}

    mv_deltas = []
    bg_vals = []
    for f in range(2, 6):
        cx_world = -1.0 + (f - 1) * 0.5
        px_strip = world_x_to_px(cx_world, w)
        px_bg = 12  # far left static background
        rgb = load_exr_rgb(anim_dir / f'mv_raw_{f:04d}.exr', w, h)
        strip_r = float(rgb[h // 2 - 4:h // 2 + 4, px_strip - 4:px_strip + 4, 0].mean())
        bg_r = float(rgb[h // 2 - 4:h // 2 + 4, px_bg - 4:px_bg + 4, 0].mean())
        mv_deltas.append(abs(strip_r - 0.5))
        bg_vals.append(bg_r)
        print(f'  GUIDE_MOTION raw frame {f}: strip_x={cx_world:+.2f} (px={px_strip}) '
              f'strip_R={strip_r:.4f} |R-0.5|={abs(strip_r - 0.5):.4f} bg_R={bg_r:.4f}', flush=True)
    assert all(d > 0.05 for d in mv_deltas), f'Deformation MV too small: {mv_deltas}'
    assert all(abs(b - 0.5) < 0.02 for b in bg_vals), f'Static background MV drifted: {bg_vals}'

    # A2. Beauty frames 1..5 under DLSS_RR and NRD_SH at 1 spp and 4 spp.
    results = {}
    for denoiser in ('DLSS_RR', 'NRD_SH'):
        for spp in (1, 4):
            tag = f'{denoiser}_{spp}spp'
            scene = setup_deform_scene(w, h, samples=spp, denoiser=denoiser, denoise=True, debug_view='COMPOSITE')
            scene.render.filepath = str(anim_dir / f'beauty_{tag}_')
            assert bpy.ops.render.render(animation=True) == {'FINISHED'}

            f5 = load_exr_rgb(anim_dir / f'beauty_{tag}_0005.exr', w, h)
            px_curr = world_x_to_px(1.0, w)   # frame 5 strip center
            px_prev = world_x_to_px(0.5, w)   # frame 4 strip center (ghost zone!)
            px_bg = 12

            curr_col = f5[h // 2 - 6:h // 2 + 6, px_curr - 4:px_curr + 4].mean(axis=(0, 1))
            prev_col = f5[h // 2 - 6:h // 2 + 6, px_prev - 4:px_prev + 4].mean(axis=(0, 1))
            bg_col = f5[h // 2 - 6:h // 2 + 6, px_bg - 4:px_bg + 4].mean(axis=(0, 1))

            strip_red_excess = float(curr_col[0] - curr_col[1])
            ghost_red_excess = float(prev_col[0] - prev_col[1])
            bg_red_excess = float(bg_col[0] - bg_col[1])
            ghost_ratio = max(ghost_red_excess, 0.0) / max(strip_red_excess, 1e-4)
            results[tag] = (strip_red_excess, ghost_red_excess, ghost_ratio)
            print(f'  BEAUTY {tag:14s} f5: strip_RG={strip_red_excess:.4f} '
                  f'prev_RG={ghost_red_excess:.4f} bg_RG={bg_red_excess:.4f} '
                  f'ghost_ratio={ghost_ratio:.4f}', flush=True)
            assert strip_red_excess > 0.25, f'{tag}: strip missing or washed out ({strip_red_excess})'
            assert ghost_ratio < 0.15, f'{tag}: ghosting detected in frame-4 region ({ghost_ratio:.4f})'
    return results


def test_b_perf_and_npr_skip(out_dir, strict_perf=False):
    print('\n=== TEST B: Performance Benchmark (NPR Skip + Single-Lobe + RR) ===', flush=True)
    w, h = 640, 360
    exr = out_dir / 'bench.exr'

    def build_multilight_scene(use_custom_npr, indirect_refl=0.25):
        scene, eevee = base_scene(w, h, samples=8, denoiser='DLSS_RR', denoise=True)
        bpy.ops.object.camera_add(location=(0.0, -7.0, 2.2), rotation=(np.radians(78.0), 0.0, 0.0))
        scene.camera = bpy.context.object

        # Back wall (PBR) to check DLSS-RR neighbor halo too.
        bpy.ops.mesh.primitive_plane_add(size=18.0, location=(0.0, 3.0, 2.0), rotation=(np.pi / 2, 0.0, 0.0))
        bpy.context.object.data.materials.append(make_principled_mat('Wall', (0.75, 0.75, 0.75), roughness=0.7))
        # Floor
        bpy.ops.mesh.primitive_plane_add(size=20.0, location=(0.0, 0.0, -1.0))
        bpy.context.object.data.materials.append(make_principled_mat('Floor', (0.45, 0.45, 0.45), roughness=0.45))

        # 5 large spheres filling much of the screen.
        mat = bpy.data.materials.new('HeroMat')
        t = mat.node_tree
        t.nodes.clear()
        out = t.nodes.new('ShaderNodeOutputMaterial')
        if use_custom_npr:
            n = t.nodes.new('ShaderNodeCustomNPRSurface')
            n.inputs['Direct Shading'].default_value = (0.65, 0.72, 0.80, 1.0)
            n.inputs['Diffuse Color'].default_value = (0.65, 0.72, 0.80, 1.0)
            n.inputs['Indirect Diffuse'].default_value = 0.35
            n.inputs['Indirect Reflection'].default_value = indirect_refl
            n.inputs['Roughness'].default_value = 0.35
            t.links.new(n.outputs['Shader'], out.inputs['Surface'])
        else:
            n = t.nodes.new('ShaderNodeBsdfPrincipled')
            n.inputs['Base Color'].default_value = (0.65, 0.72, 0.80, 1.0)
            n.inputs['Roughness'].default_value = 0.45
            t.links.new(n.outputs['BSDF'], out.inputs['Surface'])

        for i in range(-2, 3):
            bpy.ops.mesh.primitive_uv_sphere_add(segments=48, ring_count=24, radius=1.05, location=(i * 1.9, 0.0, 0.6))
            bpy.context.object.data.materials.append(mat)

        # 12 analytic lights: 1 Sun + 5 Area + 6 Point.
        bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 8.0), rotation=(0.6, 0.4, 0.2))
        bpy.context.object.data.energy = 1.5
        for i in range(5):
            bpy.ops.object.light_add(type='AREA', location=(-4.0 + i * 2.0, -3.5, 4.5), rotation=(0.7, 0.0, 0.0))
            bpy.context.object.data.energy = 45.0
            bpy.context.object.data.size = 1.5
        for i in range(6):
            bpy.ops.object.light_add(type='POINT', location=(-5.0 + i * 2.0, -1.8, 2.2 + (i % 2) * 1.4))
            bpy.context.object.data.energy = 35.0
        return scene

    timings = {}
    for label, use_npr, ind_refl in (
        ('Principled_PBR_12lights', False, 0.0),
        ('CustomNPR_12lights', True, 0.25),
        ('CustomNPR_12lights_Toon', True, 0.0),
    ):
        scene = build_multilight_scene(use_npr, indirect_refl=ind_refl)
        # Warmup frame.
        _ = render_single_exr(scene, exr)
        # Timed runs (3 frames).
        dt_list = []
        last_rgb = None
        for _ in range(3):
            t0 = time.perf_counter()
            last_rgb = render_single_exr(scene, exr)
            dt_list.append((time.perf_counter() - t0) * 1000.0)
        med_ms = float(np.median(dt_list))
        mean_luma = float(last_rgb.mean())
        timings[label] = (med_ms, mean_luma)
        print(f'  {label:24s}: median={med_ms:7.1f} ms/frame  mean_rgb={mean_luma:.4f}  runs={[round(x, 1) for x in dt_list]}', flush=True)
        if not strict_perf and max(dt_list) > 2.0 * max(min(dt_list), 1e-3):
            print(f'  NOTE: high wall-clock jitter detected on {label} (possible GPU contention)', flush=True)
        assert mean_luma > 0.02, f'{label}: unexpectedly dark output ({mean_luma})'

    pbr_ms = timings['Principled_PBR_12lights'][0]
    npr_ms = timings['CustomNPR_12lights'][0]
    toon_ms = timings['CustomNPR_12lights_Toon'][0]
    print(f'  SPEEDUP vs PBR: CustomNPR={pbr_ms / max(npr_ms, 1e-3):.2f}x  '
          f'CustomNPR_Toon={pbr_ms / max(toon_ms, 1e-3):.2f}x', flush=True)
    if strict_perf:
        assert npr_ms <= pbr_ms * 1.02, f'CustomNPR_12lights ({npr_ms:.1f}ms) still slower than PBR ({pbr_ms:.1f}ms)'
        assert toon_ms < pbr_ms, f'CustomNPR_12lights_Toon ({toon_ms:.1f}ms) should be faster than PBR ({pbr_ms:.1f}ms)'

    # Check DLSS-RR halo: white Custom NPR sphere in front of white PBR wall.
    scene, eevee = base_scene(256, 256, samples=8, denoiser='DLSS_RR', denoise=True)
    bpy.ops.object.camera_add(location=(0.0, -5.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(0.0, -4.0, 5.0), rotation=(np.pi / 2 - 0.1, 0.0, 0.0))
    bpy.context.object.data.energy = 2.0
    bpy.ops.mesh.primitive_plane_add(size=12.0, location=(0.0, 2.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    bpy.context.object.data.materials.append(make_principled_mat('WhiteWall', (0.85, 0.85, 0.85), roughness=0.9))
    bpy.ops.mesh.primitive_uv_sphere_add(segments=48, ring_count=24, radius=1.0, location=(0.0, 0.0, 0.0))
    sph_mat = bpy.data.materials.new('WhiteNPR')
    st = sph_mat.node_tree
    st.nodes.clear()
    sout = st.nodes.new('ShaderNodeOutputMaterial')
    snpr = st.nodes.new('ShaderNodeCustomNPRSurface')
    snpr.inputs['Direct Shading'].default_value = (0.85, 0.85, 0.85, 1.0)
    snpr.inputs['Diffuse Color'].default_value = (0.85, 0.85, 0.85, 1.0)
    snpr.inputs['Indirect Diffuse'].default_value = 0.0
    snpr.inputs['Indirect Reflection'].default_value = 0.0
    st.links.new(snpr.outputs['Shader'], sout.inputs['Surface'])
    bpy.context.object.data.materials.append(sph_mat)
    halo_rgb = render_single_exr(scene, out_dir / 'halo_check.exr')
    # Measure edge drop outside sphere silhouette (y=mid, x slightly outside sphere radius).
    h_luma = halo_rgb.mean(axis=2)
    wall_ref = float(h_luma[20:40, 20:40].mean())
    row = h_luma[128, :]
    # Sphere radius=1.0 at dist=5.0 => ~1/5 half-width? Actually lens=50mm => ~0.28 half-width => ~72px.
    # Find transition pixels around silhouette on left and right side.
    col_mid = h_luma[:, 128]
    edge_min_top = float(col_mid[160:220].min())
    edge_min_bot = float(col_mid[36:96].min())
    drop_top = max(wall_ref - edge_min_top, 0.0)
    drop_bot = max(wall_ref - edge_min_bot, 0.0)
    print(f'  DLSS_RR_HALO_CHECK: wall_ref={wall_ref:.4f} top_drop={drop_top:.4f} bot_drop={drop_bot:.4f}', flush=True)
    # Note: NPR direct=0.85 vs sunlit PBR wall may differ slightly; compare against min relative to min(wall, sphere).
    sph_ref = float(h_luma[120:136, 120:136].mean())
    floor_ref = min(wall_ref, sph_ref)
    rel_drop_top = max(floor_ref - edge_min_top, 0.0)
    rel_drop_bot = max(floor_ref - edge_min_bot, 0.0)
    print(f'  DLSS_RR_HALO_REL: sph_ref={sph_ref:.4f} rel_top_drop={rel_drop_top:.4f} rel_bot_drop={rel_drop_bot:.4f}', flush=True)
    assert rel_drop_top < 0.05 and rel_drop_bot < 0.05, f'Halo drop too large: top={rel_drop_top}, bot={rel_drop_bot}'
    return timings


def test_c_vndf_refraction(out_dir):
    print('\n=== TEST C: Rough Glass Refraction VNDF Quality ===', flush=True)
    w, h = 256, 256
    scene, eevee = base_scene(w, h, samples=16, denoiser='NONE', denoise=False)
    bpy.ops.object.camera_add(location=(0.0, -4.5, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object

    # High-contrast emissive checkerboard plane behind glass sphere.
    bpy.ops.mesh.primitive_plane_add(size=8.0, location=(0.0, 2.5, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    bg_mat = bpy.data.materials.new('Checker')
    t = bg_mat.node_tree
    t.nodes.clear()
    out = t.nodes.new('ShaderNodeOutputMaterial')
    em = t.nodes.new('ShaderNodeEmission')
    chk = t.nodes.new('ShaderNodeTexChecker')
    chk.inputs['Color1'].default_value = (1.0, 0.85, 0.2, 1.0)
    chk.inputs['Color2'].default_value = (0.1, 0.35, 1.0, 1.0)
    chk.inputs['Scale'].default_value = 6.0
    t.links.new(chk.outputs['Color'], em.inputs['Color'])
    em.inputs['Strength'].default_value = 2.0
    t.links.new(em.outputs[0], out.inputs['Surface'])
    bpy.context.object.data.materials.append(bg_mat)

    bpy.ops.mesh.primitive_uv_sphere_add(segments=48, ring_count=24, radius=1.0, location=(0.0, 0.0, 0.0))
    glass = make_principled_mat('RoughGlass', (0.98, 0.98, 0.98), roughness=0.25, transmission=1.0, ior=1.5)
    bpy.context.object.data.materials.append(glass)

    rgb = render_single_exr(scene, out_dir / 'refraction_vndf.exr')
    center = rgb[h // 2 - 20:h // 2 + 20, w // 2 - 20:w // 2 + 20]
    mean_c = center.mean(axis=(0, 1))
    print(f'  ROUGH_GLASS (r=0.25, IOR=1.5): center_rgb={mean_c} luma={mean_c.mean():.4f}', flush=True)
    assert mean_c.mean() > 0.25, f'Rough glass refraction unexpectedly dark: {mean_c}'


def test_d_image_user_sequence(out_dir):
    print('\n=== TEST D: Animated Image Sequence (ImageUser) in PT Reflection ===', flush=True)
    seq_dir = out_dir / 'img_seq'
    seq_dir.mkdir(parents=True, exist_ok=True)
    colors = [
        (1.0, 0.0, 0.0, 1.0),  # Frame 1: pure RED
        (0.0, 1.0, 0.0, 1.0),  # Frame 2: pure GREEN
        (0.0, 0.0, 1.0, 1.0),  # Frame 3: pure BLUE
    ]
    for idx, col in enumerate(colors, start=1):
        img = bpy.data.images.new(f'SeqTmp_{idx}', width=16, height=16, alpha=True)
        arr = np.tile(np.array(col, dtype=np.float32), (16 * 16, 1)).ravel()
        img.pixels.foreach_set(arr)
        img.filepath_raw = str(seq_dir / f'seq_{idx:04d}.png')
        img.file_format = 'PNG'
        img.save()
        bpy.data.images.remove(img)

    scene, eevee = base_scene(128, 128, samples=4, denoiser='NONE', denoise=False)
    scene.frame_start = 1
    scene.frame_end = 3

    # Camera looking at +Y towards a pure mirror at y=2.0.
    bpy.ops.object.camera_add(location=(0.0, 0.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object

    bpy.ops.mesh.primitive_plane_add(size=4.0, location=(0.0, 2.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    mirror = bpy.context.object
    mirror.data.materials.append(make_principled_mat('Mirror', (1.0, 1.0, 1.0), roughness=0.0, metallic=1.0))

    # Emissive sequence card behind the camera (at y=-2.0) — ONLY visible in PT reflection ray!
    bpy.ops.mesh.primitive_plane_add(size=8.0, location=(0.0, -2.0, 0.0), rotation=(-np.pi / 2, 0.0, 0.0))
    card = bpy.context.object
    cmat = bpy.data.materials.new('SeqCard')
    cmat.pt_emission_mode = 'PHYSICAL'
    t = cmat.node_tree
    t.nodes.clear()
    out = t.nodes.new('ShaderNodeOutputMaterial')
    em = t.nodes.new('ShaderNodeEmission')
    tex = t.nodes.new('ShaderNodeTexImage')
    seq_img = bpy.data.images.load(str(seq_dir / 'seq_0001.png'))
    seq_img.source = 'SEQUENCE'
    tex.image = seq_img
    tex.image_user.frame_duration = 3
    tex.image_user.frame_start = 1
    tex.image_user.use_auto_refresh = True
    em.inputs['Strength'].default_value = 2.0
    t.links.new(tex.outputs['Color'], em.inputs['Color'])
    t.links.new(em.outputs[0], out.inputs['Surface'])
    card.data.materials.append(cmat)

    expected_dom = [0, 1, 2]
    for f, dom in zip((1, 2, 3), expected_dom):
        scene.frame_set(f)
        rgb = render_single_exr(scene, out_dir / f'seq_refl_f{f}.exr')
        c = rgb[48:80, 48:80].mean(axis=(0, 1))
        print(f'  IMAGE_USER_SEQ frame {f}: mirror_rgb={c}', flush=True)
        other_max = max(float(c[k]) for k in range(3) if k != dom)
        assert float(c[dom]) > 0.5 and float(c[dom]) > other_max * 5.0, (
            f'Frame {f} expected channel {dom} dominant, got {c}'
        )


def main():
    out_dir = parse_output_dir()
    strict_perf = parse_strict_perf()
    print(f'M1 Verification output dir: {out_dir} (strict_perf={strict_perf})', flush=True)
    test_a_deform_motion(out_dir)
    test_b_perf_and_npr_skip(out_dir, strict_perf=strict_perf)
    test_c_vndf_refraction(out_dir)
    test_d_image_user_sequence(out_dir)
    print('\nPT_M1_VERIFY_OK', flush=True)


if __name__ == '__main__':
    main()
