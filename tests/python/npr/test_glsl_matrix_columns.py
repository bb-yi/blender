"""Check saved matrix columns and native sockets side by side in one EEVEE material."""

from pathlib import Path
import sys

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, center, glsl, near, render


def check_columns(label):
    settings = bpy.context.scene.render.image_settings
    settings.file_format = 'OPEN_EXR'
    settings.color_depth = '32'
    tree = bpy.data.materials['GLSLMatrixBoundariesRelease'].node_tree
    legacy = next(item for item in tree.nodes if item.bl_idname == 'ShaderNodeGLSLFunction')
    assert legacy.parse_status == 'READY', legacy.error_message
    assert len(legacy.inputs) == 13 and len(legacy.outputs) == 16
    assert {link.from_socket.identifier for link in tree.links if link.from_node == legacy} == {
        'Result_c0', 'Out_out_m4_c3_w'}
    near(center(render(label)), (.2, .4, .2))
    return tree, legacy


bpy.ops.wm.open_mainfile(filepath=str(Path(__file__).parent / 'data' / 'glsl_matrix_columns.blend'))
tree, legacy = check_columns('loaded')
legacy.function_name = ''
legacy.function_name = 'matrix_boundary_probe'
tree.interface_update(bpy.context)
check_columns('refreshed')
native = tree.nodes.new('ShaderNodeGLSLFunction')
native.script = legacy.script
native.function_name = legacy.function_name
tree.interface_update(bpy.context)
assert len(native.inputs) == 3 and len(native.outputs) == 2
assert all(socket.bl_idname == 'NodeSocketMatrix' for socket in (*native.inputs, *native.outputs))
source = glsl(tree, '''mat4 matrices(out mat2 small, out mat3 medium) {
    small = mat2(0.4, 0.0, 0.0, 0.8);
    medium = mat3(2.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.2);
    return mat4(1.0);
}''', 'matrices')
for index, input_socket in enumerate(native.inputs):
    tree.links.new(source.outputs[(index + 1) % 3], input_socket)
compare = glsl(tree, '''vec3 check_columns(mat4 result, mat4 other, vec3 old_rgb, float old_w) {
    return 0.5 * (result[0].xyz * other[3].w + old_rgb * old_w);
}''', 'check_columns')
for output, input_socket in zip((*native.outputs, legacy.outputs[0], legacy.outputs[-1]),
                                compare.inputs, strict=True):
    tree.links.new(output, input_socket)
emission = next(item for item in tree.nodes if item.bl_idname == 'ShaderNodeEmission')
tree.links.new(compare.outputs[0], emission.inputs['Color'])
check_columns('mixed')
legacy.interface_mode = 'NATIVE'
check_columns('native_vectors')
path = str(OUT / 'matrix_roundtrip.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
tree, legacy = check_columns('reopened')
assert legacy.interface_mode == 'NATIVE'
print('GLSL_MATRIX_COLUMNS_OK', flush=True)
