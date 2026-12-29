# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Trace off-camera patterns and check lighting in scene-linear space on Vulkan."""

from pathlib import Path
import tempfile

import bpy
import numpy as np


SIZE = 96


def render(scene, path, samples):
    scene.eevee.taa_render_samples = samples
    assert bpy.ops.render.render() == {'FINISHED'}
    bpy.data.images['Render Result'].save_render(str(path), scene=scene)
    image = bpy.data.images.load(str(path), check_existing=False)
    try:
        rgb = np.array(image.pixels[:]).reshape(SIZE, SIZE, 4)[:, :, :3]
        assert np.isfinite(rgb).all()
        return rgb
    finally:
        bpy.data.images.remove(image)


def contrast(rgb):
    return np.std(rgb[:, :, 0] - rgb[:, :, 1])


def plane(name, height, size):
    bpy.ops.mesh.primitive_plane_add(size=size, location=(0, 0, height))
    plane = bpy.context.object
    material = bpy.data.materials.new(name)
    plane.data.materials.append(material)
    return plane, material.node_tree.nodes['Principled BSDF']


def check_npr_denoising(scene, path):
    # Compare the actual NPR graph output, not the denoised Combined render pass.
    scene.camera.location.z = 3
    scene.eevee.pathtracing_use_neeat = False
    receiver, bsdf = plane('NPR receiver', 0, 10)
    tree = receiver.active_material.node_tree
    checker = tree.nodes.new('ShaderNodeTexChecker')
    checker.inputs[1].default_value = (1, 0.05, 0.1, 1)
    checker.inputs[2].default_value = (0.1, 0.8, 0.1, 1)
    checker.inputs['Scale'].default_value = 12
    tree.links.new(checker.outputs[0], bsdf.inputs['Base Color'])
    npr = bpy.data.node_groups.new('Diffuse reconstruction', 'ShaderNodeTree')
    inputs = npr.nodes.new('ShaderNodeNPR_Input').outputs
    dest = npr.nodes.new('ShaderNodeNPR_Output').inputs['Color']
    add = npr.nodes.new('ShaderNodeVectorMath')
    add.operation = 'ADD'
    multiply = npr.nodes.new('ShaderNodeVectorMath')
    multiply.operation = 'MULTIPLY'
    npr.links.new(inputs['Diffuse Direct'], add.inputs[0])
    npr.links.new(inputs['Diffuse Indirect'], add.inputs[1])
    npr.links.new(inputs['Diffuse Color'], multiply.inputs[0])
    npr.links.new(add.outputs[0], multiply.inputs[1])
    npr.links.new(multiply.outputs[0], dest)
    tree.nodes['Material Output'].nprtree = npr
    bpy.ops.object.light_add(type='AREA', location=(0, 0, 2))
    bpy.context.object.data.energy = 140
    bpy.context.object.data.size = 5
    _, light = plane('Indirect light', 4, 5)
    light.inputs['Emission Color'].default_value = (1, 1, 1, 1)
    light.inputs['Emission Strength'].default_value = 2
    sockets = (inputs['Diffuse Direct'], inputs['Diffuse Indirect'], multiply.outputs[0], inputs['Diffuse Color'])
    for socket in sockets:
        npr.links.new(socket, dest)
        scene.eevee.pathtracing_use_denoise = False
        raw = render(scene, path, 1)[:, :, 0]
        scene.eevee.pathtracing_use_denoise = True
        filtered = render(scene, path, 1)[:, :, 0]
        a = raw[20:44, 20:44]
        b = filtered[20:44, 20:44]
        print('PT_NPR_NOISE', socket.name, a.mean(), a.std(), b.mean(), b.std(), flush=True)
        np.testing.assert_allclose(b.mean(), a.mean(), rtol=0.12)
        if socket == inputs['Diffuse Color']:
            assert b.std() < 0.02
            assert np.abs(filtered[28:42, 44] - filtered[28:42, 51]).mean() > 0.7
        else:
            assert a.std() > 0.15 and b.std() < a.std() * 0.6


