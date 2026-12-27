# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify PT NaN/Inf/firefly sanitation across extreme materials, volumes, AOVs, res-scale upsample, and NPR alpha."""

import math
from pathlib import Path

import bpy
import gpu
import numpy as np
import OpenImageIO as oiio
from runner import sdk


REQUIRED_PASSES = ('Combined', 'Normal', 'Diffuse Direct', 'Glossy Direct', 'Emission')


def build_extreme_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = 128
    scene.render.resolution_y = 96
    scene.render.resolution_percentage = 100

    vl = bpy.context.view_layer
    vl.use_pass_normal = True
    vl.use_pass_diffuse_direct = True
    vl.use_pass_glossy_direct = True
    vl.use_pass_emit = True

    cam_data = bpy.data.cameras.new('Cam')
    cam = bpy.data.objects.new('Cam', cam_data)
    scene.collection.objects.link(cam)
    cam.location = (0.0, -5.0, 1.4)
    cam.rotation_euler = (math.radians(78.0), 0.0, 0.0)
    scene.camera = cam

    # World with background illumination.
    world = bpy.data.worlds.new('World')
    world.use_nodes = True
    bg = world.node_tree.nodes['Background']
    bg.inputs['Color'].default_value = (0.2, 0.3, 0.5, 1.0)
    bg.inputs['Strength'].default_value = 0.8
    scene.world = world

    # Point light with 0 radius and high energy (classic singular PDF / NaN trigger).
    pt_data = bpy.data.lights.new('SingularPt', 'POINT')
    pt_data.energy = 5000.0
    pt_data.shadow_soft_size = 0.0
    pt = bpy.data.objects.new('SingularPt', pt_data)
    pt.location = (0.0, -1.0, 2.2)
    scene.collection.objects.link(pt)

    # Zero-roughness mirror/glass sphere (IOR=1.0).
    bpy.ops.mesh.primitive_uv_sphere_add(segments=16, ring_count=8, radius=0.6, location=(-1.2, 0.0, 0.7))
    glass = bpy.context.object
    gmat = bpy.data.materials.new('ZeroRoughGlass')
    gmat.use_nodes = True
    gbsdf = gmat.node_tree.nodes['Principled BSDF']
    gbsdf.inputs['Roughness'].default_value = 0.0
    gbsdf.inputs['IOR'].default_value = 1.0
    gbsdf.inputs['Transmission Weight'].default_value = 1.0
    glass.data.materials.append(gmat)

    # Extreme emitter plane (capped well below 10k so any multi-10k YCoCg firefly explosion is caught).
    bpy.ops.mesh.primitive_plane_add(size=0.8, location=(1.2, 0.5, 0.8))
    em = bpy.context.object
    emat = bpy.data.materials.new('ExtremeEmit')
    emat.use_nodes = True
    ebsdf = emat.node_tree.nodes['Principled BSDF']
    ebsdf.inputs['Emission Color'].default_value = (1.0, 0.9, 0.7, 1.0)
    ebsdf.inputs['Emission Strength'].default_value = 500.0
    em.data.materials.append(emat)

    # Bounded Volume cube.
    bpy.ops.mesh.primitive_cube_add(size=3.0, location=(0.0, 0.0, 1.2))
    vol_obj = bpy.context.object
    vmat = bpy.data.materials.new('BoundedVol')
    vmat.use_nodes = True
    vmat.node_tree.nodes.clear()
    vout = vmat.node_tree.nodes.new('ShaderNodeOutputMaterial')
    vp = vmat.node_tree.nodes.new('ShaderNodeVolumePrincipled')
    vp.inputs['Density'].default_value = 0.25
    vp.inputs['Anisotropy'].default_value = 0.75
    vmat.node_tree.links.new(vp.outputs['Volume'], vout.inputs['Volume'])
    vol_obj.data.materials.append(vmat)

    # Semi-transparent NPR plane in front of background (exercises allow_fg_alpha with NPR tree).
    bpy.ops.mesh.primitive_plane_add(size=1.4, location=(0.0, -0.5, 0.9))
    npr_obj = bpy.context.object
    npr_obj.rotation_euler = (math.radians(78.0), 0.0, 0.0)
    nmat = bpy.data.materials.new('SemiTransparentNPR')
    nmat.use_nodes = True
    nmat.surface_render_method = 'BLENDED'
    nbsdf = nmat.node_tree.nodes['Principled BSDF']
    nbsdf.inputs['Base Color'].default_value = (0.9, 0.3, 0.2, 1.0)
    nbsdf.inputs['Alpha'].default_value = 0.4
    npr_tree = bpy.data.node_groups.new('NPRAlphaTree', 'ShaderNodeTree')
    nin = npr_tree.nodes.new('ShaderNodeNPR_Input')
    nout = npr_tree.nodes.new('ShaderNodeNPR_Output')
    npr_tree.links.new(nin.outputs['Combined Color'], nout.inputs['Color'])
    nout.inputs['Alpha'].default_value = 0.4
    nmat.node_tree.nodes['Material Output'].nprtree = npr_tree
    npr_obj.data.materials.append(nmat)

    return scene


