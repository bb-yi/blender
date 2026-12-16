# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Measure an identical eight-pass chain in the baseline and processing builds."""

import json
import os
import statistics
import sys
import time
from pathlib import Path
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import attach_filter_material, refresh_tree
from material_compat_test_utils import OUT, bpy, near, scene

s, _, emission = scene()
s.eevee.taa_samples = 1
s.eevee.use_taa_reprojection = False
emission.inputs['Color'].default_value = (.125, .25, .5, 1)
mat = bpy.data.materials.new('Pass through')
mat.eevee_domain = 'FILTER'
tree = mat.node_tree
tree.nodes.clear()
inputs = tree.nodes.new('ShaderNodeFilterGraphInput')
sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
tree.links.new(inputs.outputs['Image'], sample.inputs['Image'])
output = tree.nodes.new('ShaderNodeOutputFilter')
tree.links.new(sample.outputs[0], output.inputs['Color'])
output.inputs['Alpha'].default_value = 1
graph, previous, stage = attach_filter_material(mat, scene_socket='Color Image')
for i in range(7):
    node = graph.nodes.new(previous.bl_idname)
    node.material = mat
    refresh_tree(graph)
    graph.links.new(previous.outputs[0], node.inputs['Image'])
    previous = node
graph.links.new(previous.outputs[0], stage.inputs['Image'])
gpu.init()
area = next(area for area in bpy.context.screen.areas if area.type == 'VIEW_3D')
region = next(region for region in area.regions if region.type == 'WINDOW')
space = area.spaces.active
space.shading.type = 'RENDERED'
space.overlay.show_overlays = False
space.shading.use_scene_world_render = space.shading.use_scene_lights_render = True
results = {}
for w, h in [(1920, 1080), (3840, 2160)]:
    viewport = gpu.types.GPUOffScreen(w, h, format='RGBA16F')
    try:
        times = []
        bpy.context.view_layer.update()
        depsgraph = bpy.context.evaluated_depsgraph_get()
        projection = s.camera.calc_matrix_camera(depsgraph, x=w, y=h)
        print('PROFILE_BEGIN', w, h, flush=True)
        for i in range(10):
            # Force a new sample on converged viewports, keeping the pass graph constant.
            s.camera.location.x = .01 * (i % 2)
            bpy.context.view_layer.update()
            start = time.perf_counter()
            viewport.draw_view3d(s, bpy.context.view_layer, space, region,
                                 s.camera.matrix_world.inverted(), projection,
                                 do_color_management=False, draw_background=True)
            with viewport.bind():
                pixel = gpu.state.active_framebuffer_get().read_color(w // 2, h // 2, 1, 1, 4, 0, 'FLOAT')
            elapsed = 1000 * (time.perf_counter() - start)
            if i >= 4:
                near(np.asarray(pixel).reshape(-1)[:3], [.125, .25, .5], .015)
                times.append(elapsed)
        results[f'{w}x{h}'] = {'viewport_with_readback_ms': statistics.median(times), 'samples_ms': times}
        print('PROFILE_END', w, h, results[f'{w}x{h}'], flush=True)
    finally:
        viewport.free()
    if not os.environ.get('BLENDER_FILTER_PROFILE'):
        s.render.resolution_x, s.render.resolution_y = w, h
        s.eevee.use_performance_profiler = True
        s.eevee.use_performance_profiler_gpu = True
        gpu_times = []
        for i in range(6):
            bpy.ops.render.render()
            frame, = json.loads(s.eevee.performance_profiler_latest_frame)
            if i > 0:
                gpu_times.append(frame['views'][0]['tree']['gpu_ms'])
        assert all(t is not None and t > 0 for t in gpu_times), gpu_times
        print('RENDER_GPU', w, h, gpu_times, flush=True)
        results[f'{w}x{h}']['render_gpu_ms'] = statistics.median(gpu_times)
        results[f'{w}x{h}']['render_samples_ms'] = gpu_times
        s.eevee.use_performance_profiler = False
(OUT / 'benchmark.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
print('FILTER_GRAPH_BENCHMARK_OK', flush=True)
