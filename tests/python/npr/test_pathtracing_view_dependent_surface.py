# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Regression test for view-dependent MAT_PIPE_PT_SURFACE materials across clip.w <= 0."""

from pathlib import Path
import os
import sys
import tempfile

import bpy
import gpu
from mathutils import Vector
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pathtracing_surface as surface


def setup_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = surface.SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_max_bounces = 3

    # Dark world so reflected energy comes strictly from the view-dependent card.
    world = bpy.data.worlds.new('World')
    scene.world = world
    world.node_tree.nodes['Background'].inputs[0].default_value = (0, 0, 0, 1)

    bpy.ops.object.camera_add(location=(0, -6.0, 2.5))
    cam = bpy.context.object
    cam.data.type = 'PERSP'
    cam.data.lens = 35
    cam.data.clip_end = 2000.0
    scene.camera = cam

    # Large smooth metallic mirror floor.
    _, mirror = surface.plane('Mirror', 0.0, 60.0)
    mirror.inputs['Metallic'].default_value = 1.0
    mirror.inputs['Roughness'].default_value = 0.0
    mirror.inputs['Base Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    return scene, eevee, cam


def build_window_depth_card(name, z, size):
    card, _ = surface.plane(name, z, size)
    card.rotation_euler = (np.pi, 0.0, 0.0)
    mat = card.active_material
    mat.surface_render_method = 'BLENDED'
    tree = mat.node_tree
    tree.nodes.clear()

    out_node = tree.nodes.new('ShaderNodeOutputMaterial')
    trans = tree.nodes.new('ShaderNodeBsdfTransparent')
    emit = tree.nodes.new('ShaderNodeEmission')
    add = tree.nodes.new('ShaderNodeAddShader')

    tc = tree.nodes.new('ShaderNodeTexCoord')
    sep_win = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(tc.outputs['Window'], sep_win.inputs['Vector'])

    geom = tree.nodes.new('ShaderNodeNewGeometry')
    vt_pos = tree.nodes.new('ShaderNodeVectorTransform')
    vt_pos.vector_type = 'POINT'
    vt_pos.convert_from = 'CAMERA'
    vt_pos.convert_to = 'WORLD'
    vt_pos.inputs['Vector'].default_value = (0.0, 0.0, 0.0)

    vt_fwd = tree.nodes.new('ShaderNodeVectorTransform')
    vt_fwd.vector_type = 'VECTOR'
    vt_fwd.convert_from = 'CAMERA'
    vt_fwd.convert_to = 'WORLD'
    vt_fwd.inputs['Vector'].default_value = (0.0, 0.0, 1.0)

    sub = tree.nodes.new('ShaderNodeVectorMath')
    sub.operation = 'SUBTRACT'
    tree.links.new(geom.outputs['Position'], sub.inputs[0])
    tree.links.new(vt_pos.outputs['Vector'], sub.inputs[1])

    dot = tree.nodes.new('ShaderNodeVectorMath')
    dot.operation = 'DOT_PRODUCT'
    tree.links.new(sub.outputs['Vector'], dot.inputs[0])
    tree.links.new(vt_fwd.outputs['Vector'], dot.inputs[1])

    # Clamp signed view depth into [0, 1] for a clean visual green ramp without Inf/NaN.
    map_r = tree.nodes.new('ShaderNodeMapRange')
    map_r.clamp = True
    map_r.inputs['From Min'].default_value = -5.0
    map_r.inputs['From Max'].default_value = 15.0
    map_r.inputs['To Min'].default_value = 0.0
    map_r.inputs['To Max'].default_value = 1.0
    tree.links.new(dot.outputs['Value'], map_r.inputs['Value'])

    comb = tree.nodes.new('ShaderNodeCombineColor')
    tree.links.new(sep_win.outputs['X'], comb.inputs['Red'])
    tree.links.new(map_r.outputs['Result'], comb.inputs['Green'])
    tree.links.new(sep_win.outputs['Y'], comb.inputs['Blue'])

    tree.links.new(comb.outputs['Color'], emit.inputs['Color'])
    emit.inputs['Strength'].default_value = 1.0
    tree.links.new(trans.outputs[0], add.inputs[0])
    tree.links.new(emit.outputs[0], add.inputs[1])
    tree.links.new(add.outputs[0], out_node.inputs['Surface'])
    return card


def build_window_xy_card(name, z, size):
    card, _ = surface.plane(name, z, size)
    card.rotation_euler = (np.pi, 0.0, 0.0)
    mat = card.active_material
    tree = mat.node_tree
    tree.nodes.clear()

    out_node = tree.nodes.new('ShaderNodeOutputMaterial')
    emit = tree.nodes.new('ShaderNodeEmission')
    tc = tree.nodes.new('ShaderNodeTexCoord')
    sep_win = tree.nodes.new('ShaderNodeSeparateXYZ')
    comb = tree.nodes.new('ShaderNodeCombineColor')

    tree.links.new(tc.outputs['Window'], sep_win.inputs['Vector'])
    # Red = Window.Y (vertical screen coordinate), Green = Window.X (horizontal).
    tree.links.new(sep_win.outputs['Y'], comb.inputs['Red'])
    tree.links.new(sep_win.outputs['X'], comb.inputs['Green'])
    comb.inputs['Blue'].default_value = 0.1
    tree.links.new(comb.outputs['Color'], emit.inputs['Color'])
    emit.inputs['Strength'].default_value = 1.0
    tree.links.new(emit.outputs[0], out_node.inputs['Surface'])
    return card


def assert_continuous_axis(values, name, limit=0.08):
    max_step = float(np.max(np.abs(np.diff(values))))
    print(f'PT_VIEW_DEP_STEP {name}={max_step:.4f}', flush=True)
    assert max_step < limit, f'Discontinuity in {name}: max step {max_step:.4f} >= {limit}'


def check_angled_straddle(scene, eevee, cam, directory):
    # At this slope the reflected hits cross the eye plane in the bottom half of
    # the frame, while the ceiling card remains invisible to primary rays.
    cam.location = Vector((0.0, -1.25, 2.5))
    cam.rotation_euler = (Vector((0.0, 0.0, 0.0)) - cam.location).to_track_quat('-Z', 'Y').to_euler()
    build_window_depth_card('StraddlingViewCard', 3.0, 60.0)

    for psr in (True, False):
        eevee.pathtracing_use_psr = psr
        rgb = surface.render(scene, directory / f'view_dep_psr_{psr}.exr', 4)
        print(
            'PT_VIEW_DEP',
            f'psr={psr}',
            'min=', rgb.min(axis=(0, 1)),
            'max=', rgb.max(axis=(0, 1)),
            'mean=', rgb.mean(axis=(0, 1)),
            flush=True,
        )
        assert np.isfinite(rgb).all(), 'Non-finite pixels detected'
        # Because Window is L-infinity projected to [0, 1]^2 in MAT_HIT_EVAL and emission strength is
        # 1.0, no channel may blow up across clip.w == 0.
        assert rgb.max() <= 1.25, f'Expected bounded reflection across clip.w<=0, got max={rgb.max()}'
        assert rgb[:, :, 0].max() > 0.2, 'Expected non-zero Window.X-driven red reflection'
        # The green ramp maps depth zero to 0.25. Check both sides on the same
        # column so this test cannot pass with only front-facing hits.
        depth = rgb[4:-4, surface.SIZE // 2, 1]
        print('PT_SIGNED_DEPTH_RAMP', depth.min(), depth.max(), flush=True)
        assert 0.15 < depth.min() < 0.245 and depth.max() > 0.29
        assert_continuous_axis(rgb[4:-4, surface.SIZE // 2, 0], 'crossing_window_x')
        assert rgb[:, :, 2].max() > 0.2, 'Expected non-zero Window.Y-driven blue reflection'


def check_top_down_behind_camera(scene, eevee, cam, directory):
    # Reproduce the overhead SkyDome geometry: camera at z=15 looking straight down (-Z, up=+Y)
    # reflecting a ceiling card at z=400 (clip.w ~= -385 < 0 everywhere), straddling both
    # clip.y == 0 and clip.x == 0 right across the center of the frame.
    cam.location = Vector((0.0, 0.0, 15.0))
    cam.rotation_euler = (0.0, 0.0, 0.0)
    build_window_xy_card('OverheadBehindCameraCard', 400.0, 1000.0)

    lo = int(surface.SIZE * 0.20)
    hi = int(surface.SIZE * 0.80)

    for psr in (True, False):
        eevee.pathtracing_use_psr = psr
        rgb = surface.render(scene, directory / f'view_dep_topdown_psr_{psr}.exr', 4)
        assert np.isfinite(rgb).all(), 'Non-finite pixels detected in top-down render'
        assert rgb.max() <= 1.25, f'Expected bounded top-down reflection, got max={rgb.max()}'

        # image.pixels row 0 is the bottom of the frame (Window.Y=0); row -1 is the top (Window.Y=1).
        row_red = rgb[lo:hi, lo:hi, 0].mean(axis=1)
        col_green = rgb[lo:hi, lo:hi, 1].mean(axis=0)
        print(
            'PT_VIEW_DEP_TOPDOWN',
            f'psr={psr}',
            f'red=({row_red[0]:.3f}->{row_red[-1]:.3f})',
            f'green=({col_green[0]:.3f}->{col_green[-1]:.3f})',
            flush=True,
        )
        # Orientation check: right-side-up, not inverted like raw clip.xy / clip.w.
        assert row_red[-1] - row_red[0] > 0.25, (
            f'Expected top-of-frame Window.Y > bottom-of-frame, got {row_red[0]:.3f}->{row_red[-1]:.3f}'
        )
        assert col_green[-1] - col_green[0] > 0.25, (
            f'Expected right-of-frame Window.X > left-of-frame, got {col_green[0]:.3f}->{col_green[-1]:.3f}'
        )
        # Smooth continuity check across clip.y == 0 and clip.x == 0 (fails on max(clip.w, 1e-5f)).
        assert_continuous_axis(row_red, f'topdown_psr_{psr}_red_rows')
        assert_continuous_axis(col_green, f'topdown_psr_{psr}_green_cols')

    # Rotate camera 90 degrees around Z without modifying geometry or materials and confirm that
    # Window.X / Window.Y gradients rotate with the camera.
    cam.rotation_euler = (0.0, 0.0, np.pi * 0.5)
    eevee.pathtracing_use_psr = True
    rgb_rot = surface.render(scene, directory / 'view_dep_topdown_rot90.exr', 4)
    assert np.isfinite(rgb_rot).all(), 'Non-finite pixels detected in rotated top-down render'
    row_red_rot = rgb_rot[lo:hi, lo:hi, 0].mean(axis=1)
    col_green_rot = rgb_rot[lo:hi, lo:hi, 1].mean(axis=0)
    print(
        'PT_VIEW_DEP_ROT90',
        f'red=({row_red_rot[0]:.3f}->{row_red_rot[-1]:.3f})',
        f'green=({col_green_rot[0]:.3f}->{col_green_rot[-1]:.3f})',
        flush=True,
    )
    assert row_red_rot[-1] - row_red_rot[0] > 0.25, (
        f'Expected rotated top-down Window.Y gradient to follow camera, '
        f'got {row_red_rot[0]:.3f}->{row_red_rot[-1]:.3f}'
    )
    assert col_green_rot[-1] - col_green_rot[0] > 0.25, (
        f'Expected rotated top-down Window.X gradient to follow camera, '
        f'got {col_green_rot[0]:.3f}->{col_green_rot[-1]:.3f}'
    )
    assert_continuous_axis(row_red_rot, 'topdown_rot90_red_rows')
    assert_continuous_axis(col_green_rot, 'topdown_rot90_green_cols')


def check_window_texture_footprint(directory):
    from material_compat_test_utils import glsl

    scene, eevee, cam = setup_scene()
    cam.location = (0, 0, 15)
    cam.rotation_euler = (0, 0, 0)
    eevee.pathtracing_use_psr = True
    # One lattice step on this card spans several camera pixels. The first row of the
    # LUT is white, so choosing a coarser mip blends in black from the other rows.
    card = build_window_xy_card('Window LUT', 400, 32000)
    tree = card.active_material.node_tree
    lut = bpy.data.images.new('Window ramp', width=64, height=32, float_buffer=True)
    pixels = np.zeros((32, 64, 4), dtype=np.float32)
    pixels[:, :, 3] = 1.0
    pixels[0, :, :3] = 1.0
    lut.pixels.foreach_set(pixels.ravel())
    lut.update()
    image = tree.nodes.new('ShaderNodeImageToClosure')
    image.image = lut
    shader = glsl(tree, """
        vec3 probe(sampler2D image, vec3 screen) {
            vec2 uv = vec2(screen.y, 0.5 / 32.0);
            return vec3(texture(image, uv).r, textureLod(image, uv, 0.0).r,
                        textureLod(image, uv, 3.0).r);
        }
    """, 'probe')
    tree.links.new(image.outputs[0], shader.inputs['image'])
    tree.links.new(tree.nodes['Texture Coordinate'].outputs['Window'], shader.inputs['screen'])
    tree.links.new(shader.outputs[0], tree.nodes['Emission'].inputs['Color'])
    rgb = surface.render(scene, directory / 'window_lut.exr', 1)
    center = rgb[24:72, 24:72]
    print('PT_WINDOW_LUT', center.mean(axis=(0, 1)), flush=True)
    assert center[:, :, 1].min() > 0.9 and center[:, :, 2].max() < 0.25
    np.testing.assert_allclose(center[:, :, 0], center[:, :, 1], atol=0.02)

    # The ordinary Image Texture path supplies textureGrad with derivatives of its
    # input. It must still choose a coarser mip when the same coordinate is scaled.
    tex = tree.nodes.new('ShaderNodeTexImage')
    tex.image = lut
    coord = tree.nodes.new('ShaderNodeCombineXYZ')
    coord.inputs['Y'].default_value = 0.5 / 32.0
    scale = tree.nodes.new('ShaderNodeMath')
    scale.operation = 'MULTIPLY'
    tree.links.new(tree.nodes['Separate XYZ'].outputs['Y'], scale.inputs[0])
    tree.links.new(scale.outputs[0], coord.inputs['X'])
    tree.links.new(coord.outputs[0], tex.inputs['Vector'])
    tree.links.new(tex.outputs['Color'], tree.nodes['Emission'].inputs['Color'])
    for factor in (1, 12):
        scale.inputs[1].default_value = factor
        rgb = surface.render(scene, directory / f'window_image_{factor}.exr', 1)
        red = rgb[24:72, 24:72, 0]
        print('PT_WINDOW_IMAGE', factor, red.min(), red.max(), flush=True)
        if factor == 1:
            assert red.min() > 0.9
        else:
            assert red.max() < 0.3


def check_ortho_incoming(directory):
    scene, eevee, cam = setup_scene()
    cam.data.type = 'ORTHO'
    cam.data.ortho_scale = 10
    cam.location = (0, 0, 15)
    cam.rotation_euler = (0, 0, 0)
    eevee.pathtracing_use_psr = True
    card = build_window_xy_card('Parallel view rays', 16, 20)
    tree = card.active_material.node_tree
    geom = tree.nodes.new('ShaderNodeNewGeometry')
    tree.links.new(geom.outputs['Incoming'], tree.nodes['Emission'].inputs['Color'])
    rgb = surface.render(scene, directory / 'ortho_incoming.exr', 1)
    center = rgb[24:72, 24:72]
    print('PT_ORTHO_INCOMING', center.mean(axis=(0, 1)), flush=True)
    assert center[:, :, 2].min() > 0.9 and center[:, :, :2].max() < 0.02


def check_view_only_light_path():
    scene, eevee, cam = setup_scene()
    cam.data.type = 'ORTHO'
    cam.data.ortho_scale = 10
    cam.location = (0, 0, 15)
    cam.rotation_euler = (0, 0, 0)
    eevee.pathtracing_use_psr = True
    eevee.taa_samples = 1
    eevee.taa_render_samples = 1
    eevee.use_taa_reprojection = False

    # The mirror sees the card's emission. Selecting the camera branch on a view
    # refresh would instead bake transparency into the reflected surface.
    card = build_window_xy_card('Camera-transparent ceiling', 16, 20)
    tree = card.active_material.node_tree
    path = tree.nodes.new('ShaderNodeLightPath')
    transparent = tree.nodes.new('ShaderNodeBsdfTransparent')
    mix = tree.nodes.new('ShaderNodeMixShader')
    tree.links.new(path.outputs['Is Camera Ray'], mix.inputs[0])
    tree.links.new(tree.nodes['Emission'].outputs[0], mix.inputs[1])
    tree.links.new(transparent.outputs[0], mix.inputs[2])
    tree.links.new(mix.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    # Red and green follow the view. Blue follows the card, proving the view moved.
    generated = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(tree.nodes['Texture Coordinate'].outputs['Generated'], generated.inputs[0])
    tree.links.new(generated.outputs['X'], tree.nodes['Combine Color'].inputs['Blue'])

    area = next(area for area in bpy.context.screen.areas if area.type == 'VIEW_3D')
    region = next(region for region in area.regions if region.type == 'WINDOW')
    space = area.spaces.active
    space.shading.type = 'RENDERED'
    space.shading.use_scene_world_render = True
    space.shading.use_scene_lights_render = True
    space.overlay.show_overlays = False
    bpy.context.view_layer.update()
    size = surface.SIZE
    projection = cam.calc_matrix_camera(bpy.context.evaluated_depsgraph_get(), x=size, y=size)
    view = cam.matrix_world.inverted()
    target = gpu.types.GPUOffScreen(size, size, format='RGBA32F')
    try:
        # Reuse one viewport and change only its view matrix so the depsgraph
        # and TLAS stay unchanged across the pans.
        for x in (0, 4, -4, 0):
            view[0][3] = -x
            target.draw_view3d(scene, bpy.context.view_layer, space, region, view, projection,
                               do_color_management=False, draw_background=True)
            pixels = np.array(target.texture_color.read(), dtype=np.float32).reshape(size, size, 4)
            center = pixels[40:56, 40:56, :3].mean(axis=(0, 1))
            print('PT_VIEW_LIGHT_PATH', x, center, flush=True)
            np.testing.assert_allclose(center, (0.5, 0.5, 0.5 + x / 20), atol=0.06)
    finally:
        target.free()


def check_shadow_coordinates(directory):
    from test_shadow_precision_penumbra import fixture, render_mask

    scene = fixture(96, mode='PCF', quality=8)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.ray_tracing_options.use_hardware_shadows = False
    blocker = bpy.data.objects['Blocker']
    tree = blocker.active_material.node_tree
    output = next(node for node in tree.nodes if node.type == 'OUTPUT_MATERIAL')
    ray_output = tree.nodes.new('ShaderNodeOutputRaySurface')
    ray = tree.nodes.new('ShaderNodeBsdfTransparent')
    tree.links.new(ray.outputs[0], ray_output.inputs['Surface'])
    texture = tree.nodes.new('ShaderNodeTexImage')
    texture.image = bpy.data.images.new('Ray coordinate ramp', 64, 4, alpha=True, float_buffer=True)
    texture.image.pixels[:] = [
        value for _y in range(4) for x in range(64) for value in ((x + 0.5) / 64,) * 3 + (1,)
    ]
    texture.image.update()
    texture.interpolation = 'Closest'
    texture.extension = 'EXTEND'
    tree.links.new(texture.outputs['Color'], ray.inputs['Color'])
    window = tree.nodes.new('ShaderNodeTexCoord').outputs['Window']
    buffer_uv = tree.nodes.new('ShaderNodeRenderInfo').outputs['Buffer UV']

    # The sun projects one shadow through the same horizontal position at every height.
    # The camera is at z=6. Symmetric depths must have identical orientation and scale.
    for z in (1, 6, 11):
        blocker.location.z = z - 1
        for socket in (window, buffer_uv):
            tree.links.new(socket, texture.inputs['Vector'])
            pixels, _ = render_mask(scene, directory / f'shadow_{z}_{socket.name}.exr')
            samples = pixels[48, [24, 52, 60, 72, 84], 0]
            print('PT_SHADOW_COORD', z, socket.name, samples, flush=True)
            expected = [1, 0.5546875, 0.6484375, 0.8046875, 0.9609375] if z != 6 else [1] * 5
            np.testing.assert_allclose(samples, expected, atol=0.015)
            if socket == window:
                window_samples = samples
            else:
                np.testing.assert_allclose(samples, window_samples, atol=0.015)


def check(directory):
    scene, eevee, cam = setup_scene()
    check_angled_straddle(scene, eevee, cam, directory)

    scene, eevee, cam = setup_scene()
    check_top_down_behind_camera(scene, eevee, cam, directory)
    check_ortho_incoming(directory)
    check_window_texture_footprint(directory)
    check_shadow_coordinates(directory)
    check_view_only_light_path()


if __name__ == '__main__':
    gpu.init()
    if bpy.context.scene.eevee.is_hardware_raytracing_supported:
        out_dir = os.environ.get('BLENDER_TEST_OUTPUT_DIR')
        if out_dir:
            check(Path(out_dir))
        else:
            with tempfile.TemporaryDirectory() as tmp:
                check(Path(tmp))
        print('PT_VIEW_DEPENDENT_SURFACE_OK', flush=True)
    else:
        print('Skipping PT view-dependent surface test without hardware ray tracing')
