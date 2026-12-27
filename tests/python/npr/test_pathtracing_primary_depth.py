# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""A thin receiver at a grazing angle must not shadow itself when the near clip moves."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_pathtracing_curves_hair_and_froxel_volume import _configure_pt, _render_np


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    _configure_pt(scene, size=200, samples=8)
    scene.render.resolution_x = 480
    scene.eevee.pathtracing_use_custom_samples = True
    scene.eevee.pathtracing_render_samples = 8
    scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0.0
    bpy.ops.object.light_add(type='SUN')
    bpy.context.object.data.energy = np.pi
    bpy.ops.mesh.primitive_cube_add(size=2, location=(0, 16, -0.003))
    receiver = bpy.context.object
    receiver.scale = (5, 29, 0.003)
    bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
    material = bpy.data.materials.new('Diffuse receiver')
    receiver.data.materials.append(material)
    tree = material.node_tree
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (0.6, 0.6, 0.6, 1)
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])

    bpy.ops.object.camera_add(location=(-0.49, -4.774, 0.826), rotation=(1.645176, 0, -0.057624))
    scene.camera = bpy.context.object
    camera = scene.camera.data
    camera.sensor_fit = 'VERTICAL'
    camera.lens = 38.18
    camera.clip_end = 500
    for projection in ('PERSP', 'ORTHO'):
        camera.type = projection
        if projection == 'ORTHO':
            scene.camera.location = (0, 10, 2)
            scene.camera.rotation_euler = (0, 0, 0)
            camera.ortho_scale = 4
        for scale in ('100', '67'):
            scene.eevee.pathtracing_res_scale_mode = scale
            levels = []
            for clip_start in (0.01, 0.0001):
                camera.clip_start = clip_start
                pixels, _ = _render_np(scene, directory / f'{projection}-{scale}-{clip_start}.exr')
                # Read the interior of the slab, away from its silhouette and the far edge.
                levels.append(pixels[49:65, 203:250, :3].mean(axis=2))
            control, small = levels
            print('PT_PRIMARY_DEPTH', projection, scale, control.mean(), small.mean(), flush=True)
            assert control.mean() > 0.3, 'Control receiver is not illuminated'
            assert np.mean(np.abs(small - control)) < 0.08 * control.mean(), 'Near clip changed lighting'


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp))
    print('PT_PRIMARY_DEPTH_OK', flush=True)
