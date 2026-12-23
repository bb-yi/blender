# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check the method API, independent PT settings and real-time Ray Surface visibility."""

import os
from pathlib import Path
import sys

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def check_methods(directory):
    eevee = bpy.context.scene.eevee
    methods = eevee.bl_rna.properties["ray_tracing_method"].enum_items
    assert list(methods.keys()) == ["PROBE", "SCREEN", "PATH_TRACING"], list(methods.keys())
    assert not any(name.startswith("use_hardware_raytracing_") for name in eevee.bl_rna.properties.keys())
    assert not eevee.ray_tracing_options.use_hardware_shadows
    assert eevee.hardware_raytracing_shadow_samples == 2
    assert eevee.hardware_raytracing_shadow_transparency == 0.5
    assert eevee.hardware_raytracing_shadow_color_intensity == 0.5
    for name, enabled in (("PROBE", True), ("SCREEN", False), ("PATH_TRACING", True)):
        eevee.ray_tracing_method = name
        eevee.ray_tracing_options.use_hardware_shadows = enabled
        path = str(directory / (name + ".blend"))
        bpy.ops.wm.save_as_mainfile(filepath=path, check_existing=False)
        bpy.ops.wm.open_mainfile(filepath=path)
        eevee = bpy.context.scene.eevee
        assert eevee.ray_tracing_method == name
        assert eevee.ray_tracing_options.use_hardware_shadows == enabled


def check_visibility(directory):
    scene = fixture(96, mode='PCF', quality=8)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.hardware_raytracing_shadow_color_intensity = 1.0
    eevee.hardware_raytracing_shadow_transparency = 1.0
    blocker = bpy.data.objects['Blocker']
    receiver = bpy.data.objects['Receiver'].active_material
    tree = blocker.active_material.node_tree
    output = next(node for node in tree.nodes if node.type == 'OUTPUT_MATERIAL')
    ray_output = tree.nodes.new('ShaderNodeOutputRaySurface')
    transparent = tree.nodes.new('ShaderNodeBsdfTransparent')
    transparent.inputs['Color'].default_value = (0.25, 0.25, 0.25, 1)
    ray_link = tree.links.new(transparent.outputs[0], ray_output.inputs['Surface'])

    def capture(name, expected):
        pixels, elapsed = render_mask(scene, directory / (name + ".exr"))
        values = pixels[48, [24, 60, 84], :3]
        print("SHADOW_MODES", name, values.tolist(), round(elapsed, 4), flush=True)
        np.testing.assert_allclose(values, [[1, 1, 1], *[[v, 1, v] for v in expected]], atol=0.015)

    for method in ('PROBE', 'SCREEN'):
        eevee.ray_tracing_method = method
        for step, enabled in enumerate((False, True, False)):
            eevee.ray_tracing_options.use_hardware_shadows = enabled
            capture(f"{method}-{step}-{enabled}", [0.25 if enabled else 0.0] * 2)
            eevee.ray_tracing_method = 'PATH_TRACING'
            capture(f"PT-{method}-{step}-{enabled}", [0.25, 0.25])
            eevee.ray_tracing_method = method
            assert eevee.ray_tracing_options.use_hardware_shadows == enabled

    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.use_raytracing = False
    capture("no-raytracing", [0.0, 0.0])
    eevee.use_raytracing = True
    ray_link.is_muted = True
    capture("muted", [0.0, 0.0])
    ray_link.is_muted = False
    eevee.hardware_raytracing_shadow_transparency = 0.5
    capture("half-strength", [0.125, 0.125])
    eevee.hardware_raytracing_shadow_transparency = 1.0

    uv = blocker.data.uv_layers.new()
    for item, coords in zip(uv.data, ((0, 0), (5, 0), (5, 1), (0, 1))):
        item.uv = coords
    texture = tree.nodes.new("ShaderNodeTexImage")
    texture.image = bpy.data.images.new("Shadow bands", 8, 4, alpha=True, float_buffer=True)
    texture.image.pixels[:] = ([0.375, 0.375, 0.375, 1] * 2 + [0.75, 0.75, 0.75, 1] * 6) * 4
    texture.image.update()
    texture.interpolation = 'Closest'
    tree.links.new(texture.outputs['Color'], transparent.inputs['Color'])
    for method in ('PROBE', 'SCREEN'):
        eevee.ray_tracing_method = method
        for mode in ('DITHERED', 'BLENDED'):
            receiver.surface_render_method = mode
            capture(f"{method}-{mode}", [0.375, 0.75])
        blocker.visible_shadow = False
        capture(f"{method}-no-caster", [1, 1])
        blocker.visible_shadow = True

    # Changing the image in place and sharing the geometry must update every hit.
    texture.image.pixels[:] = ([0.625, 0.625, 0.625, 1] * 2 + [0.875, 0.875, 0.875, 1] * 6) * 4
    texture.image.update()
    for i in range(1, 5):
        layer = blocker.copy()
        layer.location.z += 0.02 * i
        scene.collection.objects.link(layer)
    for method in ('PROBE', 'SCREEN'):
        eevee.ray_tracing_method = method
        for mode in ('DITHERED', 'BLENDED'):
            receiver.surface_render_method = mode
            capture(f"{method}-{mode}-stack", [0.625 ** 5, 0.875 ** 5])


