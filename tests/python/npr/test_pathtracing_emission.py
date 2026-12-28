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

    def measure(label, *, check_pattern=False, check_uniform=False):
        assert bpy.ops.render.render() == {'FINISHED'}
        bpy.data.images['Render Result'].save_render(str(path), scene=scene)
        image = bpy.data.images.load(str(path), check_existing=False)
        try:
            rgb = np.array(image.pixels[:]).reshape(64, 64, 4)[12:52, 12:52, :3]
            assert np.isfinite(rgb).all()
            mean = rgb.mean((0, 1))
            if check_pattern:
                contrast = np.std(rgb[:, :, 0] - rgb[:, :, 2])
                print('PT_TEXTURE_RED_BLUE_STD', contrast, flush=True)
                assert contrast > 0.24, contrast
            if check_uniform:
                red = rgb[:, :, 0]
                print('PT_SHELL_MEAN_STD_MAX', label, red.mean(), red.std(), red.max(), flush=True)
                assert red.std() < 0.5 * red.mean() and red.max() < 4 * red.mean()
            print('PT_EMISSION', label, mean, flush=True)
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
    # The emitting panel is the endpoint of the shadow ray. Uniformly scaling
    # the scene down to millimetres must preserve its solid angle and radiance.
    pt.pathtracing_max_bounces = 1
    direct = measure('panel-direct')
    clip_start = scene.camera.data.clip_start
    scene.camera.data.clip_start = 0.001
    scene.camera.location.z = 0.004
    panel.location.z = 0.006
    panel.scale = (0.002,) * 3
    near = measure('panel-millimetres')
    np.testing.assert_allclose(near, direct, rtol=0.12)
    # An actual blocker between the camera and the emitter must still cast a shadow.
    bpy.ops.mesh.primitive_plane_add(size=0.03, location=(0, 0, 0.005))
    blocker = bpy.context.object
    assert measure('panel-millimetres-blocked') < direct * 0.01
    bpy.data.objects.remove(blocker, do_unlink=True)
    bpy.context.view_layer.objects.active = panel
    panel.select_set(True)
    panel.scale = (1,) * 3
    panel.location.z = 3
    scene.camera.location.z = 2
    scene.camera.data.clip_start = clip_start
    pt.pathtracing_max_bounces = 4
    # Shadow thickness and the visibility of emitted light are independent controls.
    mat.pt_emission_mode = 'PHYSICAL'
    mat.thickness_mode = 'SLAB'
    slab = measure('slab-physical')
    mat.pt_emission_mode = 'APPEARANCE'
    assert measure('slab-appearance') < 1e-5
    mat.thickness_mode = 'SPHERE'
    mat.pt_emission_mode = 'PHYSICAL'
    thin = tree.nodes['Principled BSDF']
    thin.inputs['Base Color'].default_value = (0, 0, 0, 1)
    thin.inputs['Specular IOR Level'].default_value = 0
    thin.inputs['Emission Color'].default_value = shader.inputs['Color'].default_value
    thin.inputs['Emission Strength'].default_value = shader.inputs['Strength'].default_value
    thin.inputs['Thin Wall'].default_value = True
    tree.links.new(thin.outputs[0], output.inputs['Surface'])
    thin_wall = measure('thin-wall-physical')
    np.testing.assert_allclose([slab, thin_wall], physical, rtol=0.08)
    tree.links.new(shader.outputs[0], output.inputs['Surface'])
    mat.pt_emission_mode = 'AUTO'
    # A negative determinant flips triangle winding but not the emitting side of the shader.
    facing = tree.nodes.new('ShaderNodeNewGeometry')
    dark = tree.nodes.new('ShaderNodeEmission')
    dark.inputs['Strength'].default_value = 0
    sides = tree.nodes.new('ShaderNodeMixShader')
    tree.links.new(facing.outputs['Backfacing'], sides.inputs[0])
    tree.links.new(shader.outputs[0], sides.inputs[1])
    tree.links.new(dark.outputs[0], sides.inputs[2])
    tree.links.new(sides.outputs[0], output.inputs['Surface'])
    front = measure('front-emitter')
    np.testing.assert_allclose(front, physical, rtol=0.08)
    panel.scale.x = -1
    np.testing.assert_allclose(measure('mirrored-front-emitter'), front, rtol=0.08)
    panel.scale.x = 1
    tree.links.new(shader.outputs[0], output.inputs['Surface'])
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
    ray_output = tree.nodes.new('ShaderNodeOutputRaySurface')
    tree.links.new(shader.outputs[0], ray_output.inputs['Surface'])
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
    wall.hide_render = False
    bsdf.inputs['Transmission Weight'].default_value = 0
    bsdf.inputs['Roughness'].default_value = 1
    panel.location.z = 3
    panel.rotation_euler.x = np.pi
    output.nprtree = None
    tree.links.remove(ray_output.inputs['Surface'].links[0])
    principled = tree.nodes.new('ShaderNodePrincipledNPR')
    principled.inputs['Emission Color'].default_value = (1, 0.25, 0.125, 1)
    principled.inputs['Emission Strength'].default_value = 2
    tree.links.new(principled.outputs[0], output.inputs['Surface'])
    mat.pt_emission_mode = 'AUTO'
    assert measure('principled-npr-auto') < 1e-5
    mat.pt_emission_mode = 'PHYSICAL'
    assert measure('principled-npr-physical') > 0.4
    tree.links.new(shader.outputs[0], output.inputs['Surface'])
    mat.pt_emission_mode = 'AUTO'
    assert measure('unused-principled-npr') > 0.4

    # A packed image input must preserve its spatial RGB pattern on primary rays.
    image = bpy.data.images.new('Packed emission checker', width=8, height=8)
    colors = np.array([(1.0, 0.02, 0.01, 1.0), (0.01, 0.05, 1.0, 1.0)], dtype=np.float32)
    pixels = colors[np.indices((8, 8)).sum(axis=0) % 2]
    image.pixels[:] = pixels.reshape(-1)
    image.pack()
    coord = tree.nodes.new('ShaderNodeTexCoord')
    tex = tree.nodes.new('ShaderNodeTexImage')
    tex.image = image
    tree.links.new(coord.outputs['Generated'], tex.inputs['Vector'])
    tree.links.new(tex.outputs['Color'], shader.inputs['Color'])
    mat.pt_emission_mode = 'PHYSICAL'
    wall.hide_render = True
    pt.pathtracing_use_neeat = False
    panel.location.z = -4
    panel.rotation_euler.x = 0
    assert measure('emission-texture', check_pattern=True) > 0.4
    panel.location.z = 3
    panel.rotation_euler.x = np.pi
    wall.hide_render = False
    tree.nodes.remove(tex)
    tree.nodes.remove(coord)
    bpy.data.images.remove(image)

    # A transmission event after a diffuse event must not turn appearance emission back on.
    pt.pathtracing_use_sharc = False
    bpy.ops.mesh.primitive_plane_add(size=40, location=(0, 0, 2.5))
    window = bpy.context.object
    window.data.materials.append(bpy.data.materials.new('Window'))
    glass = window.active_material.node_tree.nodes['Principled BSDF']
    glass.inputs['Transmission Weight'].default_value = 1
    glass.inputs['Roughness'].default_value = 0
    assert measure('diffuse-glass-physical') > 0.1
    mat.pt_emission_mode = 'APPEARANCE'
    assert measure('diffuse-glass-appearance') < 1e-5
    bpy.data.objects.remove(window, do_unlink=True)
    pt.pathtracing_use_neeat = True

    # A budget of 256 must still cover the far half of a dense light. Comparing
    # a direct-only render prevents a missing light from being masked by BSDF hits.
    mat.pt_emission_mode = 'PHYSICAL'
    bpy.ops.mesh.primitive_grid_add(x_subdivisions=80, y_subdivisions=80, size=8)
    grid = bpy.context.object
    panel.data = grid.data
    bpy.data.objects.remove(grid, do_unlink=True)
    panel.data.materials.append(mat)
    pt.pathtracing_max_bounces = 1
    pt.taa_render_samples = 32
    assert pt.pathtracing_max_emissive_triangles == 4096
    pt.pathtracing_max_emissive_triangles = 65536
    full = measure('dense-direct')
    assert full > 0.4
    # This path ends at the first surface and sees only a directly sampled emitter.
    # The indirect clamp must not attenuate that contribution a second time.
    original_indirect = pt.clamp_surface_indirect
    pt.clamp_surface_indirect = 0.05
    np.testing.assert_allclose(measure('dense-direct-indirect-clamp'), full, rtol=0.09)
    pt.clamp_surface_indirect = original_indirect
    pt.pathtracing_max_emissive_triangles = 256
    np.testing.assert_allclose(measure('dense-budget'), full, rtol=0.09)
    pt.pathtracing_max_bounces = 3
    pt.pathtracing_use_neeat = False
    indirect = measure('dense-bsdf')
    # The same one-bounce light path sampled from the receiver uses the same clamp.
    pt.clamp_surface_indirect = 0.05
    np.testing.assert_allclose(measure('dense-bsdf-indirect-clamp'), indirect, rtol=0.09)
    pt.clamp_surface_indirect = original_indirect
    original_direct = pt.clamp_surface_direct
    pt.clamp_surface_direct = 0.05
    assert measure('dense-bsdf-direct-clamp') < indirect * 0.25
    pt.clamp_surface_direct = original_direct
    pt.pathtracing_use_neeat = True
    for sampler in ('LIGHT_BVH', 'REGIR'):
        pt.pathtracing_light_sampling = sampler
        np.testing.assert_allclose(measure('dense-' + sampler), indirect, rtol=0.09)
    mat.pt_emission_mode = 'APPEARANCE'
    assert measure('dense-appearance') < 1e-5

    # A uniform enclosing emitter illuminates a white diffuse receiver uniformly. Keep
    # neighboring faces in latitude order so some BVH bounds enclose the receiver even
    # though every triangle is far from it. Test both NEE alone and its split with BSDF.
    mat.pt_emission_mode = 'PHYSICAL'
    pt.pathtracing_max_emissive_triangles = 4096
    pt.pathtracing_neeat_candidates = 4
    pt.clamp_surface_direct = 0
    latitude, longitude = np.mgrid[0:33, 0:32]
    theta, phi = np.pi * latitude / 32, 2 * np.pi * longitude / 32
    verts = np.stack((np.sin(theta) * np.cos(phi), np.sin(theta) * np.sin(phi), np.cos(theta)), -1)
    faces = []
    for row in range(32):
        for col in range(32):
            a, b = row * 32 + col, row * 32 + (col + 1) % 32
            if row:
                faces.append((a, b, a + 32))
            if row != 31:
                faces.append((a + 32, b, b + 32))
    panel.data = bpy.data.meshes.new('Emissive sphere')
    panel.data.from_pydata((100 * verts.reshape(-1, 3)).tolist(), [], faces)
    panel.data.materials.append(mat)
    panel.location.z = panel.rotation_euler.x = 0
    for sampler, bounces in (('LIGHT_BVH', 1), ('REGIR', 3)):
        pt.pathtracing_light_sampling = sampler
        pt.pathtracing_max_bounces = bounces
        np.testing.assert_allclose(measure('shell-' + sampler, check_uniform=True), 2, rtol=0.1)

    # A small orthographic patch is two units from the light. Compare with the same
    # emitter and EEVEE influence radius to isolate the node's distance multiplier.
    bpy.data.objects.remove(panel, do_unlink=True)
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 0.1
    pt.pathtracing_max_bounces = 1
    pt.taa_render_samples = 4
    bpy.ops.object.light_add(type='AREA', location=(0, 0, 2))
    lamp = bpy.context.object.data
    lamp.energy = 4
    lamp.size = 0.05
    lamp.use_custom_distance = True
    lamp.cutoff_distance = 3
    tree = lamp.node_tree
    emission = next(node for node in tree.nodes if node.type == 'EMISSION')
    emission.inputs['Strength'].default_value = 1
    base = measure('area-reference')
    assert base > 0.01
    falloff = tree.nodes.new('ShaderNodeLightFalloff')
    falloff.inputs['Strength'].default_value = 3
    falloff.inputs['Smooth'].default_value = 4
    for output, factor in (('Quadratic', 1.5), ('Linear', 3), ('Constant', 6)):
        tree.links.new(falloff.outputs[output], emission.inputs['Strength'])
        np.testing.assert_allclose(measure('area-' + output), factor * base, rtol=0.02)
    falloff.inputs['Smooth'].default_value = 0
    np.testing.assert_allclose(measure('area-no-smoothing'), 12 * base, rtol=0.02)
    print('PT_EMISSION_OK', flush=True)


with tempfile.TemporaryDirectory() as directory:
    run(Path(directory) / 'emission.exr')
