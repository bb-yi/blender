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

    def measure(label):
        rgb = surface.render(scene, directory / f'{label}.exr', SAMPLES)
        width = surface.SIZE // 3
        for row, kind in enumerate(ROWS):
            y = row * width
            values = [rgb[y + 6:y + width - 6, x + 6:x + width - 6, 0].mean()
                      for x in range(0, surface.SIZE, width)]
            print('PT_ALPHA_EMISSION', label, kind, np.round(values, 5), flush=True)
            np.testing.assert_allclose(values, OPACITIES, atol=0.04, err_msg=f'{label} {kind}')

    # Rejected raster samples can expose an unlit backing, sky, or a separate lit surface.
    measure('black')
    background.hide_render = True
    measure('sky')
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
