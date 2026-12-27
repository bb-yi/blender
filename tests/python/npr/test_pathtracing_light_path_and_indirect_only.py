# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify Light Path ray-length fade, BASE_INDIRECT_ONLY raster hide, and Ray Surface camera transparency."""

from pathlib import Path
import tempfile

import bpy
import numpy as np


def _configure_pt(scene, size=96, samples=4):
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = size
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.render.film_transparent = False
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'
    scene.world = bpy.data.worlds.new('BlackWorld')
    scene.world.use_nodes = True
    bg = scene.world.node_tree.nodes.get('Background')
    if bg:
        bg.inputs['Color'].default_value = (0.0, 0.0, 0.0, 1.0)
        bg.inputs['Strength'].default_value = 0.0
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.taa_render_samples = samples
    eevee.taa_samples = samples


def _render_np(scene, path):
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    img = bpy.data.images.load(str(path), check_existing=False)
    arr = np.asarray(img.pixels[:], dtype=np.float32).reshape(img.size[1], img.size[0], 4)
    bpy.data.images.remove(img)
    assert np.isfinite(arr).all(), 'Non-finite pixels rendered'
    return arr


def test_indirect_only_and_ray_surface_cam_transparent(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=64, samples=8)

    bpy.ops.object.camera_add(location=(0.0, 0.0, 5.0))
    scene.camera = bpy.context.object

    bpy.ops.mesh.primitive_plane_add(size=10.0, location=(0.0, 0.0, 0.0))
    floor = bpy.context.object
    fmat = bpy.data.materials.new('Floor')
    fmat.use_nodes = True
    fp = fmat.node_tree.nodes['Principled BSDF']
    fp.inputs['Base Color'].default_value = (1.0, 1.0, 1.0, 1.0)
    fp.inputs['Roughness'].default_value = 1.0
    floor.data.materials.append(fmat)

    bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 6.0))
    bpy.context.object.data.energy = 2.0
    bpy.context.object.data.angle = 0.0

    # 1. BASE_INDIRECT_ONLY collection occluder: must be invisible to camera yet cast shadow.
    ind_col = bpy.data.collections.new('IndirectOnlyCol')
    scene.collection.children.link(ind_col)
    bpy.ops.mesh.primitive_plane_add(size=2.0, location=(0.0, 0.0, 1.5))
    caster = bpy.context.object
    for col in list(caster.users_collection):
        col.objects.unlink(caster)
    ind_col.objects.link(caster)
    cmat = bpy.data.materials.new('RedCaster')
    cmat.use_nodes = True
    cp = cmat.node_tree.nodes['Principled BSDF']
    cp.inputs['Base Color'].default_value = (1.0, 0.0, 0.0, 1.0)
    cp.inputs['Roughness'].default_value = 1.0
    caster.data.materials.append(cmat)

    vl_col = bpy.context.view_layer.layer_collection.children['IndirectOnlyCol']
    vl_col.indirect_only = True
    img = _render_np(scene, directory / 'indirect_only.exr')
    center = img[32, 32, :3]
    corner = img[4, 4, :3]
    print('PT_INDIRECT_ONLY', center, corner, flush=True)
    # Center is shadowed on white floor and receives red indirect bounce from the hidden caster above.
    # If leaked to camera, the lit red plane itself would appear (~0.63 red, not ~0.07 bounce).
    assert corner.mean() > 0.25, f'Lit corner too dark: {corner}'
    assert center.mean() < corner.mean() * 0.35, f'Indirect-only caster failed to cast shadow: {center} vs {corner}'
    assert center[0] < 0.25, f'Indirect-only caster leaked to camera: {center}'
    assert center[0] > center[1] + 0.01, f'Expected red indirect bounce from indirect-only caster: {center}'

    # 2. Ray Surface + camera-transparent Material Output must not double-attenuate foreground.
    vl_col.indirect_only = False
    tree = cmat.node_tree
    tree.nodes.clear()
    out = tree.nodes.new('ShaderNodeOutputMaterial')
    lp = tree.nodes.new('ShaderNodeLightPath')
    mix = tree.nodes.new('ShaderNodeMixShader')
    diff = tree.nodes.new('ShaderNodeBsdfDiffuse')
    trans = tree.nodes.new('ShaderNodeBsdfTransparent')
    tree.links.new(lp.outputs['Is Camera Ray'], mix.inputs['Fac'])
    tree.links.new(diff.outputs[0], mix.inputs[1])
    tree.links.new(trans.outputs[0], mix.inputs[2])
    tree.links.new(mix.outputs[0], out.inputs['Surface'])

    ray_out = tree.nodes.new('ShaderNodeOutputRaySurface')
    ray_trans = tree.nodes.new('ShaderNodeBsdfTransparent')
    ray_trans.inputs['Color'].default_value = (0.5, 0.5, 0.5, 1.0)
    tree.links.new(ray_trans.outputs[0], ray_out.inputs['Surface'])

    img_rs = _render_np(scene, directory / 'ray_surface_cam_trans.exr')
    ratio = float(img_rs[32, 32, 0]) / max(float(img_rs[4, 4, 0]), 1e-5)
    print('PT_RAY_SURFACE_CAM_TRANS ratio=', ratio, flush=True)
    # Single shadow attenuation ~0.5 (not 0.25 double attenuation!).
    assert abs(ratio - 0.5) < 0.08, f'Expected ~0.5 single shadow attenuation, got {ratio}'

    # 3. Ray Length -> Map Range fade: shadow present near (z=1.5), faded out when blocker raised far (z=6.0).
    tree.nodes.remove(ray_out)
    ray_fade_mix = tree.nodes.new('ShaderNodeMixShader')
    mr = tree.nodes.new('ShaderNodeMapRange')
    mr.inputs['From Min'].default_value = 2.0
    mr.inputs['From Max'].default_value = 4.0
    mr.inputs['To Min'].default_value = 0.0
    mr.inputs['To Max'].default_value = 1.0
    mr.clamp = True
    tree.links.new(lp.outputs['Ray Length'], mr.inputs['Value'])
    tree.links.new(mr.outputs['Result'], ray_fade_mix.inputs['Fac'])
    tree.links.new(diff.outputs[0], ray_fade_mix.inputs[1])
    tree.links.new(trans.outputs[0], ray_fade_mix.inputs[2])
    cam_mix = tree.nodes.new('ShaderNodeMixShader')
    tree.links.new(lp.outputs['Is Camera Ray'], cam_mix.inputs['Fac'])
    tree.links.new(ray_fade_mix.outputs[0], cam_mix.inputs[1])
    tree.links.new(trans.outputs[0], cam_mix.inputs[2])
    tree.links.new(cam_mix.outputs[0], out.inputs['Surface'])

    caster.location.z = 1.0
    img_near = _render_np(scene, directory / 'rl_near.exr')
    r_near = float(img_near[32, 32, 0]) / max(float(img_near[4, 4, 0]), 1e-5)
    caster.location.z = 4.5
    img_far = _render_np(scene, directory / 'rl_far.exr')
    r_far = float(img_far[32, 32, 0]) / max(float(img_far[4, 4, 0]), 1e-5)
    print('PT_RAY_LENGTH_FADE near=', r_near, 'far=', r_far, flush=True)
    assert r_near < 0.25, f'Near shadow missing: {r_near}'
    assert r_far > 0.85, f'Far shadow did not fade out: {r_far}'


def main():
    with tempfile.TemporaryDirectory() as td:
        test_indirect_only_and_ray_surface_cam_transparent(Path(td))
    print('PT_LIGHT_PATH_AND_INDIRECT_ONLY_OK', flush=True)


if __name__ == '__main__':
    main()
