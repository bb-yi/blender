# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare EEVEE camera rays and all matrix columns with Blender's evaluated transforms."""

from pathlib import Path
import sys

import bpy
from mathutils import Vector

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import glsl, near, render, scene


scene_data, material, emission = scene()
camera = scene_data.camera
camera.location = (.7, -.5, 3)
camera.rotation_euler = (Vector((0, 0, .25)) - camera.location).to_track_quat('-Z', 'Y').to_euler()
camera.data.shift_x, camera.data.shift_y = .07, -.04
camera.data.clip_start, camera.data.clip_end = .4, 10
plane = bpy.context.object
plane.location = (.1, -.1, .25)
plane.rotation_euler.z = .3
plane.scale = (1.5, 2, .75)
target = bpy.data.objects.new('Reference', None)
scene_data.collection.objects.link(target)
target.location = (-.25, .75, .5)
target.rotation_euler = (.25, -.3, .7)
target.scale = (.5, 1.2, 1.5)

tree = material.node_tree
data = tree.nodes.new('ShaderNodeCameraData')
model = tree.nodes.new('ShaderNodeObjectTransform')
assert [output.name for output in data.outputs[:3]] == ['View Vector', 'View Z Depth', 'View Distance']
assert data.outputs['Screen UV'].bl_idname == 'NodeSocketVector2D'
assert data.outputs['Is Orthographic'].type == 'BOOLEAN'

camera_check = glsl(tree, '''
vec3 check_camera(vec3 position, vec3 ray, vec3 origin, vec2 uv, bool ortho,
                  vec3 legacy, float depth, float dist, mat4 v) {
    vec3 view_pos = (v * vec4(position, 1.0)).xyz;
    vec3 expected_ray = ortho ? -transpose(mat3(v))[2] : normalize(position - origin);
    bool valid = length((v * vec4(origin, 1.0)).xyz) < 0.0001 &&
                 distance(ray, expected_ray) < 0.0001 &&
                 distance(legacy, normalize(view_pos * vec3(1.0, 1.0, -1.0))) < 0.0001 &&
                 abs(depth + view_pos.z) < 0.0001 && abs(dist - length(view_pos)) < 0.0001;
    return vec3(uv, valid ? (ortho ? 0.75 : 0.25) : 0.0);
}''', 'check_camera')
assert camera_check.parse_status == 'READY', camera_check.error_message
tree.links.new(tree.nodes.new('ShaderNodeNewGeometry').outputs['Position'], camera_check.inputs[0])
for index, name in enumerate(('View Direction', 'Camera Position', 'Screen UV', 'Is Orthographic',
                              'View Vector', 'View Z Depth', 'View Distance', 'Camera Matrix'), 1):
    tree.links.new(data.outputs[name], camera_check.inputs[index])

# Each row encodes one matrix. The four columns on the left hold XYZ and those on the right hold W.
matrix_check = glsl(tree, '''
vec3 check_matrices(vec2 uv, mat4 v, mat4 p, mat4 vp, mat4 vi, mat4 pi, mat4 vpi, mat4 mv, mat4 mvp) {
    ivec2 tile = ivec2(uv * 8.0);
    mat4 value = v;
    if (tile.y == 1) value = p;
    if (tile.y == 2) value = vp;
    if (tile.y == 3) value = vi;
    if (tile.y == 4) value = pi;
    if (tile.y == 5) value = vpi;
    if (tile.y == 6) value = mv;
    if (tile.y == 7) value = mvp;
    vec4 column = value[tile.x % 4];
    return vec3(8.0) + (tile.x < 4 ? column.xyz : column.www);
}''', 'check_matrices')
assert matrix_check.parse_status == 'READY', matrix_check.error_message
tree.links.new(data.outputs['Screen UV'], matrix_check.inputs[0])
matrices = [data.outputs[name] for name in ('Camera Matrix', 'Projection Matrix', 'View Projection',
                                           'Inverse Camera Matrix', 'Inverse Projection Matrix',
                                           'Inverse View Projection')]
matrices += [model.outputs['Model View'], model.outputs['Model View Projection']]
for output, target_socket in zip(matrices, matrix_check.inputs[1:], strict=True):
    assert output.bl_idname == 'NodeSocketMatrix', output.name
    tree.links.new(output, target_socket)

for projection_type, reference in [('PERSP', None), ('ORTHO', target)]:
    camera.data.type = projection_type
    model.object = reference
    tree.links.new(camera_check.outputs[0], emission.inputs['Color'])
    pixels = render('camera_' + projection_type)
    height, width = pixels.shape[:2]
    for x, y in [(12, 14), (32, 24), (48, 33)]:
        near(pixels[y, x, :3], ((x + .5) / width, (y + .5) / height,
                               .75 if projection_type == 'ORTHO' else .25), .02)

    tree.links.new(matrix_check.outputs[0], emission.inputs['Color'])
    pixels = render('matrices_' + projection_type)
    depsgraph = bpy.context.evaluated_depsgraph_get()
    m = (reference or plane).evaluated_get(depsgraph).matrix_world
    v = camera.evaluated_get(depsgraph).matrix_world.inverted()
    p = camera.calc_matrix_camera(depsgraph, x=width, y=height)
    expected = [v, p, p @ v, v.inverted(), p.inverted(), (p @ v).inverted(), v @ m, p @ v @ m]
    for row, matrix in enumerate(expected):
        y = (2 * row + 1) * height // 16
        for col in range(4):
            x = (2 * col + 1) * width // 16
            actual = (*pixels[y, x, :3], pixels[y, x + width // 2, 0])
            near([component - 8 for component in actual], tuple(matrix.col[col]), .015)

print('SHADER_CAMERA_MATRICES_OK', flush=True)
