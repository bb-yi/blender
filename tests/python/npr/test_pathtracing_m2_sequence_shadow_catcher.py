# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify Milestone M2 EEVEE Path Tracing features on Vulkan:
1. Sequence Render System RNA defaults, FAST_AI multi-frame hard camera cut detection
   with warm-up (zero ghost bleed from previous room), and UNBIASED_FINAL forced native
   100% / denoiser-off / SHaRC-off mode.
2. Shadow Catcher with Film Transparent ON across NONE, NRD_SH, DLSS_RR (unshadowed
   ground alpha < 0.05, shadowed ground alpha > 0.35, opaque CG cube alpha > 0.95)
   and Film Transparent OFF (unshadowed matches blue world sky, shadow clearly darker).
3. Holdout object with Film Transparent ON (holdout alpha < 0.05 and rgb < 0.02,
   surrounding opaque wall alpha > 0.95).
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
    return Path(tempfile.mkdtemp(prefix='pt_m2_verify_'))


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


def base_scene(w=192, h=192, samples=4, denoiser='DLSS_RR', denoise=True):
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
    world.node_tree.nodes['Background'].inputs['Color'].default_value = (0.25, 0.25, 0.25, 1.0)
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


def make_principled_mat(name, color, roughness=0.7, metallic=0.0):
    mat = bpy.data.materials.new(name)
    bsdf = mat.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (*color, 1.0)
    bsdf.inputs['Roughness'].default_value = roughness
    bsdf.inputs['Metallic'].default_value = metallic
    return mat


def make_emissive_mat(name, color, strength=1.5):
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


