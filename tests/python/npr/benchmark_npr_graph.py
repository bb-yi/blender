# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure EEVEE GPU intervals for local NPR chains, without EXR readback in the interval."""
import json
import os
from pathlib import Path
import statistics
import sys

import bpy

sys.path.insert(0, str(Path(__file__).parent))
from test_npr_graph_render import kernel, make_graph, make_pass_tree, scene_setup
from test_npr_graph_profile import profile


def main():
    material = scene_setup()
    scene = bpy.context.scene
    scene.eevee.use_performance_profiler = True
    scene.eevee.use_performance_profiler_gpu = True
    graph, start, end = make_graph(material)
    results = []
    path = Path(os.environ['NPR_GRAPH_BENCHMARK'])
    for tree in (make_pass_tree('Transfer'), kernel()):
        previous = start
        for i in range(1, 33):
            node = graph.nodes.new('NPRGraphNodePass')
            node.node_tree = tree
            node.inputs['Offset'].default_value = (1, 0, 0) if i % 2 else (0, 1, 0)
            graph.links.new(previous.outputs[0], node.inputs[0])
            previous = node
            if i not in (1, 2, 4, 8, 16, 32):
                continue
            graph.links.new(previous.outputs[0], end.inputs[0])
            for w, h in ((1920, 1080), (2560, 1440), (3840, 2160)):
                scene.render.resolution_x = w
                scene.render.resolution_y = h
                samples = []
                for _ in range(4):
                    assert bpy.ops.render.render() == {'FINISHED'}
                    samples.append(profile('Deferred.NPRGraph'))
                if i == 1 and w == 1920 and statistics.median(samples[1:]) > 50:
                    raise AssertionError(('Check indirect draw overdraw', samples))
                results.append(dict(tree=tree.name, passes=i, width=w, height=h,
                                    gpu_ms=samples[1:], median_ms=statistics.median(samples[1:])))
                path.write_text(json.dumps(results, indent=2), encoding='utf8')
    print('NPR_GRAPH_BENCHMARK_OK', flush=True)


if __name__ == '__main__':
    main()
