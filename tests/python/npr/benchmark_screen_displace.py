# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Measure the actual EEVEE GPU intervals for one-sample NPR displacement renders."""

import json
import os
from pathlib import Path
import sys
import time

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_screen_displace import OUT, connect, fixture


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
    key = 'Deferred.ScreenDisplace'
    assert (key in times) == enabled, times
    result = [times['Deferred'], times.get(key, 0)]
    assert all(t is not None and t >= 0 for t in result), times
    return result


def benchmark():
    gpu.init()
    report = {'backend': gpu.platform.backend_type_get(), 'device': gpu.platform.renderer_get(),
              'pid': os.getpid(), 'warmup': 5, 'samples': 30, 'results': []}
    print('DEVICE', report, flush=True)
    for width, height in ((1920, 1080), (2560, 1440), (3840, 2160)):
        for multiple in (False, True):
            s, plane, tree, source, target = fixture()
            s.render.resolution_x, s.render.resolution_y = width, height
            s.eevee.use_performance_profiler = True
            s.eevee.use_performance_profiler_gpu = True
            if multiple:
                plane.hide_render = True
                bpy.ops.mesh.primitive_torus_add(major_radius=10, minor_radius=3, major_segments=80)
                ring = bpy.context.object
                ring.scale.z = .1
                ring.data.materials.append(plane.active_material)
                for i in range(15):
                    obj = ring if i == 0 else ring.copy()
                    if i:
                        s.collection.objects.link(obj)
                    obj.location = ((i % 5 - 2) * 30, (i // 5 - 1) * 28, 0)
            node = None
            for mode in (('off', 'rings') if multiple else ('off', 'inside', 'rectangle')):
                if mode != 'off':
                    if node is None:
                        node = connect(tree, source, target)
                        node.max_distance = 32
                    node.affect_silhouette = mode != 'inside'
                for radius in ((0,) if node is None else (0, 4, 8, 16, 32)):
                    if node:
                        node.inputs['Displacement'].default_value = (radius, 0, 0)
                    start = time.time()
                    for _ in range(report['warmup']):
                        measure(s, node is not None)
                    values = np.array([measure(s, node is not None) for _ in range(report['samples'])])
                    median, p95 = np.percentile(values, (50, 95), axis=0)
                    if mode == 'off':
                        baseline = median[0]
                    item = {'width': width, 'height': height, 'mode': mode, 'multiple': multiple,
                            'radius': radius, 'start': start, 'end': time.time(),
                            'deferred_ms': median[0], 'delta_ms': median[0] - baseline,
                            'stage_ms': median[1], 'stage_p95_ms': p95[1], 'deferred_p95_ms': p95[0]}
                    print('RESULT', json.dumps(item), flush=True)
                    item['timings_ms'] = values.tolist()
                    report['results'].append(item)
                    (OUT / 'benchmark.json').write_text(json.dumps(report, indent=2), encoding='utf8')
    print('SCREEN_DISPLACE_BENCHMARK_OK', flush=True)


if __name__ == '__main__':
    benchmark()