def check_area_light_mis(path):
    """Visible-normal sampling and area-only sampling must agree at grazing angles."""
    from mathutils import Vector
    from unittest.mock import patch

    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    scene.world = None
    settings = scene.eevee
    settings.use_raytracing = True
    settings.ray_tracing_method = 'PATH_TRACING'
    settings.use_pathtracing_cycles_alignment = True
    settings.pathtracing_preset = 'REFERENCE'
    settings.pathtracing_max_bounces = 1
    settings.pathtracing_use_denoise = False
    settings.pathtracing_use_custom_samples = False
    _, material = plane('Metal', 0, 8)
    material.inputs['Base Color'].default_value = (1, 1, 1, 1)
    material.inputs['Metallic'].default_value = 1
    bpy.ops.object.camera_add()
    scene.camera = camera = bpy.context.object
    camera.data.type = 'ORTHO'
    camera.data.ortho_scale = .025
    bpy.ops.object.light_add(type='AREA')
    lamp = bpy.context.object
    lamp.data.energy = 5
    lamp.data.shape = 'SQUARE'
    for nv, rough, width, offset in ((.8, .24, .4, .1), (.1, .22, .4, .16), (.05, .30, .45, .19)):
        sv = np.sqrt(1 - nv * nv)
        view = Vector((sv, 0, nv))
        axis = Vector((-sv, 0, nv))
        camera.location = view * 5
        camera.rotation_euler = (-view).to_track_quat('-Z', 'Y').to_euler()
        lamp.location = (axis + offset * Vector((nv, 0, sv))) * 5
        lamp.rotation_euler = (-axis).to_track_quat('-Z', 'Y').to_euler()
        lamp.data.size = 5 * width
        material.inputs['Roughness'].default_value = rough
        # Bit 2 suppresses the second, BSDF-sampled proposal and its MIS weight.
        with patch.dict('os.environ', EEVEE_PT_DEBUG_FLAGS='4'):
            reference = render(scene, path, 64)[8:-8, 8:-8].mean()
        with patch.dict('os.environ', EEVEE_PT_DEBUG_FLAGS='0'):
            combined = render(scene, path, 64)[8:-8, 8:-8].mean()
        print('PT_AREA_MIS', nv, rough, reference, combined, flush=True)
        assert reference > .001
        np.testing.assert_allclose(combined, reference, rtol=.035)


