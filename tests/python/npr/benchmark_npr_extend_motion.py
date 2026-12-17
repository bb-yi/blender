# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure GPU intervals with a moving 20%-wide object and 40 px/frame displacement.

Use BLENDER_NPR_GRAPH_STATS=1 to report current and previous cropped guide allocation sizes.
The 0 px control disables extension processing as well as its motion mapping.
"""
import json
import statistics
import sys
from pathlib import Path

import bpy

sys.path.insert(0, str(Path(__file__).parent))
from npr_extend_motion_utils import build, move, root


def profile(scene):
    assert bpy.ops.render.render() == {'FINISHED'}
    frame, = json.loads(scene.eevee.performance_profiler_latest_frame)
    nodes = [frame['views'][0]['tree']]
    timings = {}
    while nodes:
        node = nodes.pop()
        nodes.extend(node['children'])
        if node['stage'] in {'Final Render', 'Deferred.NPRGraph', 'MotionBlur', 'Film.Accumulate'}:
            if node['gpu_ms'] is not None:
                timings[node['stage']] = node['gpu_ms']
    assert timings['Deferred.NPRGraph'] > 0
    if scene.render.use_motion_blur:
        assert timings['MotionBlur'] > 0
    return timings


def main():
    scene, camera, obj, reference = build()
    reference.hide_render = True
    obj.location.y = 0
    scene.eevee.taa_render_samples = 1
    scene.eevee.motion_blur_steps = 1
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True
    grow = obj.active_material.node_tree.nodes['Material Output'].nprtree.nodes['Image Extend']
    results = {}
    for width, height in ((1920, 1080), (3840, 2160)):
        scene.render.resolution_x = width
        scene.render.resolution_y = height
        for case in ('object', 'camera'):
            move(case, scene, camera, obj, reference, speed=40*320/width)
            scene.render.use_motion_blur = True
            samples = {0: [], 12: []}
            for j in range(12):
                for radius in ((0, 12) if j % 2 == 0 else (12, 0)):
                    grow.radius = radius
                    timings = profile(scene)
                    if j >= 2:
                        samples[radius].append(timings)
            for radius, entries in samples.items():
                name = f'{width}-{case}-{radius}px'
                medians = {k: statistics.median(item[k] for item in entries) for k in entries[0]}
                results[name] = {'median_ms': medians, 'samples_ms': entries}
                print('NPR_MOTION_BENCH', name, medians, flush=True)
        scene.render.use_motion_blur = False
        grow.radius = 12
        profile(scene)
    (root / 'times.json').write_text(json.dumps(results, indent=2))
    print('DONE', flush=True)


if __name__ == '__main__':
    main()
