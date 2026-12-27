# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check the first viewport sample after a normal interpolation or environment change.

blender --factory-startup --gpu-backend vulkan -p 90 90 960 720 \
    --python-exit-code 1 --python test_pathtracing_shading_history.py -- \
    --output DIR --denoiser NRD_SH

Use --world for a 180-degree HDRI rotation and replacement by a mirrored image.
Use --resume with NRD_SH to change lighting while denoising is disabled.
Use --corner to edit custom normals on a reflected collection instance.
Choose their domain with --corner-domain POINT, FACE or CORNER (default).
The requested denoiser must be active. Both edits must show at least 70% of
the converged shading change on the first redraw.
"""

import argparse
import json
import os
from pathlib import Path
import sys
import time
import traceback

import numpy as np


def transition_response(before, after, first):
    # Project onto the actual change, so uncorrelated 1-spp noise is not mistaken for ghosting.
    delta = after - before
    mask = np.abs(delta.mean(axis=2)) > 14
    mask[:18, :] = mask[-18:, :] = mask[:, :18] = mask[:, -18:] = False
    if mask.sum() < 100:
        raise AssertionError('Too few pixels changed between converged shading states')
    response = float(np.sum((first[mask] - before[mask]) * delta[mask]) / np.sum(delta[mask] ** 2))
    if not 0.70 <= response <= 1.30:
        raise AssertionError(f'First redraw reproduced {response:.1%} of the shading change')
    return response


def diffuse_receiver(space, *, height=0, size=20):
    import bpy

    # The plane fills the crop. A background update alone must not satisfy the test.
    space.region_3d.view_rotation = (1, 0, 0, 0)
    bpy.ops.mesh.primitive_plane_add(size=size, location=(0, 0, height))
    material = bpy.data.materials.new('Lambert')
    bpy.context.object.data.materials.append(material)
    nodes = material.node_tree.nodes
    diffuse = nodes.new('ShaderNodeBsdfDiffuse')
    material.node_tree.links.new(diffuse.outputs[0], nodes['Material Output'].inputs['Surface'])
    return bpy.context.object


def resume_phases(win, area, region):
    import bpy

    diffuse_receiver(area.spaces.active)
    scene = win.scene
    scene.world = bpy.data.worlds.new('Uniform lighting')
    background = scene.world.node_tree.nodes['Background']
    background.inputs['Color'].default_value = (1, 1, 1, 1)
    strength = background.inputs['Strength']
    strength.default_value = .8
    ee = scene.eevee

    def phases():
        yield 'initial'
        for phase, value in [('dark', .02), ('light', .8)]:
            if ee.pathtracing_active_denoiser_backend != 'NRD':
                raise AssertionError('This test requires NRD without split passes')
            ee.pathtracing_denoiser_backend = 'NONE'
            strength.default_value = value
            bpy.context.view_layer.update()
            with bpy.context.temp_override(window=win, area=area, region=region):
                for _ in range(6):
                    area.tag_redraw()
                    bpy.ops.wm.redraw_timer(type='DRAW_WIN_SWAP', iterations=1)
            if ee.pathtracing_active_denoiser_backend != 'Off':
                raise AssertionError(f'Expected Off, got {ee.pathtracing_active_denoiser_backend}')
            # Consume the lighting edit while NRD is disabled. Only the backend changes now.
            print('PT_NRD_RESUME', phase, flush=True)
            ee.pathtracing_denoiser_backend = 'NRD_SH'
            yield phase

    return phases()


def corner_phases(scene, space, domain):
    import bpy

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from test_pathtracing_surface import plane

    scene.eevee.pathtracing_use_psr = True
    _, mirror = plane('Mirror', 0, 20)
    mirror.inputs['Metallic'].default_value = 1
    mirror.inputs['Roughness'].default_value = 0
    mirror.inputs['Base Color'].default_value = (1, 1, 1, 1)
    # The card is behind the eye. Its normals are only visible to secondary rays.
    source = diffuse_receiver(space, height=6, size=14)
    source.rotation_euler.x = np.pi
    mesh = source.data
    mesh.polygons[0].use_smooth = True
    # Exercise the evaluated prototype cache without changing the topology or positions.
    source.modifiers.new(name='Prototype', type='SMOOTH').show_viewport = False
    group = bpy.data.collections.new('Reflected collection')
    original_collection = source.users_collection[0]
    group.objects.link(source)
    original_collection.objects.unlink(source)
    holder = bpy.data.objects.new('Card instance', None)
    holder.instance_type = 'COLLECTION'
    holder.instance_collection = group
    scene.collection.objects.link(holder)
    bpy.ops.object.light_add(type='AREA', location=(5, 0, 3))
    lamp = bpy.context.object
    lamp.data.energy = 750
    lamp.data.size = 1.5
    lamp.rotation_euler = (source.location - lamp.location).to_track_quat('-Z', 'Y').to_euler()

    # normals_split_custom_set_from_vertices also creates a CORNER attribute.
    # Use the float vector attribute directly for the other two domains.
    if domain != 'CORNER':
        normals = mesh.attributes.new('custom_normal', 'FLOAT_VECTOR', domain)

    def set_normals(sign):
        normal = (sign * .8, 0, .6)
        if domain == 'CORNER':
            mesh.normals_split_custom_set([normal] * len(mesh.loops))
        else:
            normals.data.foreach_set('vector', normal * len(normals.data))
        mesh.update()
        bpy.context.view_layer.update()
        evaluated = [(inst.object.data.normals_domain, inst.object.data.corner_normals[0].vector.x)
                     for inst in bpy.context.evaluated_depsgraph_get().object_instances
                     if inst.is_instance and inst.object.original == source]
        if len(evaluated) != 1 or evaluated[0][0] != domain or sign * evaluated[0][1] < .75:
            raise AssertionError(f'Expected one instanced {domain} mesh with X={normal[0]}, got {evaluated}')
        print('PT_CUSTOM_NORMAL', sign, evaluated, flush=True)

    set_normals(1)

    def phases():
        yield 'initial'
        set_normals(-1)
        yield 'away'
        set_normals(1)
        yield 'towards'

    return phases()


def world_phases(scene, space):
    import bpy

    diffuse_receiver(space)
    scene.world = bpy.data.worlds.new('Dome')
    tree = scene.world.node_tree
    mapping = tree.nodes.new('ShaderNodeMapping')
    sky = tree.nodes.new('ShaderNodeTexEnvironment')
    tree.links.new(tree.nodes.new('ShaderNodeTexCoord').outputs['Generated'], mapping.inputs['Vector'])
    tree.links.new(mapping.outputs['Vector'], sky.inputs['Vector'])
    tree.links.new(sky.outputs['Color'], tree.nodes['Background'].inputs['Color'])
    tree.nodes['Background'].inputs['Strength'].default_value = 1
    images = []
    data = np.ones((256, 512, 4), dtype=np.float32)
    data[:128, :, :3] = .025
    for pixels in (data, data[::-1]):
        image = bpy.data.images.new('Dome', 512, 256, float_buffer=True)
        image.pixels.foreach_set(pixels.ravel())
        image.update()
        images.append(image)
    sky.image = images[0]

    def phases():
        yield 'initial'
        mapping.inputs['Rotation'].default_value[1] = np.pi
        yield 'rotate'
        sky.image = images[1]
        yield 'replace'

    return phases()


def normal_phases(scene):
    import bpy

    bpy.ops.mesh.primitive_uv_sphere_add(segments=16, ring_count=10)
    sphere = bpy.context.object
    bpy.ops.object.shade_flat()
    material = bpy.data.materials.new('Glossy')
    material.node_tree.nodes['Principled BSDF'].inputs['Roughness'].default_value = .19
    sphere.data.materials.append(material)
    light = bpy.data.lights.new('Key', 'AREA')
    light.energy = 450
    light.size = 2
    lamp = bpy.data.objects.new('Key', light)
    scene.collection.objects.link(lamp)
    lamp.location = (2, -2, 4)
    lamp.rotation_euler = (-lamp.location).to_track_quat('-Z', 'Y').to_euler()

    def phases():
        yield 'initial'
        bpy.ops.object.shade_smooth()
        yield 'smooth'
        bpy.ops.object.shade_flat()
        yield 'flat'

    return phases()


def run(args, report):
    import bpy
    import gpu
    import OpenImageIO as oiio

    if gpu.platform.backend_type_get() != 'VULKAN' or 'EEVEE_PT_NO_NRD_HISTORY' in os.environ:
        raise RuntimeError('Use Vulkan with normal temporal accumulation enabled')
    win = bpy.context.window_manager.windows[0]
    area = next(a for a in win.screen.areas if a.type == 'VIEW_3D')
    region = next(r for r in area.regions if r.type == 'WINDOW')
    space = area.spaces.active
    space.region_3d.view_location = (0, 0, 0)
    space.region_3d.view_distance = 4.4
    space.region_3d.view_perspective = 'PERSP'
    space.overlay.show_overlays = space.show_gizmo = False
    space.shading.use_scene_world_render = space.shading.use_scene_lights_render = True
    space.shading.use_compositor = 'DISABLED'
    scene = win.scene
    ee = scene.eevee
    if args.resume or args.corner:
        ee.pathtracing_res_scale_mode = '100'
        ee.pathtracing_use_sharc = False
        ee.pathtracing_use_neeat = False
        ee.pathtracing_use_caustics = False
        ee.pathtracing_use_denoise = True
    if args.resume:
        phases = resume_phases(win, area, region)
    elif args.corner:
        report['domain'] = args.corner_domain or 'CORNER'
        phases = corner_phases(scene, space, report['domain'])
    elif args.world:
        phases = world_phases(scene, space)
    else:
        phases = normal_phases(scene)

    scene.render.engine = 'BLENDER_EEVEE'
    ee.use_raytracing = ee.use_performance_profiler = True
    ee.performance_profiler_average_window = 1
    ee.ray_tracing_method = 'PATH_TRACING'
    ee.pathtracing_denoiser_backend = args.denoiser
    ee.pathtracing_use_custom_samples = False
    ee.taa_samples = 0
    expected = ('DLSS-RR',) if args.denoiser == 'DLSS_RR' else ('NRD', 'NRD (Split Passes)')
    space.shading.type = 'RENDERED'
    deadline = time.monotonic() + 240
    # The profiler can report an active path tracer before the first denoised dispatch.
    while ('Path Tracing: Active' not in ee.performance_profiler_viewport_report or
           'Pending' in ee.pathtracing_active_denoiser_backend):
        if time.monotonic() > deadline:
            raise TimeoutError(f'Path tracing did not become active ({ee.pathtracing_active_denoiser_backend})')
        area.tag_redraw()
        yield .04

    previous = None
    for phase in phases:
        bpy.context.view_layer.update()
        samples = []
        with bpy.context.temp_override(window=win, area=area, region=region):
            for draw in range(48):
                area.tag_redraw()
                if draw < 40 and (previous is None or draw > 0):
                    bpy.ops.wm.redraw_timer(type='DRAW_WIN_SWAP', iterations=1)
                    continue
                path = args.output / f'{phase}-{draw}.png'
                if bpy.ops.screen.screenshot(filepath=str(path)) != {'FINISHED'}:
                    raise RuntimeError(f'Could not capture {path}')
                backend = ee.pathtracing_active_denoiser_backend
                if backend not in expected:
                    raise AssertionError(f'Expected {expected}, got {backend}')
                if draw == 0 and 'Sample Progress: 1/' not in ee.performance_profiler_viewport_report:
                    raise AssertionError('Missed the first rendered sample after the edit')
                image = oiio.ImageInput.open(str(path))
                pixels = image.read_image(format=oiio.UINT8)
                image.close()
                y = pixels.shape[0] - (region.y + region.height // 2)
                x = region.x + region.width // 2
                samples.append(pixels[y - 192:y + 192, x - 192:x + 192, :3].copy())
        current = np.mean(samples[-8:], axis=0)
        if previous is not None:
            report[phase] = transition_response(previous, current, samples[0])
        previous = current


def main():
    import bpy

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument('--world', action='store_true')
    variant.add_argument('--resume', action='store_true')
    variant.add_argument('--corner', action='store_true')
    parser.add_argument('--corner-domain', choices=('POINT', 'FACE', 'CORNER'))
    parser.add_argument('--denoiser', choices=('NRD_SH', 'DLSS_RR'), required=True)
    args = parser.parse_args(sys.argv[sys.argv.index('--') + 1:])
    if args.resume and args.denoiser != 'NRD_SH':
        parser.error('--resume requires --denoiser NRD_SH')
    if args.corner_domain and not args.corner:
        parser.error('--corner-domain requires --corner')
    args.output.mkdir(parents=True, exist_ok=True)
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.context.preferences.view.show_splash = bpy.context.preferences.view.use_save_prompt = False
    report = {'denoiser': args.denoiser}
    job = run(args, report)

    def tick():
        try:
            return next(job)
        except StopIteration:
            print('PT_SHADING_HISTORY_OK', report, flush=True)
        except Exception:
            report['error'] = traceback.format_exc()
            print(report['error'], flush=True)
        (args.output / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf8')
        if 'error' in report:
            os._exit(1)
        bpy.ops.wm.quit_blender()

    bpy.app.timers.register(tick, first_interval=.5)


if __name__ == '__main__':
    main()
