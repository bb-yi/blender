# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare Region Info against an exhaustive screen-space search with occlusion and holes."""
import os
import sys

import bpy

sys.path.insert(0, os.path.dirname(__file__))
from test_npr_graph_render import make_graph, make_pass_tree, render, scene_setup


def rectangles(obj, bounds):
    vertices, faces, depths = [], [], {}
    for x0, y0, x1, y1, z in bounds:
        i = len(vertices)
        vertices.extend((x / 32 - 1, y / 32 - 1, z)
                        for x, y in ((x0, y0), (x1, y0), (x1, y1), (x0, y1)))
        faces.append((i, i + 1, i + 2, i + 3))
        for y in range(max(0, y0), min(64, y1)):
            for x in range(max(0, x0), min(64, x1)):
                depths[x, y] = z
    obj.data.clear_geometry()
    obj.data.from_pydata(vertices, [], faces)
    obj.data.update()
    return depths


def dilate(region, depths, obstacles, radius):
    result = region.copy()
    for y in range(64):
        for x in range(64):
            if (x, y) in region:
                continue
            z = obstacles.get((x, y), -1)
            candidates = (((u-x)**2 + (v-y)**2, -depths[source], v, u, source)
                          for (u, v), source in region.items() if depths[source] >= z)
            best = min(candidates, default=None)
            if best and best[0] <= radius * radius:
                result[x, y] = best[-1]
    return result


def main():
    material = scene_setup()
    obj = bpy.context.object
    depths = rectangles(obj, [(-4, 9, 21, 12, 0), (1, 12, 4, 25, 0), (18, 12, 21, 25, 0),
                               (1, 25, 21, 27, 0), (26, 5, 29, 38, .5), (50, 61, 67, 65, 0)])
    bpy.ops.mesh.primitive_plane_add()
    obstacles = rectangles(bpy.context.object, [(8, 4, 12, 22, 1), (21, 12, 25, 27, .25)])
    region = {p: p for p, z in depths.items() if obstacles.get(p, -1) <= z}
    baseline = render()
    graph, start, end = make_graph(material)
    tree = make_pass_tree('Source UV')
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    split = tree.nodes.new('ShaderNodeSeparateXYZ')
    tree.links.new(info.outputs['Source UV'], split.inputs[0])
    node = graph.nodes.new('NPRGraphNodePass')
    node.node_tree = tree
    node.region = 'EXTENDED_ONLY'
    graph.links.new(node.outputs[0], end.inputs[0])
    previous = start
    for radius in (7, 32):
        extend = graph.nodes.new('NPRGraphNodeImageExtend')
        extend.inputs['Radius'].default_value = radius
        graph.links.new(previous.outputs[0], extend.inputs[0])
        graph.links.new(extend.outputs[0], node.inputs[0])
        previous = extend
        region = dilate(region, depths, obstacles, radius)
        for axis in (0, 1):
            tree.links.new(split.outputs[axis], tree.nodes['NPR Output'].inputs[0])
            pixels = render()
            for i, actual in enumerate(pixels):
                p = (i % 64, i // 64)
                source = region.get(p)
                expected = (source[axis] + .5) / 64 if source and p != source else baseline[i]
                assert abs(actual - expected) < .002, (radius, axis, p, source, actual, expected)
    print('NPR_GRAPH_SOURCES_OK')


if __name__ == '__main__':
    main()