def check_optics(directory):
    scene = fixture(96, mode='PCF', quality=8)
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.hardware_raytracing_shadow_transparency = 1.0
    eevee.hardware_raytracing_shadow_color_intensity = 1.0
    material = bpy.data.objects['Blocker'].active_material
    tree = material.node_tree
    output = next(node for node in tree.nodes if node.type == 'OUTPUT_MATERIAL')
    ray_output = tree.nodes.new('ShaderNodeOutputRaySurface')
    glass = tree.nodes.new('ShaderNodeBsdfGlass')
    glass.inputs['Color'].default_value = (1, 1, 1, 1)
    tree.links.new(glass.outputs[0], ray_output.inputs['Surface'])

    def verify(label, value):
        for method in ('PROBE', 'SCREEN', 'PATH_TRACING'):
            eevee.ray_tracing_method = method
            pixels, _ = render_mask(scene, directory / f"{label}-{method}.exr")
            visibility = pixels[48, 72, :3]
            print("SHADOW_OPTICS", label, method, visibility, flush=True)
            np.testing.assert_allclose(visibility, [value, 1, value], atol=0.015)

    # Only clear, solid glass with a bending interface loses energy along the straight ray.
    for label, shape, ior, roughness, expected in (
            ('solid', 'SPHERE', 1.5, 0.0, 0.55),
            ('neutral', 'SPHERE', 1.0, 0.0, 1.0),
            ('frosted', 'SPHERE', 1.5, 0.4, 1.0),
            ('thin', 'SLAB', 1.5, 0.0, 1.0)):
        material.thickness_mode = shape
        glass.inputs['IOR'].default_value = ior
        glass.inputs['Roughness'].default_value = roughness
        verify(label, expected)

    surface = tree.nodes.new('ShaderNodeBsdfPrincipled')
    surface.inputs['Transmission Weight'].default_value = 0.8
    surface.inputs['Metallic'].default_value = 0.25
    surface.inputs['Base Color'].default_value = (0.5, 0.5, 0.5, 1)
    tree.links.new(surface.outputs[0], ray_output.inputs['Surface'])
    fraction = 0.8 * (1 - 0.25)
    verify('mixed', fraction * (1 - 0.5 * fraction))


def check_light_layers(directory):
    from test_npr_foreach_light import setup_render_scene, add_point_light

    bpy.ops.wm.read_factory_settings(use_empty=False)
    setup_render_scene("ShadowLayers", "sum")
    scene = bpy.context.scene
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    tree = bpy.data.node_groups["ShadowLayersTree"]
    source = tree.nodes["Foreach A Input"]
    masked = tree.nodes.new("ShaderNodeVectorMath")
    masked.operation = 'MULTIPLY'
    tree.links.new(source.outputs["Color"], masked.inputs[0])
    tree.links.new(source.outputs["Shadow Mask"], masked.inputs[1])
    tree.links.new(masked.outputs[0], tree.nodes["Foreach A Add"].inputs[1])
    bpy.ops.mesh.primitive_cube_add(size=0.5, location=(0.5, 0, 1))
    blocker = bpy.context.object
    lights = []

    def center(label):
        image, _ = render_mask(scene, directory / (label + ".exr"))
        return image[image.shape[0] // 2, image.shape[1] // 2, :3]

    # Only the last lamp contributes red. The other lights miss the blocker.
    for count in (1, 8, 9, 16, 17, 31, 32, 33):
        if lights:
            lights[-1].data.color = (0, 1, 0)
            lights[-1].location.x = -1
        while len(lights) < count:
            lights.append(add_point_light(f"Point {len(lights)}", (0, 1, 0),
                                          location=(-1, 0, 2), use_shadow=True))
        lights[-1].data.color = (1, 0, 0)
        lights[-1].location.x = 1
        for method in ('PROBE', 'SCREEN'):
            scene.eevee.ray_tracing_method = method
            blocker.hide_render = False
            blocked = center(f"{method}-{count}-blocked")
            blocker.hide_render = True
            lit = center(f"{method}-{count}-lit")
            print("SHADOW_LAYERS", method, count, blocked, lit, flush=True)
            assert lit[0] > 0.05 and blocked[0] < 0.02 * lit[0]
            np.testing.assert_allclose(blocked[1:], lit[1:], atol=0.01, rtol=0.01)
            if count in (17, 33):
                blocker.hide_render = False
                lights[-1].data.use_shadow = False
                np.testing.assert_allclose(center(f"{method}-disabled"), lit, atol=0.01, rtol=0.01)
                lights[-1].data.use_shadow = True


if __name__ == "__main__":
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    check_methods(directory)
    gpu.init()
    if not bpy.context.scene.eevee.is_hardware_raytracing_supported:
        print("Skipping hardware shadow test: Vulkan ray queries are unavailable")
        sys.exit(0)
    check_visibility(directory)
    check_optics(directory)
    check_light_layers(directory)
    print("HWRT_SHADOW_MODES_OK", flush=True)
