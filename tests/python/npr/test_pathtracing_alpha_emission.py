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
from test_pathtracing_m2_sequence_shadow_catcher import render_single_exr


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

    def measure(label, transmittance=1.0):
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
            if scene.render.film_transparent:
                # Unit red loses the same camera throughput as the missed background samples.
                alpha = 1 - (1 - np.array(OPACITIES)) * transmittance
                np.testing.assert_allclose(cells[:, 3], alpha, atol=0.04, err_msg=kind)
                np.testing.assert_allclose(values, cells[:, 3] + transmittance - 1, atol=0.025, err_msg=kind)

    # Rejected raster samples can expose an unlit backing, sky, or a separate lit surface.
    measure('black')
    background.hide_render = True
    measure('sky')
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
    slab.hide_render = True
    eevee.pathtracing_use_volume, eevee.pathtracing_volume_mode = previous_volume
    eevee.pathtracing_use_denoise = False
    scene.render.film_transparent = False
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
    print('PT_ALPHA_EMISSION_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory))
