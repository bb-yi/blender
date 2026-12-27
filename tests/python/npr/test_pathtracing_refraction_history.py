# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check NRD motion on flat, curved, and closed refractors during consecutive camera moves."""

import math
import os
from pathlib import Path
import tempfile

import bpy
import numpy as np


bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.world = bpy.data.worlds.new('Sky')
render = scene.render
render.engine = 'BLENDER_EEVEE'
render.resolution_x, render.resolution_y, render.resolution_percentage = 160, 100, 100
render.image_settings.file_format = 'OPEN_EXR'
render.image_settings.color_depth = '32'
pt = scene.eevee
pt.use_raytracing = pt.pathtracing_use_custom_samples = pt.pathtracing_use_denoise = True
pt.ray_tracing_method = 'PATH_TRACING'
pt.pathtracing_res_scale_mode = '100'
pt.pathtracing_denoiser_backend = 'NRD_SH'
pt.pathtracing_debug_view = 'GUIDE_MOTION'
pt.pathtracing_seq_enable = True
pt.pathtracing_seq_mode = 'FAST_AI'
pt.pathtracing_seq_samples = 1
pt.pathtracing_seq_warmup = pt.pathtracing_seq_discard_first = 0

bpy.ops.object.camera_add(location=(0, -3, math.sqrt(3)), rotation=(math.pi / 3, 0, 0))
scene.camera = bpy.context.object
camera_x = np.array([-.05, -.01, 0, .12, .12])
scene.frame_start, scene.frame_end = 1, len(camera_x)
for frame, x in enumerate(camera_x, 1):
    scene.camera.location.x = x
    scene.camera.keyframe_insert(data_path='location', frame=frame)
focal_px = render.resolution_x * scene.camera.data.lens / scene.camera.data.sensor_width
bpy.ops.mesh.primitive_plane_add(size=18, location=(0, 0, -1.5))
bpy.context.object.data.materials.append(bpy.data.materials.new('Bottom'))
glass = bpy.data.materials.new('Water')
bsdf = glass.node_tree.nodes['Principled BSDF']
bsdf.inputs['Roughness'].default_value = .004
bsdf.inputs['IOR'].default_value = 1.333
bsdf.inputs['Transmission Weight'].default_value = 1


def guides(label):
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(os.environ.get('BLENDER_TEST_OUTPUT_DIR', temp))
        folder.mkdir(parents=True, exist_ok=True)
        render.filepath = str(folder / (label + '-####'))
        assert bpy.ops.render.render(animation=True) == {'FINISHED'}
        assert pt.pathtracing_active_denoiser_backend == 'NRD'
        frames = []
        for frame in range(scene.frame_start, scene.frame_end + 1):
            image = bpy.data.images.load(render.frame_path(frame=frame), check_existing=False)
            frames.append(np.array(image.pixels[:]).reshape(100, 160, 4)[::-1, :, 0])
            bpy.data.images.remove(image)
    # GUIDE_MOTION encodes +X transport above .5 and the out-of-view sentinel at zero.
    red = np.stack(frames)
    assert np.isfinite(red).all()
    np.testing.assert_allclose(red[[0, -1], 32:68, 38:122], .5, atol=.001)
    return red[1:-1]


bpy.ops.mesh.primitive_plane_add(size=18)
sheet = bpy.context.object
sheet.data.materials.append(glass)
plane = guides('plane')
incidence = math.pi / 3
transmitted = math.asin(math.sin(incidence) / 1.333)
assert math.cos(incidence - transmitted) < .985
depth = math.sqrt(12) + 1.5 / math.cos(transmitted)
expected = .5 + .02 * np.diff(camera_x)[:3] * focal_px / depth
np.testing.assert_allclose(np.median(plane[:, 47:53, 77:83], (1, 2)), expected, atol=.003)

# Stochastic GGX half vectors must not turn a uniform plane into a lens.
bsdf.inputs['Roughness'].default_value = .125
rough = guides('rough')[:, 32:68, 38:122]
assert (rough < .49).mean() < .01, 'A flat rough pane lost its history'
sheet.hide_render = True
bsdf.inputs['Roughness'].default_value = .004

# One smooth open interface, with enough curvature to matter even on the smallest step.
mesh = bpy.data.meshes.new('Waves')
wave = bpy.data.objects.new('Waves', mesh)
scene.collection.objects.link(wave)
xs = [i / 200 for i in range(-480, 481)]
mesh.from_pydata([(x, y, .01 * math.sin(50 * x)) for x in xs for y in (-6, 6)], [],
                 [(i, i + 2, i + 3, i + 1) for i in range(0, 2 * len(xs) - 2, 2)])
mesh.update()
mesh.materials.append(glass)
for polygon in mesh.polygons:
    polygon.use_smooth = True
curved = guides('wave')[:, 32:68, 38:122]
assert ((curved < .49).mean((1, 2)) > .2).all(), 'Curved interface retained stale history'
wave.hide_render = True

# Equal normals across a material boundary do not imply a continuous optical surface.
panels = []
for side, index in ((-1, 1.333), (1, 1.65)):
    bpy.ops.mesh.primitive_plane_add(size=18, location=(side * 9, 0, 0))
    variant = glass.copy()
    variant.node_tree.nodes['Principled BSDF'].inputs['IOR'].default_value = index
    bpy.context.object.data.materials.append(variant)
    panels.append(bpy.context.object)
seam = guides('seam')[-1, 33:67]
assert (seam[:, 67:85] < .49).any(1).mean() > .95, 'History crossed a glass seam'
assert (seam[:, 92:106] > .49).all(), 'Flat region far from seam lost history'
for panel in panels:
    panel.hide_render = True

# Test the bent annulus separately from the central ray and the rasterized silhouette.
bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=.72)
bpy.context.object.data.materials.append(glass)
bpy.ops.object.shade_smooth()
y, x = np.indices((100, 160))
for location, red in zip(camera_x[1:-1], guides('sphere')):
    radius = np.hypot(x + .5 - 80 + location * focal_px / math.sqrt(12), y + .5 - 50)
    assert (red[(radius > 24) & (radius < 36)] < .001).mean() > .99
    assert (red[radius < 7] > .5).all()
print('PT_REFRACTION_HISTORY_OK', flush=True)
