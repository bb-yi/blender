# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Run the full Forward pixel suite with PT and verify lighting on a partial refractor."""

import sys
import unittest
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
import test_npr_forward_refraction as forward


class PathTracingRefractionTest(forward.ForwardRefractionTest):
    def setup_scene(self):
        scene, back = forward.setup_scene()
        eevee = scene.eevee
        eevee.ray_tracing_method = 'PATH_TRACING'
        eevee.pathtracing_use_neeat = False
        eevee.pathtracing_use_sharc = False
        eevee.pathtracing_use_denoise = False
        eevee.pathtracing_res_scale_mode = '100'
        return scene, back

    def test_refraction_layer_peer(self):
        # A co-layer shell has no NPR reader of its own. It must not cover the face in
        # the frozen background sampled by the front material, in either sync order.
        self.scene.eevee.npr_forward_refraction_mode = 'LEGACY'
        reference = forward.render('peer_face')
        shell = forward.emission_material('Shell', (.02, .01, .01))
        shell.use_raytrace_refraction = True
        peer = forward.plane('Shell', shell, z=-1, layer=0)
        forward.glass('Front', layer=0)
        self.same(reference, forward.render('peer_legacy'))
        self.scene.eevee.npr_forward_refraction_mode = 'LAYERED'
        self.same(reference, forward.render('peer_layered'))
        peer.refraction_layer_index = -1
        behind = forward.render('peer_behind')
        np.testing.assert_allclose(forward.center(behind)[:3], (.02, .01, .01), atol=.01)
        peer.refraction_layer_index = 0
        self.same(reference, forward.render('peer_restored'))

    def test_camera_world_behind_alpha(self):
        self.back.hide_render = True
        tree = self.scene.world.node_tree
        lighting = tree.nodes['Background']
        camera = tree.nodes.new('ShaderNodeBackground')
        lighting.inputs['Color'].default_value = (1, 0, 0, 1)
        camera.inputs['Color'].default_value = (0, 0, 1, 1)
        mix = tree.nodes.new('ShaderNodeMixShader')
        path = tree.nodes.new('ShaderNodeLightPath')
        tree.links.new(path.outputs['Is Camera Ray'], mix.inputs[0])
        tree.links.new(lighting.outputs[0], mix.inputs[1])
        tree.links.new(camera.outputs[0], mix.inputs[2])
        tree.links.new(mix.outputs[0], tree.nodes['World Output'].inputs['Surface'])
        front = forward.forward_plane('Additive', (0, 0.4, 0), z=0, additive=True)
        solo = forward.center(forward.render('forward_sky_only'))
        panel = forward.forward_plane('Dithered', (0, 1, 0), alpha=0.5, z=-1, x=1.2, size=0.5)
        panel.active_material.surface_render_method = 'DITHERED'
        other = forward.center(forward.render('forward_sky_other'))
        # An unlit filter and a lit surface take different continuation paths to the world.
        front.hide_render = True
        panel.location.x = 0
        unlit = forward.center(forward.render('unlit_sky'))
        mat = bpy.data.materials.new('Lit')
        bsdf = mat.node_tree.nodes['Principled BSDF']
        bsdf.inputs['Base Color'].default_value = (0.01, 0.01, 0.01, 1)
        bsdf.inputs['Specular IOR Level'].default_value = 0
        bsdf.inputs['Alpha'].default_value = 0.5
        bsdf.inputs['Emission Color'].default_value = (0, 1, 0, 1)
        bsdf.inputs['Emission Strength'].default_value = 1
        panel.data.materials[0] = mat
        lit = forward.center(forward.render('lit_sky'))
        np.testing.assert_allclose(solo[:3], (0, 0.4, 1), atol=.02, rtol=0)
        np.testing.assert_allclose(other[:3], solo[:3], atol=.02, rtol=0)
        for sample in (unlit, lit):
            np.testing.assert_allclose(sample[:3], (0, 0.5, 0.5), atol=.02, rtol=0)

    def test_scaled_camera_world_at_alpha_edge(self):
        self.back.hide_render = True
        eevee = self.scene.eevee
        eevee.pathtracing_use_custom_samples = True
        eevee.pathtracing_render_samples = 1
        self.scene.world.node_tree.nodes['Background'].inputs['Color'].default_value = (0, 0, 1, 1)
        panel = forward.forward_plane('Dithered', (0, 1, 0), alpha=.5, z=-1, size=4)
        panel.active_material.surface_render_method = 'DITHERED'
        stripe = forward.plane('Opaque', forward.emission_material('Opaque', (1, 0, 0)), z=0, size=4)
        stripe.scale.x = .45 * self.scene.camera.data.ortho_scale / self.scene.render.resolution_x / 4
        stripe.rotation_euler.z = .171
        for scale in ('100', '67', '50'):
            with self.subTest(scale=scale):
                eevee.pathtracing_res_scale_mode = scale
                rgb = forward.render('stripe_' + scale)[8:-8, 8:-8, :3]
                self.assertGreater(float(rgb[..., 0].max()), .75)
                # Any filtered mixture of red foreground and cyan background preserves G == B.
                # A red emission read as the world behind the green filter would produce yellow.
                red = rgb[rgb[..., 0] > .01]
                np.testing.assert_allclose(red[:, 1], red[:, 2], atol=.02, rtol=0)

    def test_mixed_forward_slots(self):
        # The same two layers must composite identically across and within TLAS instances.
        self.scene.eevee.pathtracing_use_custom_samples = True
        self.scene.eevee.pathtracing_render_samples = 16
        front = forward.forward_plane('Additive', (0.4, 0, 0), z=0, additive=True)
        back = forward.forward_plane('Dithered', (0, 1, 0), alpha=0.5, z=-1)
        back.active_material.surface_render_method = 'DITHERED'
        separate = forward.center(forward.render('separate_forward_slots'))
        front.select_set(True)
        bpy.ops.object.join()
        self.assertEqual(len(back.data.materials), 2)
        mixed = forward.center(forward.render('mixed_forward_slots'))
        # A half-green backing over (0.05, 0.65, 0.15), plus exactly one red layer.
        np.testing.assert_allclose(mixed[:3], (0.425, 0.825, 0.075), atol=.02, rtol=0)
        np.testing.assert_allclose(separate[:3], mixed[:3], atol=.02, rtol=0)

    def test_absorption_inside_glass(self):
        """Colored glass attenuates only the distance traveled inside the solid."""
        self.scene.world = None
        self.back.data.materials[0] = forward.emission_material('White', (1, 1, 1))
        eevee = self.scene.eevee
        eevee.pathtracing_use_custom_samples = True
        eevee.pathtracing_render_samples = 8
        eevee.pathtracing_max_bounces = 6
        eevee.pathtracing_use_psr = False
        eevee.pathtracing_use_restir_gi = False
        eevee.pathtracing_use_volume = True
        eevee.pathtracing_volume_mode = 'LEGACY_BOX'
        bpy.ops.mesh.primitive_cube_add(size=1)
        cube = bpy.context.object
        cube.scale = (4, 4, 1)
        material = bpy.data.materials.new('Absorbing glass')
        cube.data.materials.append(material)
        tree = material.node_tree
        tree.nodes.clear()
        output = tree.nodes.new('ShaderNodeOutputMaterial')
        glass = tree.nodes.new('ShaderNodeBsdfGlass')
        glass.inputs['IOR'].default_value = 1.02
        glass.inputs['Roughness'].default_value = 0
        glass.inputs['Color'].default_value = (1, 1, 1, 1)
        tree.links.new(glass.outputs[0], output.inputs['Surface'])
        clear = forward.center(forward.render('glass_clear'))[:3]
        self.assertGreater(float(clear.min()), 0.9)

        color = np.array((0.1, 0.4, 1.0))
        absorption = tree.nodes.new('ShaderNodeVolumeAbsorption')
        absorption.inputs['Color'].default_value = (*color, 1)
        absorption.inputs['Density'].default_value = 1
        emission = tree.nodes.new('ShaderNodeEmission')
        emission.inputs['Strength'].default_value = 0
        add = tree.nodes.new('ShaderNodeAddShader')
        tree.links.new(emission.outputs[0], add.inputs[0])
        tree.links.new(absorption.outputs[0], add.inputs[1])
        for name, node in (('direct', absorption), ('add', add)):
            tree.links.new(node.outputs[0], output.inputs['Volume'])
            for thickness in (1, 0.5):
                with self.subTest(node=name, thickness=thickness):
                    cube.scale.z = thickness
                    value = forward.center(forward.render(f'glass_{name}_{thickness}'))[:3]
                    expected = np.exp(-thickness * (1 - color))
                    np.testing.assert_allclose(value / clear, expected, atol=0.02)

    def test_total_internal_reflection(self):
        """Two 45-degree internal reflections must reach the same exit with a short budget."""
        eevee = self.scene.eevee
        eevee.pathtracing_preset = 'CUSTOM'
        eevee.pathtracing_use_denoise = False
        eevee.pathtracing_use_custom_samples = True
        eevee.pathtracing_render_samples = 8
        eevee.pathtracing_use_psr = False
        eevee.pathtracing_use_restir_gi = False
        eevee.pathtracing_use_rr = False
        self.scene.world = None
        self.back.data.materials[0] = forward.emission_material('Exit', (1, 1, 1))
        self.back.location = (1, 0, -1)
        self.back.dimensions.x = .75
        # The central orthographic ray enters at x=0, turns at x+z=0 and x+z=1,
        # then leaves at x=1. At both turns sin(theta_t)^2 = 1.5^2 / 2 > 1.
        bpy.ops.mesh.primitive_cube_add(size=1)
        prism = bpy.context.object
        for vertex in prism.data.vertices:
            vertex.co.x += .5 - vertex.co.z
        prism.data.update()
        material = bpy.data.materials.new('Prism')
        prism.data.materials.append(material)
        tree = material.node_tree
        glass = tree.nodes.new('ShaderNodeBsdfGlass')
        glass.inputs['IOR'].default_value = 1.5
        glass.inputs['Roughness'].default_value = 0
        glass.inputs['Color'].default_value = (1, 1, 1, 1)
        tree.links.new(glass.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
        eevee.pathtracing_max_bounces = 8
        deep = forward.center(forward.render('prism_deep'))[:3]
        self.assertEqual(eevee.pathtracing_max_bounces, 8)
        eevee.pathtracing_max_bounces = 3
        short = forward.center(forward.render('prism_short'))[:3]
        self.assertEqual(eevee.pathtracing_max_bounces, 3)
        self.assertGreater(float(deep.min()), .8)
        np.testing.assert_allclose(short, deep, atol=.03, rtol=0)
        # Without internal reflections the ray stays at x=0 and misses the exit board.
        glass.inputs['IOR'].default_value = 1
        straight = forward.center(forward.render('prism_straight'))[:3]
        np.testing.assert_allclose(straight, 0, atol=.01)

    def test_refracted_receiver_guides(self):
        """NRD should follow the tilted receiver through glass unless the surface is locked."""
        eevee = self.scene.eevee
        eevee.pathtracing_use_custom_samples = True
        eevee.pathtracing_render_samples = 1
        eevee.pathtracing_use_denoise = True
        eevee.pathtracing_denoiser_backend = 'NRD_SH'
        eevee.use_pathtracing_cycles_alignment = True
        eevee.pathtracing_use_psr = False
        eevee.pathtracing_use_restir_gi = False
        self.scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
        receiver = bpy.data.materials.new('Receiver')
        receiver.node_tree.nodes['Principled BSDF'].inputs['Roughness'].default_value = .72
        self.back.data.materials[0] = receiver
        self.back.rotation_euler.y = np.pi / 6
        bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, -.1))
        slab = bpy.context.object
        slab.scale = (5, 5, .2)
        glass = bpy.data.materials.new('Glass')
        slab.data.materials.append(glass)
        bsdf = glass.node_tree.nodes['Principled BSDF']
        bsdf.inputs['Roughness'].default_value = .004
        bsdf.inputs['IOR'].default_value = 1.333
        bsdf.inputs['Transmission Weight'].default_value = 1

        def guide(label, view):
            eevee.pathtracing_debug_view = view
            value = forward.center(forward.render('guide_' + label))[:3]
            self.assertEqual(eevee.pathtracing_active_denoiser_backend, 'NRD')
            return value

        normal = guide('normal', 'GUIDE_NORMAL') * 2 - 1
        roughness = guide('roughness', 'GUIDE_ROUGHNESS')
        # One object has two material slots. A TLAS mask alone cannot hide the left half
        # from transmission while keeping the right half visible behind the slab.
        visible = bpy.data.materials.new('Visible card')
        visible.node_tree.nodes['Principled BSDF'].inputs['Roughness'].default_value = .24
        hidden = visible.copy()
        tree = hidden.node_tree
        mix = tree.nodes.new('ShaderNodeMixShader')
        path = tree.nodes.new('ShaderNodeLightPath')
        tree.links.new(path.outputs['Is Transmission Ray'], mix.inputs[0])
        tree.links.new(tree.nodes['Principled BSDF'].outputs[0], mix.inputs[1])
        tree.links.new(tree.nodes.new('ShaderNodeBsdfTransparent').outputs[0], mix.inputs[2])
        tree.links.new(mix.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
        mesh = bpy.data.meshes.new('Split card')
        mesh.from_pydata([(x, y, -.6) for y in (-1, 1) for x in (-1.5, 0, 1.5)], [],
                         [(0, 1, 4, 3), (1, 2, 5, 4)])
        mesh.materials.append(hidden)
        mesh.materials.append(visible)
        mesh.polygons[1].material_index = 1
        card = bpy.data.objects.new(mesh.name, mesh)
        self.scene.collection.objects.link(card)
        eevee.pathtracing_debug_view = 'GUIDE_ROUGHNESS'
        slots = forward.render('guide_transmission_slots')
        self.assertEqual(eevee.pathtracing_active_denoiser_backend, 'NRD')
        np.testing.assert_allclose(slots[56:72, 28:36, :3], .72, atol=.01)
        np.testing.assert_allclose(slots[56:72, 92:100, :3], .24, atol=.01)
        card.hide_render = True
        thin = guide('thin', 'SPECULAR_HIT_DISTANCE')
        # Moving only the rear interface preserves the total path at normal incidence.
        slab.location.z, slab.scale.z = -.7, 1.4
        thick = guide('thick', 'SPECULAR_HIT_DISTANCE')
        glass.pt_dominant_bounce = 'SURFACE'
        surface = guide('surface', 'GUIDE_NORMAL')
        glass.pt_dominant_bounce = 'AUTO'
        glass.pt_block_mv = True
        blocked = guide('blocked', 'GUIDE_NORMAL')
        glass.pt_block_mv = False
        self.back.hide_render = True
        sky = guide('world', 'SPECULAR_HIT_DISTANCE')

        np.testing.assert_allclose(normal, (.5, 0, np.sqrt(.75)), atol=.006)
        np.testing.assert_allclose(roughness, .72, atol=.01)
        self.assertTrue(0 < thin[0] < 1)
        np.testing.assert_allclose(thick, thin, rtol=.01)
        np.testing.assert_allclose(sky, 1, atol=.004)
        for locked in (surface, blocked):
            np.testing.assert_allclose(locked, (.5, .5, 1), atol=.004)

    def test_lit_refractor(self):
        bpy.ops.object.light_add(type='SUN')
        bpy.context.object.data.energy = 2
        bpy.context.object.data.angle = 0
        reference = forward.render('lit_background')
        obj = forward.glass()
        obj.scale.x = .5
        tree = obj.data.materials[0].node_tree
        output = next(n for n in tree.nodes if n.type == 'OUTPUT_MATERIAL')
        tree.links.new(tree.nodes.new('ShaderNodeBsdfDiffuse').outputs[0], output.inputs['Surface'])
        npr = output.nprtree
        back = next(n for n in npr.nodes if n.bl_idname == 'ShaderNodeNPR_Refraction')
        target = next(n for n in npr.nodes if n.bl_idname == 'ShaderNodeNPR_Output')
        direct = npr.nodes.new('ShaderNodeNPR_Input').outputs['Diffuse Direct']
        mix = npr.nodes.new('ShaderNodeMixRGB')
        mix.inputs[0].default_value = .5
        npr.links.new(back.outputs['Combined Color'], mix.inputs[1])
        npr.links.new(direct, mix.inputs[2])
        npr.links.new(mix.outputs[0], target.inputs['Color'])
        actual = forward.render('lit_refractor')
        expected = .5 * (forward.center(reference)[:3] + 2 / np.pi)
        np.testing.assert_allclose(forward.center(actual)[:3], expected, atol=.015, rtol=0)
        np.testing.assert_allclose(actual[:, :24], reference[:, :24], atol=.002, rtol=0)


if __name__ == '__main__':
    gpu.init()
    assert gpu.platform.backend_type_get() == 'VULKAN'
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(PathTracingRefractionTest)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if not result.wasSuccessful():
        raise SystemExit(1)
    print('PT_REFRACTION_OK', result.testsRun, flush=True)
