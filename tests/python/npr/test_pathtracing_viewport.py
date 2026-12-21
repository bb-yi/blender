# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Measure consecutive POST_PIXEL intervals in an isolated, real Vulkan window.

blender --factory-startup --gpu-backend vulkan --python-exit-code 1 \
    --python test_pathtracing_viewport.py -- --output DIR [--blend FILE] [--camera]

Passes after all selected phases publish fresh rendered samples without pending or failed
materials, including at least 40 consecutive intervals while orbiting. No blend is saved.
"""

import argparse
import json
import math
import os
import re
import statistics
import sys
import time
import traceback
from pathlib import Path

import bpy
import gpu
from mathutils import Quaternion


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=os.getenv('BLENDER_TEST_OUTPUT_DIR'))
    parser.add_argument('--blend', type=Path, help='Default to the factory cube')
    view = parser.add_mutually_exclusive_group()
    view.add_argument('--view', type=float, nargs=8, metavar=('W', 'X', 'Y', 'Z', 'CX', 'CY', 'CZ', 'DIST'))
    view.add_argument('--camera', nargs='?', const='', help='Use active camera or a named camera')
    parser.add_argument('--pivot-distance', type=float, help='Override camera orbit depth in scene units')
    parser.add_argument('--lens', type=float, default=50.0, help='Perspective viewport lens in mm')
    parser.add_argument('--material', help='Material to edit, default to a visible editable BSDF')
    parser.add_argument('--skip-edit', action='store_true', help='Omit material lookup and editing')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--screen-first', action='store_true', help='Benchmark SCREEN and its orbit before PT')
    mode.add_argument('--screen-only', action='store_true', help='Only benchmark SCREEN, including on pre-PT builds')
    parser.add_argument('--frames', type=int, default=40, help='Number of orbit intervals (minimum 40)')
    parser.add_argument('--deadline', type=float, default=300, help='Maximum seconds per phase')
    args = parser.parse_args(sys.argv[sys.argv.index('--') + 1:] if '--' in sys.argv else [])
    if not args.output or args.frames < 40 or not 0 < args.deadline < math.inf:
        parser.error('Provide --output, --frames >= 40 and a positive finite --deadline')
    if args.view and (not all(map(math.isfinite, args.view)) or not any(args.view[:4]) or args.view[7] <= 0):
        parser.error('Expected a nonzero quaternion, finite coordinates and positive orbit distance')
    if args.pivot_distance is not None and (args.camera is None or not 0 < args.pivot_distance < math.inf):
        parser.error('--pivot-distance needs --camera and a positive finite distance')
    args.output = args.output.resolve()
    return args


def phases(args):
    if args.screen_only:
        return ['screen', 'screen-motion']
    names = ['screen-first', 'screen-motion'] if args.screen_first else []
    names.extend(['warm', 'motion', 'screen', 'pt-again'])
    if not args.skip_edit:
        names.append('edit')
    return names


def capture(text, expected):
    seq = re.search(r'^Capture Sequence: (\d+)$', text, re.M)
    state = re.search(r'^Path Tracing: (.*)$', text, re.M)
    totals = re.search(r'Total requests=(\d+) shader_queued=(\d+) optimize_queued=(\d+) '
                       r'fallbacks=(\d+) failed=(\d+)', text)
    stages = re.findall(r'^  - (MainView|Film\.Accumulate) +[\d.]+ ms .*\| calls [1-9]\d* ', text, re.M)
    drew = len(set(stages)) == 2
    preview = drew and expected == 'Active' and bool(state and state[1] == 'Compiling')
    # A legacy SCREEN build has no PT telemetry. Never accept an explicit mismatched state.
    rendered = drew and (state[1] == (expected or 'Off') if state else expected is None)
    ready = bool(rendered and totals and int(totals[1]) and not any(map(int, totals.groups()[1:])))
    return int(seq[1]) if seq else 0, preview, rendered, ready


def stats(times):
    intervals = [round((b - a) * 1000, 3) for a, b in zip(times, times[1:])]
    if not intervals:
        return {'count': 0}
    return {'count': len(intervals), 'p50_ms': statistics.median(intervals),
            'p95_ms': sorted(intervals)[math.ceil(.95 * len(intervals)) - 1],
            'max_ms': max(intervals), 'intervals_ms': intervals}


def edit_socket(objects, name):
    for ob in objects:
        for slot in ob.material_slots:
            mat = slot.material
            if not mat or (name and mat.name != name) or not mat.is_editable or not mat.node_tree:
                continue
            output = mat.node_tree.get_output_node('EEVEE')
            stack = [link.from_node for link in output.inputs['Surface'].links] if output else []
            seen = set()
            while stack:
                node = stack.pop()
                if node in seen:
                    continue
                seen.add(node)
                roughness = node.inputs.get('Roughness')
                if node.type.startswith('BSDF_') and roughness and roughness.enabled and not roughness.is_linked:
                    return mat.name, roughness
                stack.extend(link.from_node for socket in node.inputs for link in socket.links)
    raise RuntimeError('No visible editable BSDF with an unlinked Roughness input: ' + str(name))


def camera_pivot(scene, depsgraph, camera, transform, override):
    if override is not None:
        return override, 'override'
    origin = transform.translation
    axis = -transform.col[2].xyz
    data = camera.data
    # A geometric ray can hit a transparent foreground card before the actual subject.
    # Prefer the authored focus plane when enabled, including animated focus targets.
    dof = data.dof
    if dof.use_dof:
        target = dof.focus_object
        distance = dof.focus_distance
        if target:
            position = target.matrix_world.translation
            if dof.focus_subtarget and target.pose:
                bone = target.pose.bones.get(dof.focus_subtarget)
                if bone:
                    position = target.matrix_world @ bone.matrix.translation
            distance = axis.dot(position - origin)
        if data.clip_start <= distance <= data.clip_end:
            return distance, 'focus'
    hit, location, _, _, obj, _ = scene.ray_cast(
        depsgraph, origin + axis * data.clip_start, axis, distance=data.clip_end - data.clip_start)
    if not hit:
        raise RuntimeError('Camera center misses the scene. Specify --pivot-distance for this shot.')
    return axis.dot(location - origin), obj.name


def run(args, report):
    gpu.init()
    report.update(backend=gpu.platform.backend_type_get(), renderer=gpu.platform.renderer_get())
    if not args.screen_only and report['backend'] != 'VULKAN':
        raise RuntimeError('Path tracing requires Vulkan')
    win = bpy.context.window_manager.windows[0]
    area = next(a for a in win.screen.areas if a.type == 'VIEW_3D')
    region = next(r for r in area.regions if r.type == 'WINDOW')
    space = area.spaces.active
    view = space.region_3d
    scene = win.scene
    scene.render.engine = 'BLENDER_EEVEE'
    ee = scene.eevee
    ee.use_raytracing = ee.use_performance_profiler = True
    ee.performance_profiler_average_window = 1
    ee.use_performance_profiler_gpu = ee.use_performance_profiler_pause = False
    ee.taa_samples = 0  # A converged static frame would only redisplay the cached film.
    space.overlay.show_overlays = space.show_gizmo = False
    space.shading.use_scene_world_render = space.shading.use_scene_lights_render = True
    space.shading.use_compositor = 'DISABLED'
    space.lens = args.lens
    view.view_perspective = 'PERSP'
    camera = None
    if args.view:
        view.view_rotation = Quaternion(args.view[:4]).normalized()
        view.view_location, view.view_distance = args.view[4:7], args.view[7]
    if args.camera is not None:
        camera = scene.objects.get(args.camera) if args.camera else scene.camera
        if not camera or camera.type != 'CAMERA':
            raise RuntimeError(f'Invalid camera: {args.camera or "<active>"}')
        scene.camera = space.camera = camera
        view.view_perspective = 'CAMERA'
    names = phases(args)
    if 'edit' in names:
        with bpy.context.temp_override(window=win, area=area, region=region):
            material, socket = edit_socket(bpy.context.visible_objects, args.material)
        report.update(material=material, socket=socket.path_from_id())
    report.update(blend=bpy.data.filepath, scene=scene.name, frame=scene.frame_current,
                  size=[region.width, region.height], camera=camera.name if camera else None)
    rotation = None if camera else view.view_rotation.copy()
    projection = 'PERSP'
    stamps = []

    def on_draw():
        if bpy.context.area == area and bpy.context.region == region:
            stamps.append(time.perf_counter())

    handler = bpy.types.SpaceView3D.draw_handler_add(on_draw, (), 'WINDOW', 'POST_PIXEL')
    try:
        for phase in names:
            print('START', phase, flush=True)
            moving = phase.endswith('motion')
            screen = phase.startswith('screen')
            expected = None if args.screen_only else ('Off' if screen else 'Active')
            previous = capture(ee.performance_profiler_viewport_report, expected)[0]
            stamps.clear()
            steady = []
            stalls = []
            count = 0
            result = report['phases'][phase] = {'sequence_before': previous, 'preview_ms': None}
            start = time.perf_counter()
            if moving:
                if rotation is None:
                    # Capture the evaluated pose once. Camera mode leaves the previous orbit
                    # pivot in place, and the viewport quaternion can still describe that view.
                    depsgraph = bpy.context.evaluated_depsgraph_get()
                    evaluated = camera.evaluated_get(depsgraph)
                    projection = evaluated.data.type
                    transform = evaluated.matrix_world.normalized()
                    if projection not in {'PERSP', 'ORTHO'} or not transform.determinant() > 0:
                        raise RuntimeError(f'Unsupported camera projection or transform: {camera.name}')
                    rotation = transform.to_quaternion()
                    # Match the displayed span using Blender's 36 mm viewport sensor and 2x zoom.
                    scale = min(view.window_matrix[0][0], view.window_matrix[1][1])
                    if not 0 < scale < math.inf:
                        raise RuntimeError(f'Invalid camera projection: {camera.name}')
                    pivot, source = camera_pivot(scene, depsgraph, evaluated, transform, args.pivot_distance)
                    report.update(pivot_distance=pivot, pivot_source=source)
                    if projection == 'ORTHO':
                        # Ortho zoom uses view_distance but the pivot must still lie on the subject.
                        view.view_distance = space.lens / (36 * scale)
                    else:
                        space.lens = 36 * scale
                        view.view_distance = pivot
                    view.view_location = transform.translation - transform.col[2].xyz * pivot
                view.view_perspective = projection
                report.update(rotation=list(rotation), center=list(view.view_location),
                              distance=view.view_distance, lens=space.lens, projection=projection)
            elif phase == 'edit':
                old = socket.default_value
                socket.default_value = old + (.01 if old < .5 else -.01)
                result['edit'] = [old, socket.default_value]
                if old == socket.default_value:
                    raise RuntimeError('Scalar edit did not change the socket')
            else:
                if camera:
                    view.view_perspective = 'CAMERA'
                else:
                    view.view_rotation = rotation
                ee.ray_tracing_method = 'SCREEN' if screen else 'PATH_TRACING'
                space.shading.type = 'RENDERED'

            while len(steady) <= (args.frames if moving else 8):
                if moving:
                    view.view_rotation = Quaternion((0, 0, 1), .004 * (len(steady) + 1)) @ rotation
                area.tag_redraw()
                while count == len(stamps) and time.perf_counter() - start < args.deadline:
                    yield .001
                text = ee.performance_profiler_viewport_report
                if time.perf_counter() - start >= args.deadline:
                    result.update(all_draws=stats(stamps), steady=stats(steady))
                    (args.output / (phase + '.txt')).write_text(text, encoding='utf8')
                    raise TimeoutError(f'{phase} did not complete within {args.deadline}s')
                seq, preview, rendered, ready = capture(text, expected)
                elapsed = round((stamps[-1] - start) * 1000, 3)
                # Keep the slow captures in memory until timing has stopped. The ready
                # frame alone misses stalls in sync, texture uploads and pipeline creation.
                if seq > previous and len(stamps) == count + 1:
                    duration = round((stamps[-1] - (stamps[-2] if count else start)) * 1000, 3)
                    if duration >= 100:
                        stalls.append((duration, seq, text))
                        stalls = sorted(stalls, reverse=True)[:5]
                if seq > previous and preview and result['preview_ms'] is None:
                    result['preview_ms'] = elapsed
                if seq > previous and rendered:
                    result.setdefault('first_render_ms', elapsed)
                if not ready or seq <= previous or len(stamps) != count + 1:
                    steady.clear()
                if ready and seq > previous:
                    if not steady:
                        result.update(ready_ms=elapsed, first_sequence=seq)
                    steady.append(stamps[-1])
                previous = max(previous, seq)
                count = len(stamps)

            result.update(first_post_pixel_ms=round((stamps[0] - start) * 1000, 3),
                          last_sequence=previous, all_draws=stats(stamps), steady=stats(steady))
            result['stalls'] = []
            for duration, seq, snapshot in stalls:
                name = f'{phase}-stall-{seq}.txt'
                (args.output / name).write_text(snapshot, encoding='utf8')
                result['stalls'].append({'ms': duration, 'sequence': seq, 'report': name})
            (args.output / (phase + '.txt')).write_text(text, encoding='utf8')
            with bpy.context.temp_override(window=win, area=area, region=region):
                path = args.output / (phase + '.png')
                if bpy.ops.screen.screenshot_area(filepath=str(path)) != {'FINISHED'}:
                    raise RuntimeError(f'Failed to capture {path}')
            print('RESULT', phase, result['ready_ms'], result['steady']['p50_ms'],
                  result['steady']['p95_ms'], result['all_draws']['max_ms'], flush=True)
    finally:
        bpy.types.SpaceView3D.draw_handler_remove(handler, 'WINDOW')


def main():
    args = arguments()
    args.output.mkdir(parents=True, exist_ok=True)
    report = {'passed': False, 'phases': {}}
    if args.blend:
        path = args.blend.resolve(strict=True)
        if bpy.ops.wm.open_mainfile(filepath=str(path), load_ui=False, use_scripts=False) != {'FINISHED'}:
            raise RuntimeError(f'Failed to load {path}')
    else:
        bpy.ops.wm.read_factory_settings(use_empty=False)
    bpy.context.preferences.view.show_splash = False
    bpy.context.preferences.view.use_save_prompt = False
    job = run(args, report)

    def tick():
        try:
            return next(job)
        except StopIteration:
            report['passed'] = True
        except Exception:
            report['error'] = traceback.format_exc()
            print(report['error'], flush=True)
        (args.output / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf8')
        if not report['passed']:
            os._exit(1)
        print('PT_VIEWPORT_OK', flush=True)
        bpy.ops.wm.quit_blender()

    bpy.app.timers.register(tick, first_interval=.3)


if __name__ == '__main__':
    main()
