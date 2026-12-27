# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Changing an unused material slot must not change the rendered silhouette of a glass mesh."""
import math
import os
from pathlib import Path
import tempfile

import bpy
import numpy as np


bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.world = bpy.data.worlds.new('Sky')
scene.frame_start, scene.frame_end = 1, 4
bpy.ops.object.camera_add(location=(0, -3, math.sqrt(3)), rotation=(math.pi / 3, 0, 0))
scene.camera = bpy.context.object
for frame, x in enumerate((-.04, 0, .04, .04), 1):
    scene.camera.location.x = x
    scene.camera.keyframe_insert(data_path='location', frame=frame)
bpy.ops.mesh.primitive_plane_add(size=18, location=(0, 0, -1.5))
floor = bpy.data.materials.new('Floor')
bpy.context.object.data.materials.append(floor)
floor.node_tree.nodes['Principled BSDF'].inputs['Emission Color'].default_value = (.9, .1, .2, 1)
floor.node_tree.nodes['Principled BSDF'].inputs['Emission Strength'].default_value = 1
bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=.72)
bpy.ops.object.shade_smooth()
mesh = bpy.context.object.data
unused = bpy.data.materials.new('Unused')
unused.surface_render_method = 'DITHERED'
mesh.materials.append(unused)
glass = bpy.data.materials.new('Glass')
bsdf = glass.node_tree.nodes['Principled BSDF']
bsdf.inputs['Roughness'].default_value = .004
bsdf.inputs['IOR'].default_value = 1.333
bsdf.inputs['Transmission Weight'].default_value = 1
mesh.materials.append(glass)
for face in mesh.polygons:
    face.material_index = 1

render = scene.render
render.engine = 'BLENDER_EEVEE'
render.resolution_x, render.resolution_y, render.resolution_percentage = 160, 100, 100
render.image_settings.file_format = 'OPEN_EXR'
render.image_settings.color_depth = '32'
pt = scene.eevee
pt.use_raytracing = pt.pathtracing_use_custom_samples = True
pt.ray_tracing_method = 'PATH_TRACING'
pt.pathtracing_res_scale_mode = '100'
pt.pathtracing_render_samples = pt.taa_render_samples = 1
pt.pathtracing_use_sharc = pt.pathtracing_use_restir_gi = False
pt.pathtracing_seq_enable = True
pt.pathtracing_seq_mode = 'FAST_AI'
pt.pathtracing_seq_samples = 1
pt.pathtracing_seq_warmup = pt.pathtracing_seq_discard_first = 0


def sequence(label, alpha):
    unused.node_tree.nodes['Principled BSDF'].inputs['Alpha'].default_value = alpha
    assert all(face.material_index == 1 for face in mesh.polygons)
    scene.frame_set(scene.frame_start)
    render.filepath = str(folder / (label + '-####'))
    assert bpy.ops.render.render(animation=True) == {'FINISHED'}
    assert pt.pathtracing_active_denoiser_backend == ('NRD' if pt.pathtracing_use_denoise else 'Off')
    frames = []
    for frame in range(scene.frame_start, scene.frame_end + 1):
        image = bpy.data.images.load(render.frame_path(frame=frame), check_existing=False)
        frames.append(np.array(image.pixels[:]).reshape(100, 160, 4)[::-1, :, :3])
        bpy.data.images.remove(image)
    result = np.stack(frames)
    assert np.isfinite(result).all()
    return result


with tempfile.TemporaryDirectory() as temp:
    folder = Path(os.environ.get('BLENDER_TEST_OUTPUT_DIR', temp))
    folder.mkdir(parents=True, exist_ok=True)
    errors = {}
    for backend in ('NRD_SH', 'NONE'):
        pt.pathtracing_use_denoise = backend == 'NRD_SH'
        pt.pathtracing_denoiser_backend = backend
        reference = sequence(backend + '-opaque', 1)
        variant = sequence(backend + '-alpha', .5)
        repeat = sequence(backend + '-repeat', 1)
        np.testing.assert_array_equal(reference, repeat)
        diff = abs(reference - variant).max(3)
        print('UNUSED_ALPHA', backend, 'max', diff.max(), 'changed', (diff > 0).sum((1, 2)),
              'where', np.unravel_index(diff.argmax(), diff.shape), flush=True)
        errors[backend] = diff.max()
    assert max(errors.values()) == 0, errors
print('PT_UNUSED_ALPHA_OK', flush=True)
