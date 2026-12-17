# SPDX-License-Identifier: GPL-2.0-or-later
"""Check both surface ownership and the allocated image size on a multi-material mesh."""
import os
import sys
import bpy

sys.path.insert(0, os.path.dirname(__file__))
from npr_capture_utils import scene_setup, render, capture_tree


def main():
    mat = scene_setup()
    bpy.context.scene.world.node_tree.nodes['Background'].inputs['Strength'].default_value = 0
    obj = bpy.context.object
    emission = next(n for n in mat.node_tree.nodes if n.bl_idname == 'ShaderNodeEmission')
    mat.node_tree.links.remove(emission.inputs[0].links[0])
    emission.inputs[0].default_value = (1, 1, 1, 1)
    other = bpy.data.materials.new('Other')
    dark = other.node_tree.nodes.new('ShaderNodeEmission')
    dark.inputs[0].default_value = (0, 0, 0, 1)
    other.node_tree.links.new(dark.outputs[0], other.node_tree.nodes['Material Output'].inputs[0])
    obj.data.materials.append(other)
    verts, faces = [], []
    for x, y, size in [(24, 24, 16), (0, 0, 4), (60, 60, 4)]:
        i = len(verts)
        verts.extend(((x+u)/32-1, (y+v)/32-1, 0) for u,v in
                     ((0,0),(size,0),(size,size),(0,size)))
        faces.append((i, i+1, i+2, i+3))
    obj.data.clear_geometry()
    obj.data.from_pydata(verts, [], faces)
    for face in obj.data.polygons:
        face.material_index = int(face.index > 0)
    obj.data.update()
    tree = capture_tree(mat)
    new, link = tree.nodes.new, tree.links.new
    sample = new('ShaderNodeNPR_ImageSample')
    link(new('ShaderNodeNPR_Input').outputs[0], sample.inputs[0])
    capture = new('ShaderNodeNPR_CaptureImage')
    link(sample.outputs[0], capture.inputs[0])
    lookup = new('ShaderNodeNPR_ImageSample')
    lookup.offset_type = 'PIXEL'
    link(capture.outputs[0], lookup.inputs[0])
    offset = new('ShaderNodeCombineXYZ')
    offset.inputs[0].default_value = 1
    link(offset.outputs[0], lookup.inputs[1])
    link(lookup.outputs[0], tree.nodes['NPR Output'].inputs[0])
    pixels = render()
    for i, value in enumerate(pixels):
        expected = int(24 <= i % 64 < 39 and 24 <= i // 64 < 40)
        assert abs(value - expected) < .002, (i, value, expected)
    print('NPR_CAPTURE_AREA_OK', flush=True)


if __name__ == '__main__':
    main()
