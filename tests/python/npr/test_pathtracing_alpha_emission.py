# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Camera and reflected emission must be linear in the opacity of a black-backed panel."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pathtracing_surface as surface
from test_pathtracing_m2_sequence_shadow_catcher import base_scene, render_single_exr


ROWS = ('unlit', 'lit_add', 'principled')
OPACITIES = (0.25, 0.5, 1.0)
SAMPLES = 16


def panel(kind, alpha):
    obj, bsdf = surface.plane(f'{kind}-{alpha}', 1, 0.95)
    tree = obj.active_material.node_tree
    if kind == 'principled':
        bsdf.inputs['Base Color'].default_value = (0.01, 0.01, 0.01, 1)
        bsdf.inputs['Specular IOR Level'].default_value = 0
        bsdf.inputs['Emission Color'].default_value = (1, 0, 0, 1)
        bsdf.inputs['Emission Strength'].default_value = 1
        bsdf.inputs['Alpha'].default_value = alpha
        return obj

    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (1, 0, 0, 1)
    source = emission
    if kind == 'lit_add':
        # A nonzero diffuse lobe selects the lit surface path without appreciable bounce light.
        source = tree.nodes.new('ShaderNodeAddShader')
        diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
        diffuse.inputs['Color'].default_value = (0.01, 0.01, 0.01, 1)
        tree.links.new(emission.outputs[0], source.inputs[0])
        tree.links.new(diffuse.outputs[0], source.inputs[1])
    mix = tree.nodes.new('ShaderNodeMixShader')
    mix.inputs[0].default_value = alpha
    transparent = tree.nodes.new('ShaderNodeBsdfTransparent')
    tree.links.new(transparent.outputs[0], mix.inputs[1])
    tree.links.new(source.outputs[0], mix.inputs[2])
    tree.links.new(mix.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    return obj


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = surface.SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.world = None
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_use_psr = False
    eevee.pathtracing_max_bounces = 3
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = SAMPLES
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 3
    background, opaque = surface.plane('Backing', 0, 8)
    opaque.inputs['Base Color'].default_value = (0, 0, 0, 1)
    opaque.inputs['Specular IOR Level'].default_value = 0
    panels = []
    for row, kind in enumerate(ROWS):
        for col, alpha in enumerate(OPACITIES):
            obj = panel(kind, alpha)
            obj.location.x = col - 1
            obj.location.y = row - 1
            panels.append(obj)

    def measure(label, transmittance=1.0, blue=None, green=None, background_tr=None):
        eevee.taa_render_samples = SAMPLES
        rgba = render_single_exr(scene, directory / f'{label}.exr')
        if scene.render.film_transparent:
            backend = eevee.pathtracing_active_denoiser_backend
            print('PT_ALPHA_FILM', backend, flush=True)
            assert backend in ('DLSS-RR', 'NRD'), backend
        width = surface.SIZE // 3
        for row, kind in enumerate(ROWS):
            y = row * width
            cells = np.array([rgba[y + 6:y + width - 6, x + 6:x + width - 6].mean(axis=(0, 1))
                              for x in range(0, surface.SIZE, width)])
            values = cells[:, 0]
            print('PT_ALPHA_EMISSION', label, kind, np.round(values, 5), flush=True)
            expected = np.array(OPACITIES) * transmittance
            np.testing.assert_allclose(values, expected, atol=0.04, err_msg=f'{label} {kind}')
            if green is not None:
                np.testing.assert_allclose(cells[:, 1], green, atol=0.04, err_msg=f'{label} {kind}')
            if blue is not None:
                np.testing.assert_allclose(cells[:, 2], blue, atol=0.04, err_msg=f'{label} {kind}')
            if scene.render.film_transparent:
                # A medium behind the panel attenuates the background only.
                miss_tr = transmittance if background_tr is None else background_tr
                alpha = 1 - (1 - np.array(OPACITIES)) * miss_tr
                np.testing.assert_allclose(cells[:, 3], alpha, atol=0.04, err_msg=kind)
                coverage = 1 - (1 - cells[:, 3]) / miss_tr
                np.testing.assert_allclose(values, coverage * transmittance, atol=0.025, err_msg=kind)

    # Rejected raster samples can expose an unlit backing, sky, or a separate lit surface.
    measure('black')
    background.hide_render = True
    measure('sky')

    # Dithered Shader Info needs the camera's lights even when no split light pass is requested.
    bpy.ops.object.light_add(type='SUN', location=(0, 0, 3))
    bpy.context.object.data.energy = 3
    sun = bpy.context.object
    for card in panels[:len(OPACITIES)]:
        tree = card.active_material.node_tree
        emission = next(n for n in tree.nodes if n.type == 'EMISSION')
        info = tree.nodes.new('ShaderNodeShaderInfo')
        tree.links.new(info.outputs['Half-Lambert Factor'], emission.inputs['Color'])
    for backend in ('NONE', 'AUTO'):
        eevee.pathtracing_use_denoise = backend != 'NONE'
        eevee.pathtracing_denoiser_backend = backend
        for split in (False, True):
            scene.view_layers[0].use_pass_diffuse_direct = split
            label = f'shader-info-{backend}-{split}'
            image = render_single_exr(scene, directory / (label + '.exr'))
            width = surface.SIZE // 3
            values = np.array([image[6:width - 6, x + 6:x + width - 6, 0].mean()
                               for x in range(0, surface.SIZE, width)])
            print('PT_CAMERA_SHADER_INFO', label, eevee.pathtracing_active_denoiser_backend,
                  np.round(values, 6), flush=True)
            np.testing.assert_allclose(values, OPACITIES, atol=0.04, err_msg=label)
    scene.view_layers[0].use_pass_diffuse_direct = False
    bpy.data.objects.remove(sun, do_unlink=True)
    for card in panels[:len(OPACITIES)]:
        tree = card.active_material.node_tree
        tree.nodes.remove(next(n for n in tree.nodes if n.bl_idname == 'ShaderNodeShaderInfo'))

    scene.render.film_transparent = True
    eevee.pathtracing_denoiser_backend = 'AUTO'
    eevee.pathtracing_use_denoise = True
    measure('transparent')

    # The camera crosses exactly one unit of neutral absorption in front of every panel.
    bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, 2.5))
    slab = bpy.context.object
    slab.scale = (4, 4, 1)
    material = bpy.data.materials.new('Absorber')
    slab.data.materials.append(material)
    tree = material.node_tree
    tree.nodes.clear()
    output = tree.nodes.new('ShaderNodeOutputMaterial')
    absorption = tree.nodes.new('ShaderNodeVolumeAbsorption')
    absorption.inputs['Density'].default_value = 0.45
    absorption.inputs['Color'].default_value = (0, 0, 0, 1)
    tree.links.new(absorption.outputs[0], output.inputs['Volume'])
    previous_volume = eevee.pathtracing_use_volume, eevee.pathtracing_volume_mode
    eevee.pathtracing_use_volume = True
    eevee.pathtracing_volume_mode = 'LEGACY_BOX'
    measure('transparent-absorption', np.exp(-0.45))
    slab.location.z = 0
    absorption.inputs['Density'].default_value = 1.25
    absorption.inputs['Color'].default_value = (0, 1, 0, 1)
    eevee.pathtracing_res_scale_mode = '67'
    measure('absorption-behind', background_tr=(1 + 2 * np.exp(-1.25)) / 3)
    eevee.pathtracing_res_scale_mode = '100'
    absorption.inputs['Color'].default_value = (0, 0, 0, 1)
    slab.location.z = 2.5
    eevee.pathtracing_use_denoise = False
    scene.render.film_transparent = False

    # In front of a panel the blue medium is always visible. Behind it only the
    # uncovered fraction reaches the camera. Bisect the middle panel with the fog edge.
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (0, 0, 1, 1)
    add = tree.nodes.new('ShaderNodeAddShader')
    tree.links.new(absorption.outputs[0], add.inputs[0])
    tree.links.new(emission.outputs[0], add.inputs[1])
    tree.links.new(add.outputs[0], output.inputs['Volume'])
    absorption.inputs['Density'].default_value = 0.01
    slab.location.x = -2
    coverage = np.array([1.0, 0.5, 0.0])
    transmission = np.exp(-0.01)
    blue = coverage * (1 - transmission) / 0.01
    measure('fog-front', 1 - coverage * (1 - transmission), blue)
    slab.location.z = -0.5
    measure('fog-behind', blue=blue * (1 - np.array(OPACITIES)))
    eevee.pathtracing_use_volume = False
    measure('fog-disabled', blue=0.0)

    # Red foreground, then a half-width blue medium, then a green half-transparent
    # backing. A reduced-resolution ray can end at any of the three depths.
    rear = panel('unlit', 0.5)
    rear.location.z = -2
    rear.scale = (5, 5, 1)
    rear_emission = next(node for node in rear.active_material.node_tree.nodes if node.type == 'EMISSION')
    rear_emission.inputs['Color'].default_value = (0, 1, 0, 1)
    absorption.inputs['Color'].default_value = (0.9, 0.1, 0.5, 1)
    absorption.inputs['Density'].default_value = 1.25
    eevee.pathtracing_use_volume = True
    eevee.pathtracing_res_scale_mode = '67'
    uncovered = 1 - np.array(OPACITIES)
    green = uncovered * 0.5 * (1 - coverage * (1 - np.exp(-1.125)))
    blue = uncovered * coverage * (1 - np.exp(-0.625)) / 0.625
    measure('stack', blue=blue, green=green)
    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_denoiser_backend = 'NRD_SH'
    scene.view_layers[0].use_pass_diffuse_direct = True
    measure('stack-split', blue=blue, green=green)
    scene.view_layers[0].use_pass_diffuse_direct = False
    eevee.pathtracing_denoiser_backend = 'AUTO'
    measure('stack-combined', blue=blue, green=green)
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_res_scale_mode = '100'
    rear.hide_render = True
    slab.hide_render = True
    eevee.pathtracing_use_volume, eevee.pathtracing_volume_mode = previous_volume
    background.hide_render = False
    opaque.inputs['Base Color'].default_value = (0.01, 0.01, 0.01, 1)
    measure('diffuse')
    scene.view_layers[0].use_pass_diffuse_direct = True
    measure('split')
    scene.view_layers[0].use_pass_diffuse_direct = False
    # Neither object shadow visibility nor a Light Path gate should change camera coverage.
    for obj in panels:
        obj.visible_shadow = False
    measure('hidden-shadow')
    for obj in panels:
        obj.visible_shadow = True
    for obj in panels[-len(OPACITIES):]:
        bsdf = obj.active_material.node_tree.nodes['Principled BSDF']
        bsdf.inputs['Transmission Weight'].default_value = 1
        bsdf.inputs['Thin Wall'].default_value = True
        bsdf.inputs['Roughness'].default_value = 0.1
        bsdf.inputs['IOR'].default_value = 1.13
    measure('thin')

    for obj in panels + [background]:
        obj.location.z = 7 - obj.location.z
        obj.rotation_euler.x = np.pi
    mirror_obj, mirror = surface.plane('Mirror', 0, 10)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)
    mirror.inputs['Roughness'].default_value = 0
    measure('reflection')
    eevee.pathtracing_use_psr = True
    measure('psr')

    for obj in panels:
        obj.location.z = 1
        obj.rotation_euler.x = 0
        tree = obj.active_material.node_tree
        mix = next((node for node in tree.nodes if node.type == 'MIX_SHADER'), None)
        if mix:
            path = tree.nodes.new('ShaderNodeLightPath')
            multiply = tree.nodes.new('ShaderNodeMath')
            multiply.operation = 'MULTIPLY'
            multiply.inputs[0].default_value = mix.inputs[0].default_value
            tree.links.new(path.outputs['Is Camera Ray'], multiply.inputs[1])
            tree.links.new(multiply.outputs[0], mix.inputs[0])
    mirror_obj.hide_render = True
    measure('camera-only')

    # Keep one dithered panel at the left. It must not change how the camera
    # medium is combined with the sky or an unrelated shadow catcher.
    for obj in panels:
        obj.hide_render = True
    panels[-3].hide_render = False
    panels[-3].location.y = 0
    background.hide_render = True
    slab.hide_render = False
    slab.location = (0, 0, 2.5)
    tree = slab.active_material.node_tree
    tree.links.new(emission.outputs[0], output.inputs['Volume'])
    eevee.pathtracing_preset = 'CUSTOM'
    eevee.pathtracing_use_volume = True
    eevee.pathtracing_volume_mode = 'LEGACY_BOX'
    eevee.pathtracing_use_psr = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_max_bounces = 1
    eevee.pathtracing_use_denoise = True
    eevee.pathtracing_denoiser_backend = 'AUTO'
    eevee.pathtracing_realtime_1spp = False
    eevee.pathtracing_samples_per_pixel = 3
    eevee.clamp_volume_direct = 0
    eevee.clamp_surface_direct = 1
    scene.world = bpy.data.worlds.new('Sky')
    sky = scene.world.node_tree.nodes['Background'].inputs['Color']
    sky.default_value = emission.inputs['Color'].default_value = (0.75, 0.75, 0.75, 1)
    image = render_single_exr(scene, directory / 'sky-clamp.exr')
    center = surface.SIZE // 2
    if eevee.pathtracing_active_denoiser_backend == 'DLSS-RR':
        np.testing.assert_allclose(image[center-8:center+8, center-8:center+8, :3].mean(axis=(0, 1)),
                                   1, atol=0.04)

    catcher, shader = surface.plane('Catcher', 0, 0.95)
    catcher.is_shadow_catcher = True
    shader.inputs['Base Color'].default_value = (0, 0, 0, 1)
    shader.inputs['Specular IOR Level'].default_value = 0
    sky.default_value = (0, 0, 0, 1)
    eevee.clamp_surface_direct = 0
    # Packed RGB9E5 bits would be a NaN if interpolated as a float.
    color = (0.125, 0.25, 0.96875)
    emission.inputs['Color'].default_value = (*color, 1)
    for transparent in (False, True):
        scene.render.film_transparent = transparent
        image = render_single_exr(scene, directory / f'catcher-{transparent}.exr')
        np.testing.assert_allclose(image[center-8:center+8, center-8:center+8, :3].mean(axis=(0, 1)),
                                   color, atol=0.04)
    print('PT_ALPHA_EMISSION_OK', flush=True)


