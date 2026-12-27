# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify rigid and deforming object motion in a live EEVEE PT viewport.

blender --factory-startup --gpu-backend vulkan -p 90 90 960 720 \
    --python-exit-code 1 --python test_pathtracing_motion_history.py -- --output DIR

Use the raw motion guide so denoising cannot hide an incorrect vector.
"""

import argparse
import json
import os
from pathlib import Path
import re
import sys
import time
import traceback

import numpy as np


def verify(frames):
    for name in ('initial', 'stop-light', 'idle', 'stop', 'idle-light',
                 'shape-static', 'shape-still', 'curve-static', 'curve-stop'):
        assert max(map(abs, frames[name]['px'])) < .25, (name, frames[name])
    for name in ('move', 'move-again', 'back'):
        assert frames[name]['tlas'] and not frames[name]['full'], (name, frames[name])
    for name in ('stop-light', 'idle-light'):
        assert frames[name]['full'], (name, frames[name])
    for name in ('move', 'move-again', 'shape-moving', 'curve-first', 'curve-second', 'curve-third'):
        assert frames[name]['px'][0] < -2, (name, frames[name])
    for name in ('back', 'shape-reverse', 'curve-back'):
        assert frames[name]['px'][0] > 2, (name, frames[name])
    np.testing.assert_allclose(frames['move']['px'], frames['shape-moving']['px'], atol=.25)
    np.testing.assert_allclose(frames['curve-first']['px'], frames['curve-second']['px'], atol=.25)
    np.testing.assert_allclose(frames['curve-first']['px'], frames['curve-third']['px'], atol=.25)
    assert frames['curve-static']['copy_bytes'] == 0, 'Repeated static samples copied strands'
    assert frames['bundle-static']['copy_bytes'] == 0, 'Repeated static samples copied the bundle'
    assert frames['bundle-static']['capacity'] >= 512 * 3 * 16, frames['bundle-static']
    assert frames['bundle-removed']['capacity'] < frames['bundle-static']['capacity']
    np.testing.assert_allclose(frames['after-shrink']['px'], frames['curve-first']['px'], atol=.25)


def run(output, frames):
    import bpy
    import gpu
    import OpenImageIO as oiio
    from mathutils import Quaternion

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from test_pathtracing_viewport import capture

    assert gpu.platform.backend_type_get() == 'VULKAN'
    win = bpy.context.window_manager.windows[0]
    area = next(a for a in win.screen.areas if a.type == 'VIEW_3D')
    region = next(r for r in area.regions if r.type == 'WINDOW')
    space = area.spaces.active
    view = space.region_3d
    view.view_location = (0, 0, 0)
    view.view_rotation = Quaternion((1, 0, 0, 0))
    view.view_distance = 4
    view.view_perspective = 'PERSP'
    space.overlay.show_overlays = space.show_gizmo = False
    space.shading.use_scene_world_render = space.shading.use_scene_lights_render = True
    space.shading.use_compositor = 'DISABLED'
    scene = win.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'
    ee = scene.eevee
    ee.use_raytracing = ee.use_performance_profiler = True
    ee.performance_profiler_average_window = 1
    ee.ray_tracing_method = 'PATH_TRACING'
    ee.pathtracing_res_scale_mode = '100'
    ee.pathtracing_use_denoise = False
    ee.pathtracing_use_custom_samples = False
    ee.pathtracing_debug_view = 'GUIDE_MOTION'
    ee.taa_samples = 0
    bpy.ops.mesh.primitive_plane_add(size=2)
    plane = bpy.context.object
    mat = bpy.data.materials.new('Surface')
    plane.data.materials.append(mat)
    bpy.ops.object.light_add(type='SUN')
    sun = bpy.context.object.data
    sun.energy = 3
    space.shading.type = 'RENDERED'

    def settle():
        deadline = time.monotonic() + 240
        count = 0
        while count < 15:
            area.tag_redraw()
            yield .04
            report = ee.performance_profiler_viewport_report
            count = count + 1 if capture(report, 'Active')[3] else 0
            if time.monotonic() > deadline:
                raise TimeoutError(report[:500])

    def snap(name):
        bpy.context.view_layer.update()
        area.tag_redraw()
        path = output / (name + '.png')
        previous = capture(ee.performance_profiler_viewport_report, 'Active')[0]
        with bpy.context.temp_override(window=win, area=area, region=region):
            assert bpy.ops.screen.screenshot(filepath=str(path)) == {'FINISHED'}
        image = oiio.ImageInput.open(str(path))
        pixels = image.read_image(format=oiio.UINT8)
        image.close()
        y = pixels.shape[0] - (region.y + region.height // 2)
        x = region.x + region.width // 2
        rgb = pixels[y - 6:y + 6, x - 6:x + 6, :3].mean(axis=(0, 1))
        report = ee.performance_profiler_viewport_report
        (output / (name + '.txt')).write_text(report, encoding='utf8')
        seq, _, rendered, _ = capture(report, 'Active')
        assert rendered and seq == previous + 1, (name, previous, seq)
        # GUIDE_MOTION maps zero to 0.5 and +/-25 trace pixels to the endpoints.
        frames[name] = {'px': ((rgb[:2] / 255 - .5) / .02).round(3).tolist(),
                        'full': 'PT.Sync.MaterialsLights' in report,
                        'tlas': 'PT.Sync.TLAS' in report,
                        'copy_bytes': int(re.search(r'Velocity Buffers: .*?copy_bytes=(\d+)', report)[1]),
                        'capacity': int(re.search(r'Velocity Buffers: .*?geometry_capacity_bytes=(\d+)', report)[1]),
                        'seq': seq}
        print('MOTION', name, frames[name], flush=True)

    yield from settle()
    snap('initial')
    plane.location.x = .18
    snap('move')
    plane.location.x = .32
    snap('move-again')
    # A lighting edit triggers a full sync after a series of incremental refits.
    sun.energy = 4
    snap('stop-light')
    snap('idle')
    plane.location.x = .1
    snap('back')
    snap('stop')
    sun.energy = 6
    snap('idle-light')

    plane.shape_key_add(name='Basis')
    shift = plane.shape_key_add(name='Shift')
    for vertex in shift.data:
        vertex.co.x += .18
    for frame, value in ((1, 0), (2, 1)):
        shift.value = value
        shift.keyframe_insert(data_path='value', frame=frame)
    scene.frame_set(1)
    yield from settle()
    snap('shape-static')
    for frame, phase in ((2, 'moving'), (3, 'still'), (1, 'reverse')):
        scene.frame_set(frame)
        snap('shape-' + phase)

    bpy.data.objects.remove(plane, do_unlink=True)
    scene.render.hair_type = 'STRIP'
    curves = bpy.data.hair_curves.new('Fiber')
    curves.add_curves([3])
    curves.set_types(type='POLY')
    hair = bpy.data.objects.new('Fiber', curves)
    scene.collection.objects.link(hair)
    hair.data.materials.append(mat)
    for i, point in enumerate(curves.points):
        point.position = (0, i - 1, 0)
        point.radius = .22
    yield from settle()
    snap('curve-static')
    for name, dx in [('first', .05), ('second', .1), ('third', .15), ('stop', .15), ('back', 0)]:
        for point in curves.points:
            point.position.x = dx
        curves.update_tag()
        snap('curve-' + name)

    # Grow both snapshots, then let the remaining static strand reuse its positions
    # long enough to age out the old buffers. The next edit still needs valid offsets.
    bundle = bpy.data.hair_curves.new('Bundle')
    bundle.add_curves([3] * 512)
    bundle.set_types(type='POLY')
    extra = bpy.data.objects.new('Bundle', bundle)
    scene.collection.objects.link(extra)
    bundle.materials.append(mat)
    for i, point in enumerate(bundle.points):
        point.position = (1 + (i // 3) * .002, (i % 3) - 1, 0)
        point.radius = .0005
    snap('bundle-added')
    bundle.points[0].position.x += .01
    bundle.update_tag()
    snap('bundle-edited')
    snap('bundle-static')
    bpy.data.objects.remove(extra, do_unlink=True)
    snap('bundle-removing')
    with bpy.context.temp_override(window=win, area=area, region=region):
        bpy.ops.wm.redraw_timer(type='DRAW_WIN_SWAP', iterations=250)
    snap('bundle-removed')
    for point in curves.points:
        point.position.x = .05
    curves.update_tag()
    snap('after-shrink')
    verify(frames)


def main():
    import bpy

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args(sys.argv[sys.argv.index('--') + 1:])
    args.output.mkdir(parents=True, exist_ok=True)
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.context.preferences.view.show_splash = bpy.context.preferences.view.use_save_prompt = False
    frames = {}
    job = run(args.output, frames)

    def tick():
        try:
            return next(job)
        except StopIteration:
            print('PT_MOTION_HISTORY_OK', flush=True)
        except Exception:
            frames['error'] = traceback.format_exc()
            print(frames['error'], flush=True)
        (args.output / 'motion.json').write_text(json.dumps(frames, indent=2), encoding='utf8')
        if 'error' in frames:
            os._exit(1)
        bpy.ops.wm.quit_blender()

    bpy.app.timers.register(tick, first_interval=.5)


if __name__ == '__main__':
    main()