def run(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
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
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    receiver, surface = plane('White reflector', 0, 18)
    surface.inputs['Metallic'].default_value = 1
    surface.inputs['Roughness'].default_value = 0
    surface.inputs['Base Color'].default_value = (1, 1, 1, 1)
    panel, shader = plane('Pattern behind the camera', 6, 10)
    panel.rotation_euler.x = np.pi
    tree = panel.active_material.node_tree
    checker = tree.nodes.new('ShaderNodeTexChecker')
    checker.inputs[1].default_value = (1, 0.01, 0, 1)
    checker.inputs[2].default_value = (0.01, 1, 0, 1)
    checker.inputs['Scale'].default_value = 6
    tree.links.new(checker.outputs[0], shader.inputs['Emission Color'])
    shader.inputs['Emission Strength'].default_value = 2
    shader.inputs['Base Color'].default_value = (0, 0, 0, 1)
    emission = contrast(render(scene, path, 4))
    assert emission > 1.4, emission

    # A medium must attenuate the checker along the reflected ray as well as the
    # camera segment. Removing it must restore the original surface-only result.
    world = bpy.data.worlds.new('Absorbing medium')
    scene.world = world
    world_tree = world.node_tree
    absorption = world_tree.nodes.new('ShaderNodeVolumeAbsorption')
    absorption.inputs['Color'].default_value = (0, 0, 0, 1)
    absorption.inputs['Density'].default_value = 0.25
    world_tree.links.new(absorption.outputs[0], world_tree.nodes['World Output'].inputs['Volume'])
    eevee.pathtracing_use_volume = True
    attenuated = contrast(render(scene, path, 4))
    scene.world = None
    restored = contrast(render(scene, path, 4))
    print('PT_VOLUME_MIRROR', emission, attenuated, restored, flush=True)
    assert 0 < attenuated < emission * 0.25
    np.testing.assert_allclose(restored, emission, rtol=0.02)

    # Translating an orthographic camera along its axis must not change which part
    # of the off-camera checker a flat mirror sees. Keep the panel behind both cameras.
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    far = render(scene, path, 4)
    scene.camera.location.z = 1
    near = render(scene, path, 4)
    mirror_error = np.abs(near - far).mean()
    print('PT_ORTHO_MIRROR', contrast(far), contrast(near), mirror_error, flush=True)
    assert min(contrast(far), contrast(near)) > 1.4 and mirror_error < 0.02
    scene.camera.location.z = 4
    scene.camera.data.type = 'PERSP'

    # A direct image uses the hit UV, while a linked strength uses the material graph.
    image = bpy.data.images.new('Red and green', width=8, height=8, float_buffer=True)
    image.pixels[:] = ([1, 0, 0, 1] * 4 + [0, 1, 0, 1] * 4) * 8
    image.update()
    texture = tree.nodes.new('ShaderNodeTexImage')
    texture.image = image
    tree.links.new(texture.outputs['Color'], shader.inputs['Emission Color'])
    image_contrast = contrast(render(scene, path, 4))
    assert image_contrast > 1.2, image_contrast
    # Mirror replacement uses the reduced hit decoder and must preserve emission UVs.
    eevee.pathtracing_use_psr = True
    replaced = contrast(render(scene, path, 4))
    print('PT_MIRROR_PSR', image_contrast, replaced, flush=True)
    np.testing.assert_allclose(replaced, image_contrast, rtol=0.05)
    eevee.pathtracing_use_psr = False
    tree.links.remove(shader.inputs['Emission Color'].links[0])
    shader.inputs['Emission Color'].default_value = (1, 1, 1, 1)
    tree.links.new(checker.outputs['Fac'], shader.inputs['Emission Strength'])
    strength = render(scene, path, 4)
    assert strength[:, :, 0].std() > 0.35, strength.mean()
    tree.links.remove(shader.inputs['Emission Strength'].links[0])
    shader.inputs['Emission Strength'].default_value = 0
    tree.links.new(checker.outputs[0], shader.inputs['Base Color'])
    bpy.ops.object.light_add(type='AREA', location=(0, 0, 3), rotation=(np.pi, 0, 0))
    lamp = bpy.context.object
    lamp.data.energy = 100
    base = contrast(render(scene, path, 16))
    assert base > 0.08, base
    lamp.hide_render = True
    print('PT_MIRROR', emission, image_contrast, strength[:, :, 0].std(), base, flush=True)

    # Place the same pattern behind a single transmissive surface. Neither threshold
    # may turn it into a translucent sheet or add a separate emissive contribution.
    tree.links.new(checker.outputs[0], shader.inputs['Emission Color'])
    shader.inputs['Emission Strength'].default_value = 2
    panel.location.z = -2
    panel.rotation_euler.x = 0
    surface.inputs['Metallic'].default_value = 0
    surface.inputs['Transmission Weight'].default_value = 1
    glass = []
    for roughness in (0.14, 0.16, 0.34, 0.36, 0.7):
        surface.inputs['Roughness'].default_value = roughness
        rgb = render(scene, path, 16)
        glass.append((rgb[:, :, 0].mean(), contrast(rgb)))
    print('PT_GLASS', glass, flush=True)
    np.testing.assert_allclose(glass[0], glass[1], rtol=0.06)
    np.testing.assert_allclose(glass[2], glass[3], rtol=0.09)
    assert glass[0][1] > glass[2][1] > glass[4][1] > 0.1

    # Keep the reflective base on the emitter. A third segment cannot return to the
    # panel after a diffuse round trip. Scaling local Z changes no world-space vertex.
    panel.location.z = 0.32
    panel.rotation_euler.x = np.pi
    panel.visible_camera = False
    scene.camera.location.z = 0.28
    scene.camera.data.lens = 7
    checker.inputs['Scale'].default_value = 2
    surface.inputs['Transmission Weight'].default_value = 0
    surface.inputs['Roughness'].default_value = 0.6
    panel.scale = (0.22, 0.22, 1)
    reference = render(scene, path, 64)
    assert contrast(reference) > 0.55
    eevee.pathtracing_use_neeat = True
    for mode in ('REGIR', 'LIGHT_BVH'):
        eevee.pathtracing_light_sampling = mode
        for z_scale in (1, 0.22):
            panel.scale.z = z_scale
            rgb = render(scene, path, 64)
            print('PT_EMITTER', mode, z_scale, rgb.mean((0, 1)), contrast(rgb), flush=True)
            np.testing.assert_allclose(rgb.mean((0, 1))[:2], reference.mean((0, 1))[:2], rtol=0.10)
            np.testing.assert_allclose(contrast(rgb), contrast(reference), rtol=0.12)
    eevee.pathtracing_max_bounces = 4
    extra = render(scene, path, 64)
    eevee.pathtracing_use_neeat = False
    extra_reference = render(scene, path, 64)
    assert extra.mean() > reference.mean() * 1.25
    np.testing.assert_allclose(extra.mean(), extra_reference.mean(), rtol=0.1)
    eevee.pathtracing_max_bounces = 3
    eevee.pathtracing_use_neeat = True
    panel.hide_render = receiver.hide_render = True
    scene.camera.location.z = 4
    scene.camera.data.lens = 50
    bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32)
    bpy.context.object.data.materials.append(receiver.active_material)
    bpy.ops.object.shade_smooth()
    bpy.ops.object.light_add(type='AREA', location=(1, 0, 3))
    bpy.context.object.data.energy = 100
    bpy.context.object.data.size = 1.5
    highlights = []
    for roughness in (0, 0.018, 0.022, 0.037):
        surface.inputs['Roughness'].default_value = roughness
        highlights.append(np.percentile(render(scene, path, 32), 99))
    print('PT_GLOSS', highlights, flush=True)
    assert min(highlights) > 1.5
    np.testing.assert_allclose(highlights, highlights[0], rtol=0.06)
    for obj in scene.objects:
        if obj != scene.camera:
            obj.hide_render = True
    check_npr_denoising(scene, path)
    check_area_light_mis(path)
    print('PT_SURFACE_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        run(Path(directory) / 'surface.exr')