def check_native_film(directory):
    # Half-opacity checks raster coverage. A fine checker also exposes filter and phase
    # changes in the emissive detail even when the mean opacity remains unchanged.
    scene, eevee = base_scene(surface.SIZE, surface.SIZE, SAMPLES)
    scene.world = None
    scene.render.film_transparent = True
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = SAMPLES
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_max_bounces = 1
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = .9
    card = panel('unlit', .5)
    tree = card.active_material.node_tree
    emission = next(n for n in tree.nodes if n.type == 'EMISSION')
    checker = tree.nodes.new('ShaderNodeTexChecker')
    checker.inputs['Scale'].default_value = 36.5
    tree.links.new(checker.outputs['Color'], emission.inputs['Color'])

    for backend in ('NONE', 'NRD_SH', 'AUTO'):
        eevee.pathtracing_use_denoise = backend != 'NONE'
        eevee.pathtracing_denoiser_backend = backend
        image = render_single_exr(scene, directory / f'film-{backend}.exr')[3:-3, 3:-3]
        assert np.isfinite(image).all() and abs(image[:, :, 3].mean() - .5) < .025
        assert image[:, :, 0].std() > .05
        if backend == 'NONE':
            reference = image
            continue
        error = np.abs(image - reference).mean(axis=(0, 1))
        print('PT_FILM', backend, eevee.pathtracing_active_denoiser_backend, error, flush=True)
        expected = ('NRD',) if backend == 'NRD_SH' else ('NRD', 'DLSS-RR')
        assert eevee.pathtracing_active_denoiser_backend in expected
        assert eevee.pathtracing_active_res_scale == '100%'
        assert error.max() < .001, error


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        check_native_film(Path(directory))
        check(Path(directory))