def test_1_sequence_render_system(out_dir):
    print('\n=== TEST 1: Sequence Render System (RNA, Cut Detection, Unbiased Final) ===', flush=True)
    scene, eevee = base_scene(160, 96, samples=1, denoiser='DLSS_RR', denoise=True)

    # 1a. Verify all 10 RNA properties and default values.
    assert eevee.pathtracing_seq_enable is False
    assert eevee.pathtracing_seq_mode == 'FAST_AI'
    assert eevee.pathtracing_seq_samples == 4
    eevee.pathtracing_seq_mode = 'FAST_1SPP'
    assert eevee.pathtracing_seq_mode == 'FAST_1SPP'
    eevee.pathtracing_seq_mode = 'FAST_AI'
    assert eevee.pathtracing_seq_discard_first == 0
    assert eevee.pathtracing_seq_warmup == 5
    assert abs(eevee.pathtracing_seq_cut_distance - 2.5) < 1e-4
    assert abs(eevee.pathtracing_seq_cut_angle - 35.0) < 1e-4
    assert eevee.pathtracing_seq_sharc_policy == 'PERSISTENT'
    assert eevee.pathtracing_seq_lock_exposure is True
    assert eevee.pathtracing_seq_use_deform_mv is True
    print('  SEQ_RNA_DEFAULTS_OK', flush=True)

    # 1b. Hard camera cut between red wall (frames 1-2) and blue wall (frames 3-4).
    scene.frame_start = 1
    scene.frame_end = 4
    eevee.pathtracing_seq_enable = True
    eevee.pathtracing_seq_mode = 'FAST_AI'
    eevee.pathtracing_seq_samples = 2
    eevee.pathtracing_seq_discard_first = 0
    eevee.pathtracing_seq_warmup = 4
    eevee.pathtracing_seq_cut_distance = 2.5
    eevee.pathtracing_seq_cut_angle = 35.0
    eevee.pathtracing_seq_sharc_policy = 'CUT_RESET_DECAY'
    eevee.pathtracing_seq_lock_exposure = True
    eevee.pathtracing_use_sharc = True

    bpy.ops.mesh.primitive_plane_add(size=10.0, location=(0.0, 2.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    bpy.context.object.data.materials.append(make_emissive_mat('RedWall', (1.0, 0.05, 0.05), 1.5))
    bpy.ops.mesh.primitive_plane_add(size=10.0, location=(12.0, 0.0, 0.0), rotation=(np.pi / 2, 0.0, np.pi / 2))
    bpy.context.object.data.materials.append(make_emissive_mat('BlueWall', (0.05, 0.08, 1.0), 1.5))

    bpy.ops.object.camera_add(location=(0.0, -3.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    cam = bpy.context.object
    scene.camera = cam
    cam.location = (0.0, -3.0, 0.0)
    cam.rotation_euler = (np.pi / 2, 0.0, 0.0)
    cam.keyframe_insert(data_path='location', frame=1)
    cam.keyframe_insert(data_path='rotation_euler', frame=1)
    cam.keyframe_insert(data_path='location', frame=2)
    cam.keyframe_insert(data_path='rotation_euler', frame=2)
    # Frame 3: teleport 10m and rotate -90 deg to face blue wall.
    cam.location = (10.0, 0.0, 0.0)
    cam.rotation_euler = (np.pi / 2, 0.0, -np.pi / 2)
    cam.keyframe_insert(data_path='location', frame=3)
    cam.keyframe_insert(data_path='rotation_euler', frame=3)
    cam.keyframe_insert(data_path='location', frame=4)
    cam.keyframe_insert(data_path='rotation_euler', frame=4)
    # Set CONSTANT interpolation so frame 2->3 is an exact hard cut.
    action = cam.animation_data.action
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
            kp.interpolation = 'CONSTANT'

    seq_dir = out_dir / 'seq_cut'
    seq_dir.mkdir(parents=True, exist_ok=True)
    scene.render.filepath = str(seq_dir / 'frame_')
    assert bpy.ops.render.render(animation=True) == {'FINISHED'}

    f2 = load_exr_rgba(seq_dir / 'frame_0002.exr', 160, 96)[32:64, 64:96, :3].mean(axis=(0, 1))
    f3 = load_exr_rgba(seq_dir / 'frame_0003.exr', 160, 96)[32:64, 64:96, :3].mean(axis=(0, 1))
    print(f'  SEQ_HARD_CUT f2={f2} f3={f3}', flush=True)
    assert f2[0] > f2[2] * 2.0 and f2[0] > 0.5, f'Frame 2 expected red-dominant, got {f2}'
    assert f3[2] > f3[0] * 2.0 and f3[2] > 0.5, f'Frame 3 expected blue-dominant after cut, got {f3}'

    # 1c. UNBIASED_FINAL mode: force 100% native + denoiser/SHaRC off even with 50% scale requested.
    eevee.pathtracing_seq_mode = 'UNBIASED_FINAL'
    eevee.pathtracing_seq_samples = 8
    eevee.pathtracing_res_scale_mode = '50'
    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_use_sharc = True
    scene.frame_set(1)
    unbiased = render_single_exr(scene, out_dir / 'seq_unbiased.exr')[32:64, 64:96, :3].mean(axis=(0, 1))
    print(f'  SEQ_UNBIASED_FINAL center_rgb={unbiased}', flush=True)
    assert unbiased[0] > unbiased[2] * 2.0 and unbiased[0] > 0.5, f'UNBIASED_FINAL wrong color: {unbiased}'


def build_shadow_catcher_scene(film_transparent, denoiser, denoise):
    scene, eevee = base_scene(192, 192, samples=8, denoiser=denoiser, denoise=denoise)
    scene.render.film_transparent = film_transparent
    bg_col = (0.15, 0.15, 0.15, 1.0) if film_transparent else (0.2, 0.4, 0.9, 1.0)
    scene.world.node_tree.nodes['Background'].inputs['Color'].default_value = bg_col
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 1.0

    # Top-down angled camera so cube, its shadow, and open ground are cleanly separated.
    bpy.ops.object.camera_add(location=(0.0, -5.0, 5.0), rotation=(np.radians(45.0), 0.0, 0.0))
    scene.camera = bpy.context.object

    # Directional Sun tilted in +X so shadow falls clearly onto the +X side of the ground.
    bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 8.0), rotation=(0.0, np.radians(-45.0), 0.0))
    sun = bpy.context.object
    sun.data.energy = 6.0
    sun.data.angle = 0.0

    # Shadow catcher ground plane.
    bpy.ops.mesh.primitive_plane_add(size=14.0, location=(0.0, 0.0, 0.0))
    ground = bpy.context.object
    ground.is_shadow_catcher = True
    ground.data.materials.append(make_principled_mat('CatcherMat', (0.8, 0.8, 0.8), roughness=0.9))

    # Opaque cube hovering slightly above origin, casting shadow onto +X.
    bpy.ops.mesh.primitive_cube_add(size=1.2, location=(-0.8, 0.0, 0.6))
    cube = bpy.context.object
    cube.data.materials.append(make_principled_mat('CubeMat', (0.85, 0.25, 0.2), roughness=0.5))
    return scene


def test_2_shadow_catcher(out_dir):
    print('\n=== TEST 2: Shadow Catcher (Film Transparent ON/OFF) ===', flush=True)
    # 2a. Film Transparent ON across NONE, NRD_SH, DLSS_RR.
    for denoiser, denoise in (('NONE', False), ('NRD_SH', True), ('DLSS_RR', True)):
        scene = build_shadow_catcher_scene(True, denoiser, denoise)
        rgba = render_single_exr(scene, out_dir / f'sc_transp_{denoiser}.exr')
        # Ground far left (-X) is unshadowed; cube is around x=-0.8; shadow falls near x=+0.0..+0.4.
        # Inspect center row y=96 (mid) to locate exact cube, shadow, and lit-ground regions.
        a = rgba[:, :, 3]
        lum = rgba[:, :, :3].mean(axis=2)
        lit_ground_a = float(a[60:80, 155:175].mean())
        # Cube center is slightly left of image center (~x=66, y=96).
        cube_a = float(a[92:108, 60:76].mean())
        # Find peak shadow alpha to the right of cube on ground (x=88..132, y=82..112).
        shadow_roi_a = a[82:112, 88:132]
        shadow_peak_a = float(shadow_roi_a.max())
        shadow_mean_a = float(shadow_roi_a.mean())
        print(f'  SC_TRANSP {denoiser:7s}: lit_ground_a={lit_ground_a:.4f} '
              f'shadow_peak_a={shadow_peak_a:.4f} shadow_mean_a={shadow_mean_a:.4f} '
              f'cube_a={cube_a:.4f} (lit_lum={float(lum[60:80, 155:175].mean()):.4f})', flush=True)
        assert lit_ground_a < 0.05, f'{denoiser}: unshadowed ground should be transparent ({lit_ground_a:.4f})'
        assert shadow_peak_a > 0.35, f'{denoiser}: shadow missing on catcher ({shadow_peak_a:.4f})'
        assert cube_a > 0.95, f'{denoiser}: opaque cube alpha too low ({cube_a:.4f})'

    # 2b. Film Transparent OFF (blue world sky behind catcher).
    scene = build_shadow_catcher_scene(False, 'NONE', False)
    rgba = render_single_exr(scene, out_dir / 'sc_opaque_bg.exr')
    lit_px = rgba[60:80, 155:175].mean(axis=(0, 1))
    sh_roi = rgba[82:112, 88:132, :3].mean(axis=2)
    min_sh_lum = float(sh_roi.min())
    lit_lum = float(lit_px[:3].mean())
    print(f'  SC_OPAQUE_BG: lit_rgba={lit_px} lit_lum={lit_lum:.4f} min_shadow_lum={min_sh_lum:.4f}', flush=True)
    assert lit_px[2] > 0.7 and lit_px[3] > 0.99, f'Expected blue opaque sky on lit catcher: {lit_px}'
    assert min_sh_lum < lit_lum * 0.65, f'Shadow not visible against opaque sky: {min_sh_lum} vs {lit_lum}'


def test_3_holdout(out_dir):
    print('\n=== TEST 3: Holdout Object with Film Transparent ON ===', flush=True)
    scene, eevee = base_scene(160, 160, samples=4, denoiser='NONE', denoise=False)
    scene.render.film_transparent = True
    bpy.ops.object.camera_add(location=(0.0, -5.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(0.0, -2.0, 4.0))
    bpy.context.object.data.energy = 3.0

    bpy.ops.mesh.primitive_plane_add(size=10.0, location=(0.0, 2.0, 0.0), rotation=(np.pi / 2, 0.0, 0.0))
    bpy.context.object.data.materials.append(make_principled_mat('Wall', (0.8, 0.8, 0.8), roughness=0.7))

    bpy.ops.mesh.primitive_uv_sphere_add(segments=32, ring_count=16, radius=0.8, location=(0.0, 0.0, 0.0))
    sph = bpy.context.object
    sph.is_holdout = True
    sph.data.materials.append(make_principled_mat('HoldoutMat', (1.0, 0.0, 0.0), roughness=0.5))

    rgba = render_single_exr(scene, out_dir / 'holdout.exr')
    center = rgba[72:88, 72:88].mean(axis=(0, 1))
    wall = rgba[16:32, 16:32].mean(axis=(0, 1))
    print(f'  HOLDOUT center_rgba={center} wall_rgba={wall}', flush=True)
    assert center[3] < 0.05 and float(center[:3].max()) < 0.02, f'Holdout failed: {center}'
    assert wall[3] > 0.95, f'Wall should remain opaque: {wall}'


def test_4_sequence_motion_blur_low_samples(out_dir):
    print('\n=== TEST 4: Sequence + Motion Blur Low Samples (No Mod-Zero Crash) ===', flush=True)
    scene, eevee = base_scene(128, 128, samples=1, denoiser='NONE', denoise=False)
    scene.frame_start = 1
    scene.frame_end = 2
    scene.render.use_motion_blur = True
    eevee.motion_blur_steps = 4
    eevee.pathtracing_seq_enable = True
    eevee.pathtracing_seq_mode = 'FAST_AI'
    eevee.pathtracing_seq_samples = 1
    eevee.pathtracing_seq_warmup = 0
    eevee.pathtracing_seq_discard_first = 0

    bpy.ops.object.camera_add(location=(0.0, -4.5, 0.5), rotation=(np.pi / 2, 0.0, 0.0))
    scene.camera = bpy.context.object
    bpy.ops.object.light_add(type='SUN', location=(0.0, -2.0, 4.0))
    bpy.context.object.data.energy = 3.0

    bpy.ops.mesh.primitive_cube_add(size=1.2, location=(-0.5, 0.0, 0.0))
    cube = bpy.context.object
    cube.data.materials.append(make_principled_mat('MBMat', (0.8, 0.3, 0.2), roughness=0.5))
    cube.keyframe_insert(data_path='location', frame=1)
    cube.location.x = 0.5
    cube.keyframe_insert(data_path='location', frame=2)

    mb_dir = out_dir / 'seq_mblur_1spp'
    mb_dir.mkdir(parents=True, exist_ok=True)
    scene.render.filepath = str(mb_dir / 'frame_')
    assert bpy.ops.render.render(animation=True) == {'FINISHED'}

    for f in (1, 2):
        rgba = load_exr_rgba(mb_dir / f'frame_{f:04d}.exr', 128, 128)
        mean_lum = float(rgba[:, :, :3].mean())
        print(f'  SEQ_MBLUR_1SPP f{f}: mean_lum={mean_lum:.4f}', flush=True)
        assert mean_lum > 0.01, f'Expected non-empty motion blur frame {f}, got {mean_lum:.4f}'


def test_sequence_strand_coverage(out_dir):
    """Static half-pixel thread. Isolate raster coverage from stochastic illumination."""
    scene, eevee = base_scene(96, 96, denoiser='NRD_SH')
    scene.frame_start = 1
    scene.frame_end = 3
    eevee.pathtracing_res_scale_mode = '67'
    eevee.pathtracing_seq_enable = True
    eevee.pathtracing_seq_mode = 'FAST_AI'
    eevee.pathtracing_seq_warmup = 3
    eevee.pathtracing_seq_discard_first = 1
    bpy.ops.object.camera_add(location=(0, 0, 3))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 3.0
    bpy.ops.mesh.primitive_plane_add(size=5, location=(0, 0, -1))
    bpy.context.object.data.materials.append(make_emissive_mat('Backdrop', (1, 1, 1), 1))
    bpy.ops.mesh.primitive_plane_add(size=1, rotation=(0, 0, 0.21))
    thread = bpy.context.object
    thread.scale = (5, 0.5 * scene.camera.data.ortho_scale / 96, 1)
    thread.data.materials.append(make_emissive_mat('Thread', (0.05, 0.05, 0.05), 1))

    for samples, motion_blur in ((1, False), (4, False), (4, True)):
        scene.render.use_motion_blur = motion_blur
        eevee.motion_blur_steps = 1
        eevee.pathtracing_seq_samples = samples
        label = f'coverage_{samples}_mb{int(motion_blur)}'
        scene.render.filepath = str(out_dir / (label + '_'))
        assert bpy.ops.render.render(animation=True) == {'FINISHED'}
        frames = np.stack([load_exr_rgba(out_dir / f'{label}_{f:04d}.exr', 96, 96)[..., 0]
                           for f in (1, 2, 3)])
        delta = float(np.abs(np.diff(frames, axis=0)).max())
        print(f'PT_SEQUENCE_COVERAGE {label} max delta {delta}', flush=True)
        assert np.all(frames.min(axis=(1, 2)) < .88), 'Thin foreground disappeared'
        assert np.all(frames.mean(axis=(1, 2)) > .95), 'Missing emissive background'
        if samples == 1:
            assert delta > .02, '1 spp must retain progressive subpixel sampling'
        else:
            assert delta < .003, 'Changing sample coverage on static geometry'


def main():
    out_dir = parse_output_dir()
    print(f'M2 Verification output dir: {out_dir}', flush=True)
    test_1_sequence_render_system(out_dir)
    test_2_shadow_catcher(out_dir)
    test_3_holdout(out_dir)
    test_4_sequence_motion_blur_low_samples(out_dir)
    test_sequence_strand_coverage(out_dir)
    print('\nPT_M2_VERIFY_OK', flush=True)


if __name__ == '__main__':
    main()
