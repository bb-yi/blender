# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify PT visibility from a cold material compile and after changing caster visibility."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask
from filter_graph_test_utils import show_shadow_pass
from test_pathtracing_curves_hair_and_froxel_volume import _configure_pt, _render_np


def run(directory):
    scene = fixture(96, mode='PCF', quality=8)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.ray_tracing_options.use_hardware_shadows = False
    blocker = bpy.data.objects['Blocker']
    receiver = bpy.data.objects['Receiver'].active_material
    for method in ('DITHERED', 'BLENDED'):
        receiver.surface_render_method = method
        for casts in (True, False, True):
            blocker.visible_shadow = casts
            pixels, _ = render_mask(scene, directory / 'shadow.exr')
            lit, occluded = pixels[48, 24, :3], pixels[48, 72, :3]
            print('PT_VISIBILITY', method, casts, lit, occluded, flush=True)
            np.testing.assert_allclose(lit, [1, 1, 1], atol=0.01)
            # Combined visibility, self visibility and cast visibility are separate sockets.
            np.testing.assert_allclose(occluded, [0, 1, 0] if casts else [1, 1, 1], atol=0.01)
    tree = blocker.active_material.node_tree
    output = next(node for node in tree.nodes if node.type == 'OUTPUT_MATERIAL')
    ray_output = tree.nodes.new('ShaderNodeOutputRaySurface')
    ray_surface = tree.nodes.new('ShaderNodeBsdfTransparent')
    link = tree.links.new(ray_surface.outputs[0], ray_output.inputs['Surface'])
    for method in ('DITHERED', 'BLENDED'):
        receiver.surface_render_method = method
        for muted, transmission in ((False, 1.0), (False, 0.25), (True, 0.0)):
            link.is_muted = muted
            ray_surface.inputs['Color'].default_value = (transmission,) * 3 + (1,)
            pixels, _ = render_mask(scene, directory / 'proxy.exr')
            print('PT_MATERIAL_PROXY', method, muted, transmission, pixels[48, 72, :3], flush=True)
            np.testing.assert_allclose(pixels[48, 72, :3], [transmission, 1, transmission], atol=0.01)

    # Only the ray graph requests UVs. Sampling two regions catches missing UVs and mean tint.
    uv = blocker.data.uv_layers.new()
    for item, coords in zip(uv.data, ((0, 0), (5, 0), (5, 1), (0, 1))):
        item.uv = coords
    texture = tree.nodes.new('ShaderNodeTexImage')
    texture.image = bpy.data.images.new('Ray tint', 8, 4, alpha=True, float_buffer=True)
    texture.image.pixels[:] = ([0.375, 0.375, 0.375, 1] * 2 + [0.75, 0.75, 0.75, 1] * 6) * 4
    texture.image.update()
    texture.interpolation = 'Closest'
    tree.links.new(texture.outputs['Color'], ray_surface.inputs['Color'])
    link.is_muted = False
    for method in ('DITHERED', 'BLENDED'):
        receiver.surface_render_method = method
        pixels, _ = render_mask(scene, directory / 'textured.exr')
        samples = pixels[48, [60, 84], :3]
        print('PT_TEXTURE', method, samples, flush=True)
        np.testing.assert_allclose(samples, [[0.375, 1, 0.375], [0.75, 1, 0.75]], atol=0.015)

    # A procedural Ray Surface must take the same replay path as an image-backed
    # tint. Window.X varies across the blocker, so a constant CPU fallback would
    # make both shadow samples identical.
    tree.links.remove(next(iter(ray_surface.inputs['Color'].links)))
    coord = tree.nodes.new('ShaderNodeTexCoord')
    split = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(coord.outputs['Window'], split.inputs['Vector'])
    tree.links.new(split.outputs['X'], ray_surface.inputs['Color'])
    for method in ('DITHERED', 'BLENDED'):
        receiver.surface_render_method = method
        pixels, _ = render_mask(scene, directory / 'procedural.exr')
        samples = pixels[48, [24, 72], :3]
        print('PT_PROCEDURAL_TINT', method, samples, flush=True)
        assert np.isfinite(samples).all(), samples
        # The fixture writes Shadow, Self Shadow, Cast Shadow to RGB.  The green
        # channel is a classification mask and is expected to stay at one for
        # this external caster.  Compare the two colored transmission channels.
        np.testing.assert_allclose(samples[:, 0], samples[:, 2], atol=0.015)
        np.testing.assert_allclose(samples[:, 1], [1.0, 1.0], atol=0.015)
        assert abs(float(samples[0, 0]) - float(samples[1, 0])) > 0.05, samples
    tree.links.remove(next(iter(ray_surface.inputs['Color'].links)))
    tree.links.new(texture.outputs['Color'], ray_surface.inputs['Color'])

    # Mix a hard and a soft light over a stack of five textured casters. Changing which
    # light uses two samples must preserve both transmission bands and self classification.
    sun = bpy.data.objects['TestLight0']
    point = sun.copy()
    point.data = bpy.data.lights.new('Point', 'POINT')
    point.data.energy = 1000
    scene.collection.objects.link(point)
    eevee.hardware_raytracing_shadow_samples = 2
    texture.image.pixels[:] = ([0.625, 0.625, 0.625, 1] * 2 + [0.875, 0.875, 0.875, 1] * 6) * 4
    texture.image.update()
    for index in range(1, 5):
        layer = blocker.copy()
        layer.location.z += index * 0.02
        scene.collection.objects.link(layer)
    for method in ('DITHERED', 'BLENDED'):
        receiver.surface_render_method = method
        # The larger stack fills the shared hit list and exercises tile retries. Verify
        # each row through the transmission bands, including splits and the final tile.
        for angle, radius, size in ((0.02, 0.0, 768), (0.0, 0.02, 96)):
            scene.render.resolution_x = scene.render.resolution_y = size
            sun.data.angle = angle
            point.data.shadow_soft_size = radius
            pixels, _ = render_mask(scene, directory / 'stack.exr')
            samples = pixels[:, [size // 4, size * 5 // 8, size * 7 // 8], :3]
            print('PT_MIXED_SHADOWS', method, sun.data.angle, samples[size // 2], flush=True)
            expected = [[value ** 5, 1, value ** 5] for value in (1.0, 0.625, 0.875)]
            np.testing.assert_allclose(samples, np.broadcast_to(expected, samples.shape), atol=0.015)
    print('PT_MATERIAL_SHADOWS_OK', flush=True)


def check_direct(directory, kind):
    scene = fixture(96, mode='NATIVE_BSDF', kind=kind)
    scene.world = None
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_preset = 'CUSTOM'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 1
    eevee.pathtracing_samples_per_pixel = 1
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_diffuse = False
    eevee.pathtracing_use_specular = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    light = bpy.data.objects['TestLight0']
    receiver = bpy.data.objects['Receiver']
    blocker = bpy.data.objects['Blocker']
    # Camera-transparent shell with an explicitly opaque transport material.
    tree = blocker.active_material.node_tree
    opaque = tree.nodes.new('ShaderNodeBsdfDiffuse')
    ray_output = tree.nodes.new('ShaderNodeOutputRaySurface')
    tree.links.new(opaque.outputs[0], ray_output.inputs['Surface'])

    def check(label, expected, *, atol=0.05):
        pixels, _ = render_mask(scene, directory / 'direct.exr')
        lit = pixels[48, 24, :3]
        shadow = pixels[48, 72, :3]
        print('PT_DIRECT', kind, label, lit, shadow, flush=True)
        assert lit.min() > 0.05, lit
        np.testing.assert_allclose(shadow / lit, expected, atol=atol)
        return lit

    blockers = bpy.data.collections.new('PT shadow linking')
    blockers.objects.link(blocker)
    light.light_linking.blocker_collection = blockers
    check('included', 0)
    blockers.objects.link(receiver)
    blockers.objects.unlink(blocker)
    check('excluded', 1)
    light.light_linking.blocker_collection = None
    unlinked = check('unlinked', 0)
    if kind == 'POINT':
        # A delta light has no stochastic light sample. The direct-only pass must
        # retain both lit and shadowed regions even at one sample with NRD enabled.
        eevee.pathtracing_denoiser_backend = 'NRD_SH'
        eevee.pathtracing_use_denoise = True
        nrd = check('NRD delta light', 0)
        assert eevee.pathtracing_active_denoiser_backend == 'NRD', eevee.pathtracing_active_denoiser_backend
        np.testing.assert_allclose(nrd, unlinked, atol=.002, rtol=.01)
        eevee.pathtracing_use_denoise = False
    eevee.use_shadows = False
    check('scene shadows disabled', 1)
    eevee.use_shadows = True
    blocker.visible_shadow = False
    check('hidden', 1)
    blocker.visible_shadow = True
    transparent = tree.nodes.new('ShaderNodeBsdfTransparent')
    transparent.inputs['Color'].default_value = (1, 0.5, 0.25, 1)
    tree.links.new(transparent.outputs[0], ray_output.inputs['Surface'])
    check('colored transmission', [1, 0.5, 0.25])

    if kind == 'SUN':
        # Only an explicit Alpha connection may use the image's fourth channel.
        texture = tree.nodes.new('ShaderNodeTexImage')
        texture.image = bpy.data.images.new('RGBA shadow', 4, 4, alpha=True, float_buffer=True)
        texture.image.pixels[:] = [0.75, 0.75, 0.75, 0.25] * 16
        texture.image.update()
        bsdf = tree.nodes.new('ShaderNodeBsdfPrincipled')
        bsdf.inputs['Alpha'].default_value = 0.5
        tree.links.new(texture.outputs['Color'], bsdf.inputs['Base Color'])
        tree.links.new(bsdf.outputs[0], ray_output.inputs['Surface'])
        check('independent opacity', 0.5)
        tree.links.new(texture.outputs['Alpha'], bsdf.inputs['Alpha'])
        check('linked opacity', 0.75)
        tree.links.new(transparent.outputs[0], ray_output.inputs['Surface'])

        # A miss after the last allowed transparent hit must let the sun through.
        # An opaque hit at the same boundary must still block it.
        tint = np.array([1.0, 0.95, 0.9])
        transparent.inputs['Color'].default_value = (*tint, 1.0)
        layers = []
        for index in range(1, 13):
            layer = blocker.copy()
            layer.location.z += index * 0.02
            scene.collection.objects.link(layer)
            layers.append(layer)
            if index == 11:
                check('twelve transparent layers', tint ** 12, atol=0.015)
                # The old fixed 5e-4 ray advance jumped over closely spaced sheets.
                for offset, sheet in enumerate(layers, start=1):
                    sheet.location.z = blocker.location.z + offset * 0.0002
                check('twelve closely spaced layers', tint ** 12, atol=0.015)
        cap = layers[-1]
        cap.material_slots[0].link = 'OBJECT'
        cap.active_material = blocker.active_material.copy()
        cap_tree = cap.active_material.node_tree
        cap_tree.links.new(cap_tree.nodes[opaque.name].outputs[0],
                           cap_tree.nodes[ray_output.name].inputs['Surface'])
        check('opaque behind twelve layers', 0, atol=0.015)
        for layer in layers:
            bpy.data.objects.remove(layer, do_unlink=True)
        transparent.inputs['Color'].default_value = (1, 0.5, 0.25, 1)

    # Hardware shadow replay must evaluate procedural Ray Surface inputs instead
    # of falling back to the CPU average. The two receiver samples see different
    # Window.X values and therefore must not collapse to one tint.
    coord = tree.nodes.new('ShaderNodeTexCoord')
    split = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(coord.outputs['Window'], split.inputs['Vector'])
    tree.links.new(split.outputs['X'], transparent.inputs['Color'])
    pixels, _ = render_mask(scene, directory / 'procedural_color.exr')
    samples = pixels[48, [24, 72], :3]
    print('PT_DIRECT_PROCEDURAL_COLOR', kind, samples, flush=True)
    assert np.isfinite(samples).all(), samples
    np.testing.assert_allclose(samples[:, 0], samples[:, 2], atol=0.05)
    assert abs(float(samples[0, 0]) - float(samples[1, 0])) > 0.05, samples

    alpha = tree.nodes.new('ShaderNodeBsdfPrincipled')
    alpha.inputs['Base Color'].default_value = (1, 1, 1, 1)
    alpha.inputs['Roughness'].default_value = 1.0
    tree.links.new(split.outputs['X'], alpha.inputs['Alpha'])
    tree.links.new(alpha.outputs[0], ray_output.inputs['Surface'])
    pixels, _ = render_mask(scene, directory / 'procedural_alpha.exr')
    samples = pixels[48, [24, 72], :3]
    print('PT_DIRECT_PROCEDURAL_ALPHA', kind, samples, flush=True)
    assert np.isfinite(samples).all(), samples
    np.testing.assert_allclose(samples[:, 0], samples[:, 2], atol=0.05)
    assert abs(float(samples[0, 0]) - float(samples[1, 0])) > 0.05, samples

    tree.links.remove(next(iter(alpha.inputs['Alpha'].links)))
    tree.links.new(split.outputs['X'], alpha.inputs['Transmission Weight'])
    pixels, _ = render_mask(scene, directory / 'procedural_transmission.exr')
    samples = pixels[48, [24, 72], :3]
    print('PT_DIRECT_PROCEDURAL_TRANSMISSION', kind, samples, flush=True)
    assert np.isfinite(samples).all(), samples
    np.testing.assert_allclose(samples[:, 0], samples[:, 2], atol=0.05)
    assert abs(float(samples[0, 0]) - float(samples[1, 0])) > 0.05, samples

    # Geometry -> Backfacing in MAT_SHADOW_TINT must reflect actual hit orientation,
    # not the proxy triangle's FrontFacing value.
    geom = tree.nodes.new('ShaderNodeNewGeometry')
    bf_trans = tree.nodes.new('ShaderNodeBsdfTransparent')
    bf_mix = tree.nodes.new('ShaderNodeMixShader')
    tree.links.new(geom.outputs['Backfacing'], bf_mix.inputs['Fac'])
    tree.links.new(opaque.outputs[0], bf_mix.inputs[1])
    tree.links.new(bf_trans.outputs[0], bf_mix.inputs[2])
    tree.links.new(bf_mix.outputs[0], ray_output.inputs['Surface'])
    # Blocker's default +Z normal faces away from the receiver (z=0 -> light z=4).
    # Flip normals in place so both front and back shadow hits intersect Blocker at z=1.
    blocker.data.flip_normals()
    bf_front, _ = render_mask(scene, directory / 'backfacing_front.exr')
    blocker.data.flip_normals()
    bf_back, _ = render_mask(scene, directory / 'backfacing_back.exr')
    print('PT_DIRECT_BACKFACING', kind, bf_front[48, 72, :3], bf_back[48, 72, :3], flush=True)
    np.testing.assert_allclose(bf_front[48, 72, :3] / bf_front[48, 24, :3], [0, 0, 0], atol=0.05)
    np.testing.assert_allclose(bf_back[48, 72, :3] / bf_back[48, 24, :3], [1, 1, 1], atol=0.05)
    print('PT_DIRECT_SHADOWS_OK', kind, flush=True)

    # Restore the static colored proxy before the filter-graph checks. The
    # preceding procedural transmission case deliberately leaves a dynamic link
    # in place for its render only.
    tree.links.remove(next(iter(alpha.inputs['Transmission Weight'].links)))
    tree.links.remove(next(iter(transparent.inputs['Color'].links)))
    tree.links.remove(next(iter(ray_output.inputs['Surface'].links)))
    transparent.inputs['Color'].default_value = (1.0, 0.5, 0.25, 1.0)
    tree.links.new(transparent.outputs[0], ray_output.inputs['Surface'])

    show_shadow_pass(scene)

    def check_shadow(expected):
        pixels, _ = render_mask(scene, directory / 'visibility.exr')
        values = pixels[48, [24, 72], 0]
        print('PT_FILTER_SHADOW', kind, values, flush=True)
        np.testing.assert_allclose(values, [1, expected], atol=0.025)

    check_shadow((1 + 0.5 + 0.25) / 3)
    tree.links.new(opaque.outputs[0], ray_output.inputs['Surface'])
    check_shadow(0)
    blocker.visible_shadow = False
    check_shadow(1)
    print('PT_FILTER_SHADOW_OK', kind, flush=True)


def check_subsurface_shadow(directory):
    """A sampled subsurface exit must keep its own visibility in the NPR Shadow socket."""
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=128, samples=16)
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    eevee = scene.eevee
    eevee.pathtracing_preset = 'CUSTOM'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = 16
    eevee.pathtracing_samples_per_pixel = 1
    eevee.pathtracing_denoiser_backend = 'NRD_SH'
    eevee.pathtracing_use_restir_gi = False
    eevee.pathtracing_use_psr = False
    eevee.pathtracing_use_sss = True

    bpy.ops.object.camera_add(location=(0, 0, 3))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 3
    bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, -0.08))
    receiver = bpy.context.object
    receiver.scale = (5, 5, 0.16)
    material = bpy.data.materials.new('Receiver')
    receiver.data.materials.append(material)
    bsdf = material.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = (0.7, 0.7, 0.7, 1)
    bsdf.inputs['Subsurface Scale'].default_value = 0.01
    # The opaque blocker is left of the shadow, so the test does not rely on a
    # camera-transparent material that would disable SIGMA for the entire scene.
    bpy.ops.mesh.primitive_plane_add(size=1, location=(-0.8, 0, 0.8))
    blocker = bpy.context.object
    blocker.scale = (0.44, 2, 1)
    material = bpy.data.materials.new('Blocker')
    blocker.data.materials.append(material)
    tree = material.node_tree
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (0, 0, 0, 1)
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    bpy.ops.object.light_add(type='SUN', location=(-2, 0, 2), rotation=(0, -np.pi / 4, 0))
    sun = bpy.context.object.data
    sun.energy = 6
    sun.angle = 0.008
    show_shadow_pass(scene)

    for label, weight, denoise in (('plain', 0, True), ('scatter-raw', 1, False), ('scatter-nrd', 1, True)):
        bsdf.inputs['Subsurface Weight'].default_value = weight
        eevee.pathtracing_use_denoise = denoise
        pixels, _ = _render_np(scene, directory / f'{label}.exr')
        backend = eevee.pathtracing_active_denoiser_backend
        lit = pixels[48:80, 90:100, 0].mean()
        dark = pixels[48:80, 60:68, 0].mean()
        print('PT_SPLIT_SHADOW', label, backend, lit, dark, flush=True)
        assert backend == ('NRD (Split Passes)' if denoise else 'Off'), backend
        np.testing.assert_allclose([lit, dark], [1, 0], atol=0.1)


with tempfile.TemporaryDirectory() as temp:
    run(Path(temp))
    for kind in ('SUN', 'POINT'):
        check_direct(Path(temp), kind)
    check_subsurface_shadow(Path(temp))
