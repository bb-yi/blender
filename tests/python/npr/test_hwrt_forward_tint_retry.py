# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise instanced forward replay, hit overflow, occlusion, and a nonstandard depth test."""

import os
from pathlib import Path
import sys

import bpy
import gpu
import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def run(directory):
    gpu.init()
    assert bpy.context.scene.eevee.is_hardware_raytracing_supported
    scene = fixture(384, mode="PCF", quality=8, radius=.001, classify=False)
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 2
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'SCREEN'
    eevee.ray_tracing_options.use_hardware_shadows = True
    eevee.hardware_raytracing_shadow_transparency = 1
    eevee.hardware_raytracing_shadow_color_intensity = 1
    eevee.hardware_raytracing_shadow_samples = 16

    receiver = bpy.data.objects['Receiver']
    receiver.visible_shadow = False
    material = receiver.active_material
    material.surface_render_method = 'BLENDED'
    material.use_transparency_overlap = True
    surface = material.node_tree
    output = next(n for n in surface.nodes if n.type == 'OUTPUT_MATERIAL')
    emission = next(n for n in surface.nodes if n.type == 'EMISSION')
    mix = surface.nodes.new('ShaderNodeMixShader')
    mix.inputs[0].default_value = .75
    surface.links.new(surface.nodes.new('ShaderNodeBsdfTransparent').outputs[0], mix.inputs[1])
    surface.links.new(emission.outputs[0], mix.inputs[2])
    surface.links.new(mix.outputs[0], output.inputs['Surface'])

    # Cover the whole viewport with five camera-invisible layers. With 16 soft-shadow samples
    # this exceeds even the largest initial replay budget of 384 MiB.
    blocker = bpy.data.objects['Blocker']
    blocker.visible_camera = False
    blocker.color = (1, 1, 1, 1)
    for v, co in zip(blocker.data.vertices, ((-2, -2, 1), (2, -2, 1), (2, 2, 1), (-2, 2, 1))):
        v.co = co
    blocker.data.update()
    uv = blocker.data.uv_layers.new()
    for item, co in zip(uv.data, ((0, 0), (1, 0), (1, 1), (0, 1))):
        item.uv = co
    shadow = blocker.active_material.node_tree
    ray_output = shadow.nodes.new('ShaderNodeOutputRaySurface')
    transmit = shadow.nodes.new('ShaderNodeBsdfTransparent')
    texture = shadow.nodes.new('ShaderNodeTexImage')
    texture.image = bpy.data.images.new('Transmission bands', 8, 4, alpha=True, float_buffer=True)
    texture.image.pixels[:] = ([.625, .625, .625, 1] * 4 + [.875, .875, .875, 1] * 4) * 4
    texture.image.update()
    texture.interpolation = 'Closest'
    # Each instance must retain its own object resource when one indirect draw serves them all.
    product = shadow.nodes.new('ShaderNodeVectorMath')
    product.operation = 'MULTIPLY'
    shadow.links.new(texture.outputs['Color'], product.inputs[0])
    shadow.links.new(shadow.nodes.new('ShaderNodeObjectInfo').outputs['Color'], product.inputs[1])
    shadow.links.new(product.outputs[0], transmit.inputs['Color'])
    shadow.links.new(transmit.outputs[0], ray_output.inputs['Surface'])
    scales = (1, 1, .8, .6)
    for i, scale in enumerate(scales, 1):
        layer = blocker.copy()
        layer.color = (scale, scale, scale, 1)
        layer.location.z += .02 * i
        scene.collection.objects.link(layer)

    expected = .75 * np.array([.625 ** 5, .875 ** 5]) * np.prod(scales)

    def capture(name, reference):
        pixels, elapsed = render_mask(scene, directory / f"{name}.exr")
        # Remove the neutral world contribution behind the transparent red receiver.
        rgb = pixels[160:224, [96, 288]].mean(axis=0)
        bands = rgb[:, 0] - rgb[:, 1]
        print('FORWARD_TINT', name, bands.tolist(), elapsed, flush=True)
        np.testing.assert_allclose(bands, reference, atol=.001)
        return pixels

    baseline = capture('dense', expected)
    # Occlude the entire left half with a non-casting opaque blue foreground.
    bpy.ops.mesh.primitive_plane_add(size=2, location=(-1, 0, .5))
    front = bpy.context.object
    front.visible_shadow = False
    blue = bpy.data.materials.new('Blue foreground')
    blue.use_nodes = True
    front.data.materials.append(blue)
    emitter = blue.node_tree.nodes.new('ShaderNodeEmission')
    emitter.inputs['Color'].default_value = (0, 0, 1, 1)
    blue.node_tree.links.new(emitter.outputs[0], blue.node_tree.nodes['Material Output'].inputs['Surface'])
    clipped = capture('occluded', [0, expected[1]])
    np.testing.assert_allclose(clipped[192, 96], [0, 0, 1], atol=.015)
    np.testing.assert_allclose(clipped[16:-16, 224:-16], baseline[16:-16, 224:-16], atol=.015)

    material.ztest_mode = 'ALWAYS'
    visible = capture('depth-always', expected)
    np.testing.assert_allclose(visible[192, 96, 2], .25, atol=.015)
    np.testing.assert_allclose(visible[16:-16, 224:-16], baseline[16:-16, 224:-16], atol=.015)
    print("HWRT_FORWARD_TINT_RETRY_OK", flush=True)


if __name__ == "__main__":
    run(Path(os.environ['BLENDER_TEST_OUTPUT_DIR']))
