# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check emission on a diffuse wall and through a mirror and glass in a black world."""

from pathlib import Path
import tempfile

import bpy
import numpy as np


def run(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.world = bpy.data.worlds.new('Black')
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    pt = scene.eevee
    pt.use_raytracing = True
    pt.ray_tracing_method = 'PATH_TRACING'
    pt.pathtracing_use_denoise = False
    pt.pathtracing_res_scale_mode = '100'
    pt.pathtracing_use_sharc = False
    pt.pathtracing_use_caustics = False
    pt.pathtracing_use_neeat = True
    pt.pathtracing_max_bounces = 4
    pt.taa_render_samples = 8

    def measure(label):
        assert bpy.ops.render.render() == {'FINISHED'}
        bpy.data.images['Render Result'].save_render(str(path), scene=scene)
        image = bpy.data.images.load(str(path), check_existing=False)
        try:
            rgb = np.array(image.pixels[:]).reshape(64, 64, 4)[12:52, 12:52, :3]
            assert np.isfinite(rgb).all()
            print('PT_EMISSION', label, rgb.mean((0, 1)), flush=True)
            return rgb[:, :, 0].mean()
        finally:
            bpy.data.images.remove(image)

    bpy.ops.object.camera_add(location=(0, 0, 2))
    scene.camera = bpy.context.object
    bpy.ops.mesh.primitive_plane_add(size=10)
    wall = bpy.context.object
    wall.data.materials.append(bpy.data.materials.new('Receiver'))
    bsdf = wall.active_material.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (1, 1, 1, 1)
    bsdf.inputs['Specular IOR Level'].default_value = 0
    bpy.ops.mesh.primitive_plane_add(size=8, location=(0, 0, 3))
    panel = bpy.context.object
    panel.rotation_euler.x = np.pi
    mat = bpy.data.materials.new('Panel')
    panel.data.materials.append(mat)
    tree = mat.node_tree
    output = tree.nodes['Material Output']
    shader = tree.nodes.new('ShaderNodeEmission')
    shader.inputs['Color'].default_value = (1, 0.25, 0.125, 1)
    shader.inputs['Strength'].default_value = 2
    tree.links.new(shader.outputs[0], output.inputs['Surface'])
    physical = measure('ordinary-auto')
    assert physical > 0.4
    npr = bpy.data.node_groups.new('Show emission', 'ShaderNodeTree')
    inputs = npr.nodes.new('ShaderNodeNPR_Input').outputs
    dest = npr.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    npr.links.new(inputs['Emission'], dest)
    output.nprtree = npr
    assert measure('npr-auto') < 1e-5
    assert mat.pt_emission_mode == 'AUTO'
    mat.pt_emission_mode = 'PHYSICAL'
    np.testing.assert_allclose(measure('npr-physical'), physical, rtol=0.05)
    panel.visible_diffuse = False
    assert measure('hidden-diffuse') < 1e-5
    panel.visible_diffuse = True
    mat.pt_emission_mode = 'AUTO'
    tree.links.new(shader.outputs[0], output.inputs['Ray Surface'])
    np.testing.assert_allclose(measure('ray-surface-auto'), physical, rtol=0.05)
    mat.pt_emission_mode = 'APPEARANCE'
    assert measure('appearance') < 1e-5
    pt.pathtracing_use_neeat = False
    assert measure('bsdf-only') < 1e-5
    pt.pathtracing_use_sharc = True
    pt.pathtracing_use_neeat = True
    assert measure('cached-gi') < 1e-5
    bsdf.inputs['Metallic'].default_value = 1
    bsdf.inputs['Roughness'].default_value = 0
    for psr in (False, True):
        pt.pathtracing_use_psr = psr
        assert measure(f'mirror-psr-{psr}') > 1.7
        panel.visible_glossy = False
        assert measure(f'hidden-mirror-psr-{psr}') < 1e-5
        panel.visible_glossy = True
    bsdf.inputs['Metallic'].default_value = 0
    bsdf.inputs['Transmission Weight'].default_value = 1
    panel.location.z = -1
    panel.rotation_euler.x = 0
    assert measure('glass') > 1.3
    panel.visible_transmission = False
    assert measure('hidden-glass') < 1e-5
    panel.visible_transmission = True
    wall.hide_render = True
    assert measure('camera') > 1.9
    wall.select_set(True)
    assert bpy.ops.material.copy_ray_emission() == {'FINISHED'}
    assert wall.active_material.pt_emission_mode == 'APPEARANCE'
    print('PT_EMISSION_OK', flush=True)


with tempfile.TemporaryDirectory() as directory:
    run(Path(directory) / 'emission.exr')
