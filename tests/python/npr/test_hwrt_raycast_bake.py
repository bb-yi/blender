import bpy
import gpu

gpu.init()
scene = bpy.context.scene
scene.render.engine = 'BLENDER_EEVEE'
scene.eevee.use_raytracing = False
scene.eevee.taa_render_samples = 3
scene.render.bake.margin = 0
scene.render.bake.target = 'IMAGE_TEXTURES'
bpy.ops.object.select_all(action='SELECT')
bpy.ops.object.delete()
bpy.ops.mesh.primitive_plane_add(size=2)
receiver = bpy.context.object
material = bpy.data.materials.new('Hardware bake')
material.use_nodes = True
receiver.data.materials.append(material)
tree = material.node_tree
tree.nodes.clear()
ray = tree.nodes.new('ShaderNodeRaycast')
ray.tracing_mode = 'HARDWARE'
ray.inputs['Length'].default_value = 1
ray.sample_attribute_items.new('FLOAT', 'Weight')
direction = tree.nodes.new('ShaderNodeCombineXYZ')
direction.inputs['Z'].default_value = 1
tree.links.new(direction.outputs[0], ray.inputs['Direction'])
pack = tree.nodes.new('ShaderNodeCombineXYZ')
for index, name in enumerate(('Is Hit', 'Hit Distance', 'Weight')):
    tree.links.new(ray.outputs[name], pack.inputs[index])
emission = tree.nodes.new('ShaderNodeEmission')
tree.links.new(pack.outputs[0], emission.inputs['Color'])
output = tree.nodes.new('ShaderNodeOutputMaterial')
tree.links.new(emission.outputs[0], output.inputs['Surface'])
image = bpy.data.images.new('Baked', 32, 32, float_buffer=True)
image.colorspace_settings.name = 'Non-Color'
target = tree.nodes.new('ShaderNodeTexImage')
target.image = image
tree.nodes.active = target
bpy.ops.mesh.primitive_plane_add(size=4, location=(0, 0, 0.5))
other = bpy.context.object
other.data.attributes.new('Weight', 'FLOAT', 'POINT').data.foreach_set('value', [0.75] * 4)
other.select_set(False)
receiver.select_set(True)
bpy.context.view_layer.objects.active = receiver


def verify(label, actual, expected):
    print('BAKED', label, tuple(actual), flush=True)
    assert max(abs(value - reference) for value, reference in zip(actual, expected, strict=True)) < 0.002, label


def bake_image(label, expected):
    assert bpy.ops.object.bake(type='EMIT') == {'FINISHED'}
    for offset in (4 * (32 * 10 + 17), 4 * (32 * 21 + 11)):
        verify(label, image.pixels[offset:offset + 3], expected)


if not scene.eevee.is_hardware_raytracing_supported:
    try:
        bpy.ops.object.bake(type='EMIT')
    except RuntimeError as error:
        assert 'hardware ray queries' in str(error), error
        print('BAKE_HARDWARE_UNAVAILABLE_OK', flush=True)
    else:
        raise AssertionError('Hardware Raycast must not fall back to screen-space baking')
else:
    bake_image('hit', (1, 0.5, 0.75))
    other.location.z = 1.5
    bake_image('miss', (0, 1, 0))
    other.location.z = 0.25
    other.visible_raycast = False
    bake_image('hidden', (0, 1, 0))
    other.visible_raycast = True
    ray.only_local = True
    bake_image('local only', (0, 1, 0))
    position = tree.nodes.new('ShaderNodeCombineXYZ')
    position.inputs['Z'].default_value = 0.125
    origin_link = tree.links.new(position.outputs[0], ray.inputs['Position'])
    direction.inputs['Z'].default_value = -1
    tree.links.new(ray.outputs['Self Hit'], pack.inputs[2])
    tree.nodes.active = target
    bake_image('self hit', (1, 0.125, 1))
    tree.links.remove(origin_link)
    tree.links.new(ray.outputs['Weight'], pack.inputs[2])
    direction.inputs['Z'].default_value = 1
    ray.only_local = False
    colors = receiver.data.color_attributes.new(name='Bake', type='FLOAT_COLOR', domain='CORNER')
    receiver.data.color_attributes.active_color = colors
    scene.render.bake.target = 'VERTEX_COLORS'
    assert bpy.ops.object.bake(type='EMIT') == {'FINISHED'}
    for corner in colors.data:
        verify('corner', corner.color[:3], (1, 0.25, 0.75))
    print('BAKE_HARDWARE_OK', flush=True)
