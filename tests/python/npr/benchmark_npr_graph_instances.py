# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure submission and GPU intervals for a shared graph, thin silhouettes and extensions."""
import json
import math
import os
from pathlib import Path
import statistics
import sys

import bpy

sys.path.insert(0, str(Path(__file__).parent))
from test_npr_graph_render import make_graph, make_pass_tree, scene_setup
from test_npr_graph_profile import descendants


def main():
    material = scene_setup()
    scene = bpy.context.scene
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True
    graph, start, end = make_graph(material)
    extend = graph.nodes.new('NPRGraphNodeImageExtend')
    graph.links.new(start.outputs[0], extend.inputs[0])
    tree = make_pass_tree('Transfer')
    previous = extend
    for _ in range(2):
        node = graph.nodes.new('NPRGraphNodePass')
        node.node_tree = tree
        graph.links.new(previous.outputs[0], node.inputs[0])
        previous = node
    graph.links.new(previous.outputs[0], end.inputs[0])
    objects = [bpy.context.object]
    path = Path(os.environ['NPR_GRAPH_BENCHMARK'])
    results = []
    for count in (1, 10, 100):
        while len(objects) < count:
            obj = objects[0].copy()
            scene.collection.objects.link(obj)
            objects.append(obj)
        cols = math.ceil(math.sqrt(count))
        for i, obj in enumerate(objects):
            obj.location = ((i % cols - (cols - 1) / 2) * 1.8 / cols,
                            (i // cols - (cols - 1) / 2) * 1.06 / cols, 0)
        for shape in ('square', 'diagonal'):
            for obj in objects:
                obj.scale = (.33 / cols, (.33 if shape == 'square' else .018) / cols, 1)
                obj.rotation_euler.z = 0 if shape == 'square' else math.pi / 4
            for w, h in ((1920, 1080), (2560, 1440), (3840, 2160)):
                scene.render.resolution_x, scene.render.resolution_y = w, h
                for radius in (0, 4, 8, 16, 32):
                    extend.inputs['Radius'].default_value = radius
                    samples = []
                    for repeat in range(4):
                        assert bpy.ops.render.render() == {'FINISHED'}
                        frame, = json.loads(scene.eevee.performance_profiler_latest_frame)
                        graph_scope, = [n for n in descendants(frame['views'][0]['tree'])
                                        if n['stage'] == 'Deferred.NPRGraph']
                        assert graph_scope['gpu_calls'] and graph_scope['gpu_ms'] > 0, graph_scope
                        extracted, = [n for n in graph_scope['children'] if n['stage'] == 'NPR.Graph: Extract']
                        assert extracted['calls'] == count, (count, extracted)
                        if repeat:
                            samples.append((graph_scope['cpu_ms'], graph_scope['gpu_ms']))
                    cpu, gpu = zip(*samples)
                    results.append(dict(count=count, shape=shape, radius=radius, width=w, height=h,
                                        cpu_ms=statistics.median(cpu), gpu_ms=statistics.median(gpu),
                                        samples=samples))
                    path.write_text(json.dumps(results, indent=2), encoding='utf8')
    print('NPR_GRAPH_BENCHMARK_OK', flush=True)


if __name__ == '__main__':
    main()
