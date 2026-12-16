# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Measure EEVEE GPU timestamps for a single-sample Combined Image Sample warp."""

import json
import os
from pathlib import Path
import sys
import time

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_screen_displace import OUT, fixture
from test_image_sample_linear import warp


STAGES = ('Deferred', 'Deferred.ScreenMargin', 'Margin.Classify', 'Margin.Resolve', 'Margin.Shade')


def intervals(node):
    yield node['stage'], node['gpu_ms']
    for child in node['children']:
        yield from intervals(child)


def measure(scene, enabled):
    assert bpy.ops.render.render() == {'FINISHED'}
    frame, = json.loads(scene.eevee.performance_profiler_latest_frame)
    view, = frame['views']
    assert view['samples'] == 1
    times = dict(intervals(view['tree']))
    assert all((stage in times) == enabled for stage in STAGES[1:]), times
    return [times.get(stage, 0) for stage in STAGES]


def make_scene(mode, width, height):
    scene, plane, tree, source, target = fixture()
    scene.render.resolution_x, scene.render.resolution_y = width, height
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True
    sample, offset = warp(tree, source, target)
    sample.interpolation = 'LINEAR'
    if mode == 'rings':
        plane.hide_render = True
        bpy.ops.mesh.primitive_torus_add(major_radius=10, minor_radius=3, major_segments=80)
        base = bpy.context.object
        base.scale.z = .1
        base.data.materials.append(plane.active_material)
        cols, rows, dx, dy = 5, 3, 30, 28
    elif mode == 'fragments':
        base = plane
        base.scale = (.7, .45, 1)
        cols, rows, dx, dy = 32, 18, 4.9, 4.9
    elif mode == 'instances':
        base = plane
        base.scale = (2, 1.5, 1)
        cols, rows, dx, dy = 12, 7, 13, 12
    else:
        return scene, target.node
    for i in range(cols * rows):
        obj = base if i == 0 else base.copy()
        if i:
            scene.collection.objects.link(obj)
        obj.location = ((i % cols - (cols - 1) / 2) * dx, (i // cols - (rows - 1) / 2) * dy, 0)
        if mode == 'fragments':
            obj.rotation_euler.z = i * .37
            obj.location.z = (i % 5) * .1
    return scene, target.node


def benchmark():
    gpu.init()
    report = dict(backend=gpu.platform.backend_type_get(), device=gpu.platform.renderer_get(),
                  build=bpy.app.build_hash.decode(), pid=os.getpid(), stages=STAGES, results=[],
                  warmup=int(os.getenv('MARGIN_WARMUP', '5')), samples=int(os.getenv('MARGIN_SAMPLES', '30')))
    print('DEVICE', report, flush=True)
    for width in map(int, os.getenv('MARGIN_WIDTHS', '1920 2560 3840').split()):
        height = width * 9 // 16
        for mode in os.getenv('MARGIN_SCENES', 'single rings fragments instances').split():
            scene, output = make_scene(mode, width, height)
            for radius in (0, 4, 8, 16, 32):
                output.screen_margin = radius
                start = time.time()
                for _ in range(report['warmup']):
                    measure(scene, radius > 0)
                values = np.array([measure(scene, radius > 0) for _ in range(report['samples'])])
                median, p95 = np.percentile(values, (50, 95), axis=0)
                if radius == 0:
                    baseline = median[0]
                item = dict(width=width, height=height, mode=mode, radius=radius, start=start, end=time.time(),
                            delta_ms=median[0] - baseline, median_ms=median.tolist(), p95_ms=p95.tolist())
                print('RESULT', json.dumps(item), flush=True)
                item['timings_ms'] = values.tolist()
                report['results'].append(item)
                (OUT / 'benchmark.json').write_text(json.dumps(report, indent=2), encoding='utf8')
    print('SCREEN_MARGIN_BENCHMARK_OK', flush=True)


if __name__ == '__main__':
    benchmark()
