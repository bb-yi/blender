# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Editing a GLSL group must rebuild its bindings but preprocess its surface only once."""

from pathlib import Path
import re
import sys

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import center, glsl, near, scene, socket


def main():
    s, material, emission = scene()
    s.eevee.taa_samples = 1
    s.eevee.use_taa_reprojection = False
    s.eevee.use_performance_profiler = True
    s.eevee.performance_profiler_average_window = 1
    tree = material.node_tree
    group = bpy.data.node_groups.new('Shared color', 'ShaderNodeTree')
    group.interface.new_socket(name='Color', in_out='OUTPUT', socket_type='NodeSocketColor')
    output = group.nodes.new('NodeGroupOutput').inputs['Color']
    fn = glsl(group, 'vec3 tint(float x, sampler2D tex) { return vec3(x, texture(tex, vec2(.5)).gb); }', 'tint')
    texture = group.nodes.new('ShaderNodeImageToClosure')
    images = []
    for i, color in enumerate(((0, .25, .5), (0, .625, .25))):
        image = bpy.data.images.new('Binding %d' % i, 1, 1, float_buffer=True)
        image.colorspace_settings.name = 'Non-Color'
        image.pixels = (*color, 1.0)
        images.append(image)
    texture.image = images[0]
    group.links.new(texture.outputs['Closure'], socket(fn.inputs, 'tex'))
    value = socket(fn.inputs, 'x')
    value.default_value = .125
    group.links.new(fn.outputs[0], output)
    instance = tree.nodes.new('ShaderNodeGroup')
    instance.node_tree = group
    tree.links.new(instance.outputs['Color'], emission.inputs['Color'])

    gpu.init()
    area = next(a for a in bpy.context.screen.areas if a.type == 'VIEW_3D')
    region = next(r for r in area.regions if r.type == 'WINDOW')
    space = area.spaces.active
    space.shading.type = 'RENDERED'
    space.overlay.show_overlays = False
    buffer = gpu.types.GPUOffScreen(64, 48, format='RGBA32F')

    def check(label, expected, *, cached_pass=False):
        depsgraph = bpy.context.evaluated_depsgraph_get()
        projection = s.camera.calc_matrix_camera(depsgraph, x=64, y=48)
        buffer.draw_view3d(s, bpy.context.view_layer, space, region,
                           s.camera.matrix_world.inverted(), projection,
                           do_color_management=False, draw_background=True)
        pixels = np.array(buffer.texture_color.read()).reshape(48, 64, 4)
        near(center(pixels), expected)
        report = s.eevee.performance_profiler_viewport_report
        stats = next(line for line in report.splitlines() if 'pass_misses=' in line)
        counts = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', stats)}
        print(label, stats, flush=True)
        assert counts.get('surface_reuses', 0) > 0, (label, stats)
        if cached_pass:
            assert counts['pass_misses'] == 0, (label, stats)

    try:
        check('initial', (.125, .25, .5))
        value.default_value = .75
        check('parameter', (.75, .25, .5), cached_pass=True)
        invert = group.nodes.new('ShaderNodeInvert')
        group.links.new(fn.outputs[0], invert.inputs['Color'])
        group.links.new(invert.outputs['Color'], output)
        check('rewired', (.25, .75, .5))
        group.nodes.remove(invert)
        group.links.new(fn.outputs[0], output)
        check('restored', (.75, .25, .5), cached_pass=True)
        texture.image = images[1]
        check('rebound', (.75, .625, .25), cached_pass=True)
        fn.script.from_string('vec3 tint(float x, sampler2D tex) { return vec3(texture(tex, vec2(.5)).g, x, .25); }')
        group.update_tag()
        group.interface_update(bpy.context)
        check('source', (.625, .75, .25))
    finally:
        buffer.free()
    print('Material surface reuse passed')


if __name__ == '__main__':
    main()
