# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify that the rendered viewport updates an existing receiver as projectors change."""

import os
from pathlib import Path
import tempfile
import time
import traceback

import bpy
import gpu


def run():
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.eevee.taa_samples = 1
    scene.eevee.use_taa_reprojection = False
    scene.view_settings.view_transform = 'Standard'
    scene.world = None
    for obj in list(scene.objects):
        bpy.data.objects.remove(obj, do_unlink=True)
    bpy.ops.object.camera_add(location=(0, 0, 5))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 4
    bpy.ops.object.light_add(type='SUN', location=(0, 0, 3))
    bpy.context.object.data.energy = 3
    bpy.ops.mesh.primitive_plane_add(size=6)
    ground = bpy.context.object
    base = bpy.data.materials.new('Blue')
    base.node_tree.nodes['Principled BSDF'].inputs['Base Color'].default_value = (0, 0, 1, 1)
    base.node_tree.nodes['Principled BSDF'].inputs['Specular IOR Level'].default_value = 0
    ground.data.materials.append(base)
    area = next(a for a in bpy.context.screen.areas if a.type == 'VIEW_3D')
    region = next(r for r in area.regions if r.type == 'WINDOW')
    space = area.spaces.active
    space.overlay.show_overlays = False
    space.show_gizmo = False
    space.region_3d.view_perspective = 'CAMERA'
    space.shading.type = 'RENDERED'

    def expect(label, channel, timeout=35):
        deadline = time.monotonic() + timeout
        with tempfile.TemporaryDirectory() as folder:
            path = str(Path(folder) / (label + '.png'))
            while time.monotonic() < deadline:
                area.tag_redraw()
                yield 0.25
                with bpy.context.temp_override(area=area, region=region):
                    assert bpy.ops.screen.screenshot_area(filepath=path) == {'FINISHED'}
                image = bpy.data.images.load(path, check_existing=False)
                try:
                    w, h = image.size
                    offset = (w * (h // 2) + w // 2) * 4
                    rgb = tuple(image.pixels[offset:offset + 3])
                finally:
                    bpy.data.images.remove(image)
                if rgb[channel] > 0.4 and sum(rgb) - rgb[channel] < 0.35:
                    print(label, rgb, flush=True)
                    return
        raise AssertionError((label, rgb))

    # A fresh OpenGL shader cache can take longer than subsequent edits.
    yield from expect('receiver', 2, timeout=180)
    bpy.ops.object.empty_add(type='DECAL')
    decal = bpy.context.object
    decal.decal_size = (2, 2, 0.25)
    decal.decal_material = bpy.data.materials.new('Paint')
    paint = decal.active_material.node_tree.nodes['Principled BSDF']
    paint.inputs['Specular IOR Level'].default_value = 0
    color = paint.inputs['Base Color']
    color.default_value = (1, 0, 0, 1)
    yield from expect('add', 0)
    # Turn only the red component of the lit decal into green. A stale red frame or
    # the undecorated blue receiver cannot satisfy this check.
    tree = bpy.data.node_groups.new('Grade receiver', 'ShaderNodeTree')
    source = tree.nodes.new('ShaderNodeNPR_Input')
    sample = tree.nodes.new('ShaderNodeNPR_ImageSample')
    split = tree.nodes.new('ShaderNodeSeparateXYZ')
    combine = tree.nodes.new('ShaderNodeCombineXYZ')
    output = tree.nodes.new('ShaderNodeNPR_Output')
    tree.links.new(source.outputs['Combined Color'], sample.inputs['Image'])
    tree.links.new(sample.outputs['Color'], split.inputs[0])
    tree.links.new(split.outputs['X'], combine.inputs['Y'])
    tree.links.new(combine.outputs[0], output.inputs['Color'])
    surface = base.node_tree.nodes['Material Output']
    surface.nprtree = tree
    yield from expect('NPR grades decal', 1)
    surface.nprtree = None
    yield from expect('detach NPR', 0)
    receivers = bpy.data.collections.new('Linked receivers')
    receivers.objects.link(ground)
    decal.light_linking.receiver_collection = receivers
    receivers.collection_objects[0].light_linking.link_state = 'EXCLUDE'
    yield from expect('projected exclude', 2)
    receivers.collection_objects[0].light_linking.link_state = 'INCLUDE'
    yield from expect('projected include', 0)
    # Cross the single-target/table boundary and edit an existing row in place.
    other = ground.copy()
    scene.collection.objects.link(other)
    other.location.x = 10
    receivers.objects.link(other)
    receivers.collection_objects[0].light_linking.link_state = 'EXCLUDE'
    yield from expect('projected excluded with another target', 2)
    receivers.collection_objects[1].light_linking.link_state = 'EXCLUDE'
    yield from expect('two exclusions', 2)
    receivers.collection_objects[0].light_linking.link_state = 'INCLUDE'
    yield from expect('single include after exclusions', 0)
    receivers.collection_objects[1].light_linking.link_state = 'INCLUDE'
    yield from expect('two inclusions', 0)
    third = ground.copy()
    scene.collection.objects.link(third)
    third.location.x = 20
    receivers.objects.link(third)
    receivers.collection_objects[0].light_linking.link_state = 'EXCLUDE'
    yield from expect('table edit without resize', 2)
    receivers.collection_objects[0].light_linking.link_state = 'INCLUDE'
    yield from expect('restore table bit', 0)
    receivers.objects.unlink(third)
    receivers.objects.unlink(other)
    decal.location.x = 2
    yield from expect('move', 2)
    decal.location.x = 0
    yield from expect('restore', 0)
    color.default_value = (0, 1, 0, 1)
    yield from expect('edit', 1)
    decal.decal_override_diffuse = True
    decal.decal_settings.write_diffuse = False
    yield from expect('disable', 2)
    decal.decal_settings.write_diffuse = True
    yield from expect('enable', 1)
    decal.decal_mode = 'MESH'
    decal.decal_mesh_projection = 'SCREEN'
    yield from expect('no mesh source', 2)
    mesh = bpy.data.meshes.new('Triangle')
    mesh.from_pydata([(-1, -1, 0), (1, -1, 0), (0, 1, 0)], [], [(0, 1, 2)])
    source = bpy.data.objects.new('Source', mesh)
    scene.collection.objects.link(source)
    source.hide_viewport = True
    decal.decal_source = source
    yield from expect('hidden mesh source', 1)
    receivers.collection_objects[0].light_linking.link_state = 'EXCLUDE'
    yield from expect('mesh exclude', 2)
    decal.light_linking.receiver_collection = None
    yield from expect('mesh unlink', 1)
    source.location.x = 2
    decal.decal_space = 'WORLD'
    yield from expect('follow source', 2)
    source.location.x = 0
    yield from expect('source transform changed', 1)
    source.location.z = 0.5
    yield from expect('reject distant surface', 2)
    decal.decal_max_distance = 0.6
    yield from expect('increase receiver distance', 1)
    decal.decal_mesh_projection = 'ORTHOGRAPHIC'
    decal.decal_depth_front = 0.25
    yield from expect('orthographic depth limit', 2)
    decal.decal_depth_front = 0.6
    yield from expect('orthographic projection', 1)
    source.location.z = -0.2
    yield from expect('reverse depth on hidden source', 1)
    decal.decal_mesh_projection = 'SCREEN'
    yield from expect('screen occluded', 2)
    source.location.z = 0
    decal.location.x = 2
    yield from expect('ignore empty transform', 1)
    decal.decal_space = 'OBJECT'
    yield from expect('use empty transform', 2)
    decal.location.x = 0
    yield from expect('restore empty transform', 1)
    for vertex in mesh.vertices:
        vertex.co.x += 2
    mesh.update()
    yield from expect('source geometry changed', 2)
    decal.decal_mode = 'PROJECT'
    yield from expect('project again', 1)
    bpy.data.objects.remove(decal, do_unlink=True)
    yield from expect('remove', 2)


def tick():
    try:
        return next(job)
    except StopIteration:
        print('DECAL_VIEWPORT_PASS', gpu.platform.backend_type_get(), flush=True)
        bpy.ops.wm.quit_blender()
    except Exception:
        traceback.print_exc()
        os._exit(1)


bpy.context.preferences.view.show_splash = False
bpy.context.preferences.view.use_save_prompt = False
job = run()
bpy.app.timers.register(tick, first_interval=0.35)
