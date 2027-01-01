# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Secondary rays use Ray Surface, while the camera evaluates the NPR Tree."""

from pathlib import Path
import tempfile

import bpy
import numpy as np


def run(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.taa_render_samples = 4
    bpy.ops.object.camera_add(location=(0, 0, 4))
    scene.camera = bpy.context.object
    bpy.ops.mesh.primitive_plane_add(size=12)
    mirror = bpy.data.materials.new('Mirror')
    bpy.context.object.data.materials.append(mirror)
    metal = mirror.node_tree.nodes['Principled BSDF']
    metal.inputs['Metallic'].default_value = 1
    metal.inputs['Roughness'].default_value = 0
    metal.inputs['Base Color'].default_value = (1, 1, 1, 1)
    bpy.ops.mesh.primitive_plane_add(size=16, location=(0, 0, 6), rotation=(np.pi, 0, 0))
    subject = bpy.context.object
    mat = bpy.data.materials.new('NPR surface')
    subject.data.materials.append(mat)
    tree = mat.node_tree
    output = tree.nodes['Material Output']
    emission = tree.nodes.new('ShaderNodeEmission')
    emission.inputs['Color'].default_value = (1, 0, 0, 1)
    tree.links.new(emission.outputs[0], output.inputs['Surface'])
    npr = bpy.data.node_groups.new('Blue for the camera', 'ShaderNodeTree')
    blue = npr.nodes.new('ShaderNodeRGB')
    blue.outputs[0].default_value = (0, 0, 1, 1)
    npr.links.new(blue.outputs[0], npr.nodes.new('ShaderNodeNPR_Output').inputs['Color'])
    output.nprtree = npr
    proxy = tree.nodes.new('ShaderNodeEmission')
    proxy.inputs['Color'].default_value = (0, 1, 0, 1)

    def check(label, dominant):
        path = directory / 'mirror.exr'
        assert bpy.ops.render.render() == {'FINISHED'}
        bpy.data.images['Render Result'].save_render(str(path), scene=scene)
        image = bpy.data.images.load(str(path), check_existing=False)
        try:
            rgb = np.array(image.pixels[:]).reshape(64, 64, 4)[24:40, 24:40, :3].mean(axis=(0, 1))
            print('PT_RAY_SURFACE', label, rgb, flush=True)
            assert rgb[dominant] > 0.5 and np.max(np.delete(rgb, dominant)) < 0.02, rgb
        finally:
            bpy.data.images.remove(image)

    check('mirror uses Surface', 0)
    assert 'Ray Surface' not in output.inputs
    ray_out = tree.nodes.new('ShaderNodeOutputRaySurface')
    link = tree.links.new(proxy.outputs[0], ray_out.inputs['Surface'])

    def toggle_ray_output(muted):
        # Exercise the node editor's M key operator, including selection and update tagging.
        area = next(a for a in bpy.context.screen.areas if a.type == 'VIEW_3D')
        try:
            area.ui_type = 'ShaderNodeTree'
            space = area.spaces.active
            space.pin = True
            space.path.start(tree)
            for node in tree.nodes:
                node.select = node == ray_out
            tree.nodes.active = ray_out
            region = next(r for r in area.regions if r.type == 'WINDOW')
            with bpy.context.temp_override(area=area, region=region):
                assert space.edit_tree == tree
                assert bpy.ops.node.mute_toggle() == {'FINISHED'}
            assert ray_out.mute == muted and not proxy.mute
            assert ray_out.inputs['Surface'].links[0] == link and not link.is_muted
        finally:
            area.type = 'VIEW_3D'

    check('mirror uses Ray Surface', 1)
    toggle_ray_output(True)
    check('muted Ray Surface Output node uses Surface', 0)
    toggle_ray_output(False)
    check('restored mirror uses Ray Surface', 1)
    subject.location.z = 2
    check('camera uses NPR Tree', 2)
    output.nprtree = None
    check('camera uses Surface', 0)
    subject.location.z = 6
    link.is_muted = True
    check('muted proxy uses Surface', 0)
    link.is_muted = False
    output.nprtree = npr
    metal.inputs['Metallic'].default_value = 0
    metal.inputs['Roughness'].default_value = 1
    subject.scale = (10, 10, 1)
    check('diffuse bounce uses Ray Surface', 1)
    # Auto treats the camera NPR tree as appearance only without a ray override.
    # Use a physical emitter to observe which surface illuminates the receiver.
    mat.pt_emission_mode = 'PHYSICAL'
    ray_out.mute = True
    check('muted diffuse bounce uses Surface', 0)
    ray_out.mute = False
    check('restored diffuse bounce uses Ray Surface', 1)
    mat.pt_emission_mode = 'AUTO'
    subject.location.z = -2
    subject.rotation_euler.x = 0
    metal.inputs['Transmission Weight'].default_value = 1
    metal.inputs['Roughness'].default_value = 0
    check('glass uses Ray Surface', 1)
    toggle_ray_output(True)
    check('muted glass uses Surface', 0)
    toggle_ray_output(False)
    check('restored glass uses Ray Surface', 1)

    # Disconnected Material Output -> Surface (no Ray Surface Output) must be pure black
    # both directly and in mirror reflection / diffuse bounce, NOT gray Principled.
    tree.nodes.remove(ray_out)
    for l in list(output.inputs['Surface'].links):
        tree.links.remove(l)
    output.nprtree = None

    def check_black(label):
        path = directory / 'black.exr'
        assert bpy.ops.render.render() == {'FINISHED'}
        bpy.data.images['Render Result'].save_render(str(path), scene=scene)
        image = bpy.data.images.load(str(path), check_existing=False)
        try:
            rgb = np.array(image.pixels[:]).reshape(64, 64, 4)[24:40, 24:40, :3].mean(axis=(0, 1))
            print('PT_UNCONNECTED_BLACK', label, rgb, flush=True)
            assert np.max(rgb) < 0.01, (label, rgb)
        finally:
            bpy.data.images.remove(image)

    subject.location.z = 2
    subject.rotation_euler.x = np.pi
    check_black('direct unconnected surface')
    bpy.ops.object.light_add(type='SUN', location=(0, 0, 8))
    sun = bpy.context.object
    sun.data.energy = 5.0
    check_black('direct unconnected surface with sun')
    subject.location.z = 6
    metal.inputs['Transmission Weight'].default_value = 0
    metal.inputs['Metallic'].default_value = 1
    metal.inputs['Roughness'].default_value = 0
    check_black('mirror reflection of unconnected surface')
    metal.inputs['Metallic'].default_value = 0
    metal.inputs['Roughness'].default_value = 1
    check_black('diffuse bounce of unconnected surface')
    bpy.data.objects.remove(sun, do_unlink=True)
    print('PT_RAY_SURFACE_OK', flush=True)


with tempfile.TemporaryDirectory() as temp:
    run(Path(temp))
