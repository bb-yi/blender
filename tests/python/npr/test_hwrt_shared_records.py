# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Independent meshes can share shader data until their UV values diverge."""

import os
from pathlib import Path
import sys

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def main():
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    scene = fixture(96, mode='NATIVE_BSDF')
    scene.world.use_nodes = True
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    bpy.data.objects['Blocker'].hide_render = True
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    settings = scene.eevee
    settings.use_fast_gi = False
    settings.use_raytracing = True
    settings.pathtracing_res_scale_mode = '100'
    settings.pathtracing_use_denoise = False
    settings.pathtracing_use_diffuse = False
    settings.pathtracing_use_specular = False
    settings.pathtracing_use_sharc = False
    settings.pathtracing_use_neeat = False
    settings.hardware_raytracing_shadow_transparency = 0
    settings.hardware_raytracing_shadow_samples = 1
    material = bpy.data.materials.new('Texture coverage')
    material.use_nodes = True
    material.use_transparent_shadow = True
    tree = material.node_tree
    source = tree.nodes.new('ShaderNodeTexImage')
    source.interpolation = 'Closest'
    source.image = bpy.data.images.new('Half cutout', 8, 4, alpha=True, float_buffer=True)
    values = np.ones((4, 8, 4), dtype=np.float32)
    values[:, :4, 3] = 0
    source.image.pixels.foreach_set(values.ravel())
    source.image.update()
    source.image.pack()
    tree.links.new(source.outputs['Alpha'], tree.nodes['Principled BSDF'].inputs['Alpha'])
    casters = []
    for x in (-1, 1):
        bpy.ops.mesh.primitive_plane_add(size=1.8, location=(x, 0, 1))
        obj = bpy.context.object
        obj.visible_camera = False
        obj.data.materials.append(material)
        casters.append(obj)
    assert casters[0].data != casters[1].data

    def flip(obj):
        for point in obj.data.uv_layers.active.data:
            point.uv.x = 1 - point.uv.x
        obj.data.update()

    def sample(method, label):
        frame, _ = render_mask(scene, directory / f"{method}-{label}.exr")
        assert gpu.platform.backend_type_get() == 'VULKAN'
        return np.array([frame[44:52, c - 3:c + 3, 0].mean() for c in (12, 36, 60, 84)])

    for method in ('SCREEN', 'PATH_TRACING'):
        settings.ray_tracing_method = method
        settings.ray_tracing_options.use_hardware_shadows = method == 'SCREEN'
        for obj in casters:
            obj.hide_render = True
        reference = sample(method, 'open')
        assert min(reference) > 0.05, reference
        for obj in casters:
            obj.hide_render = False
        # Measure the scene's indirect/specular baseline with opaque casters.
        # Only direct sun visibility should change with UVs.
        alpha = tree.nodes['Principled BSDF'].inputs['Alpha']
        tree.links.remove(alpha.links[0])
        blocked = sample(method, 'opaque')
        assert np.all(blocked < reference * 0.25), (reference, blocked)
        tree.links.new(source.outputs['Alpha'], alpha)
        for index, expected in ((None, [1, 0, 1, 0]), (1, [1, 0, 0, 1]),
                                (0, [0, 1, 0, 1])):
            if index is not None:
                flip(casters[index])
            actual = (sample(method, str(index)) - blocked) / (reference - blocked)
            print('SHARED_RECORDS', method, index, actual, flush=True)
            np.testing.assert_allclose(actual, expected, atol=0.05)
        for obj in casters:
            flip(obj)
    print('HWRT_SHARED_RECORDS_OK', flush=True)


if __name__ == '__main__':
    main()
