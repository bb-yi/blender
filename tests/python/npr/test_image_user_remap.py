from pathlib import Path
import sys

import bpy
import gpu
import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import near, scene


def test_image_user_remap():
    current_scene, material, emission = scene()
    current_scene.eevee.taa_samples = 1
    current_scene.eevee.use_taa_reprojection = False
    material.surface_render_method = 'BLENDED'

    source_color = (0.8, 0.2, 0.1)
    target_color = (0.1, 0.3, 0.7)
    source = bpy.data.images.new('Remapped image', 4, 4, float_buffer=True)
    target = bpy.data.images.new('Replacement image', 4, 4, float_buffer=True)
    for image, color in [(source, source_color), (target, target_color)]:
        image.pixels[:] = (*color, 1.0) * 16
        image.update()

    group = bpy.data.node_groups.new('Image user', 'ShaderNodeTree')
    group.interface.new_socket(name='Color', in_out='OUTPUT', socket_type='NodeSocketColor')
    output = group.nodes.new('NodeGroupOutput')
    image_node = group.nodes.new('ShaderNodeTexImage')
    image_node.image = source
    group.links.new(image_node.outputs['Color'], output.inputs['Color'])
    group_node = material.node_tree.nodes.new('ShaderNodeGroup')
    group_node.node_tree = group
    material.node_tree.links.new(group_node.outputs['Color'], emission.inputs['Color'])

    gpu.init()
    area = next(area for area in bpy.context.screen.areas if area.type == 'VIEW_3D')
    region = next(region for region in area.regions if region.type == 'WINDOW')
    space = area.spaces.active
    space.shading.type = 'RENDERED'
    space.overlay.show_overlays = False
    buffer = gpu.types.GPUOffScreen(32, 32, format='RGBA16F')

    def draw():
        bpy.context.view_layer.update()
        depsgraph = bpy.context.evaluated_depsgraph_get()
        camera = current_scene.camera
        projection = camera.calc_matrix_camera(depsgraph, x=32, y=32)
        buffer.draw_view3d(current_scene, bpy.context.view_layer, space, region,
                           camera.matrix_world.inverted(), projection, do_color_management=False)
        return np.array(buffer.texture_color.read()).reshape(32, 32, 4)[16, 16, :3]

    try:
        near(draw(), source_color, .003)
        near(draw(), source_color, .003)
        source.user_remap(target)
        assert image_node.image == target
        bpy.data.images.remove(source, do_unlink=True)
        near(draw(), target_color, .003)
        near(draw(), target_color, .003)
        bpy.data.images.remove(target, do_unlink=True)
        assert image_node.image is None
        near(draw(), (0.0, 0.0, 0.0), .003)
    finally:
        buffer.free()


test_image_user_remap()
print('IMAGE_USER_REMAP_OK', gpu.platform.backend_type_get(), flush=True)