def attach_glare_compositor(scene):
    tree = bpy.data.node_groups.new('PTNanComp', 'CompositorNodeTree')
    tree.interface.new_socket(name='Image', in_out='OUTPUT', socket_type='NodeSocketColor')
    scene.compositing_node_group = tree
    scene.use_nodes = True
    scene.render.use_compositing = True
    rl = tree.nodes.new('CompositorNodeRLayers')
    glare = tree.nodes.new('CompositorNodeGlare')
    if 'Type' in glare.inputs:
        glare.inputs['Type'].default_value = 'Fog Glow'
    out = tree.nodes.new('NodeGroupOutput')
    tree.links.new(rl.outputs['Image'], glare.inputs['Image'])
    tree.links.new(glare.outputs['Image'], out.inputs['Image'])


def read_multilayer_passes(exr_path: Path) -> dict[str, np.ndarray]:
    reader = oiio.ImageInput.open(str(exr_path))
    assert reader is not None, f'Could not open multilayer EXR {exr_path}: {oiio.geterror()}'
    passes = {}
    try:
        subimage = 0
        while reader.seek_subimage(subimage, 0):
            spec = reader.spec()
            arr = np.asarray(reader.read_image(format=oiio.FLOAT), dtype=np.float32).reshape(
                spec.height, spec.width, spec.nchannels
            )
            layer_name = spec.get_string_attribute('oiio:subimagename')
            if not layer_name and spec.channelnames:
                parts = spec.channelnames[0].rsplit('.', 2)
                layer_name = parts[-2] if len(parts) >= 2 else spec.channelnames[0]
            # OIIO subimage name may look like "ViewLayer.Combined" -> normalize to pass suffix.
            short_name = layer_name.split('.')[-1]
            passes[short_name] = np.flipud(arr).copy()
            subimage += 1
    finally:
        reader.close()
    return passes


def verify_render_finite(scene, out_dir: Path, tag: str, peak_limit: float = 5000.0) -> None:
    path = out_dir / f'{tag}.exr'
    if hasattr(scene.render.image_settings, 'media_type'):
        scene.render.image_settings.media_type = 'MULTI_LAYER_IMAGE'
    scene.render.image_settings.file_format = 'OPEN_EXR_MULTILAYER'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}

    passes = read_multilayer_passes(path)
    for pname in REQUIRED_PASSES:
        assert pname in passes, f'{tag}: missing enabled pass {pname!r} (got {sorted(passes.keys())})'
        arr = passes[pname]
        nan_cnt = int(np.isnan(arr).sum())
        inf_cnt = int(np.isinf(arr).sum())
        assert nan_cnt == 0 and inf_cnt == 0, f'{tag}/{pname}: nan={nan_cnt} inf={inf_cnt}'
        peak = float(np.max(np.abs(arr)))
        assert peak < peak_limit, f'{tag}/{pname}: unbounded firefly/YCoCg peak={peak:.2f} >= {peak_limit}'

    combined = passes['Combined']
    h, w, _ = combined.shape
    # Verify semi-transparent NPR center pixel is neither missing (0) nor opaque-clipped (1) with film transparent.
    center_alpha = float(combined[h // 2 - 4:h // 2 + 4, w // 2 - 4:w // 2 + 4, 3].mean())
    assert 0.1 < center_alpha < 0.95, f'{tag}: unexpected center NPR alpha={center_alpha}'


def main() -> None:
    gpu.init()
    scene = build_extreme_scene()
    if gpu.platform.backend_type_get() != 'VULKAN' or not scene.eevee.is_hardware_raytracing_supported:
        raise RuntimeError('Vulkan hardware ray tracing is required for pt-nan-firefly-stability')

    scene.render.film_transparent = True
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 4
    eevee.taa_render_samples = 4
    eevee.pathtracing_use_sharc = True
    eevee.pathtracing_use_volume = True
    eevee.pathtracing_res_scale_mode = '100'

    out_dir = sdk.out_dir()
    eevee.pathtracing_use_denoise = False
    verify_render_finite(scene, out_dir, 'raw_extreme', peak_limit=5000.0)

    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_denoiser_backend = 'AUTO'
    verify_render_finite(scene, out_dir, 'denoised_extreme', peak_limit=5000.0)

    # Guard against YCoCg/upsample + compositor firefly explosion at 0.67 tracing scale with NPR + denoiser.
    attach_glare_compositor(scene)
    eevee.pathtracing_res_scale_mode = '67'
    eevee.pathtracing_use_denoise = True
    verify_render_finite(scene, out_dir, 'scale67_denoised_comp', peak_limit=5000.0)

    print('PT_NAN_FIREFLY_STABILITY_OK', flush=True)


if __name__ == '__main__':
    main()
