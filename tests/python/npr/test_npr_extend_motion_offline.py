# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare moving NPR borders with real geometry, preserving raw Vector and Depth passes."""
import sys
from pathlib import Path

import bpy
import numpy as np
import OpenImageIO as oiio

sys.path.insert(0, str(Path(__file__).parent))
from npr_extend_motion_utils import build, move, rect, root, unit
from npr_capture_utils import capture_tree
from test_eevee_native_camera_fx_outputs import set_linear_location_animation


def render(scene, label, steps, samples=16):
    scene.render.use_motion_blur = bool(steps)
    layer = scene.view_layers[0]
    layer.use_pass_vector = not steps
    layer.use_pass_z = not steps
    scene.eevee.motion_blur_steps = max(1, steps)
    scene.eevee.taa_render_samples = samples
    scene.frame_set(13)
    path = root / (label + '.exr')
    scene.render.filepath = str(path)
    settings = scene.render.image_settings
    settings.media_type = 'MULTI_LAYER_IMAGE'
    settings.file_format = 'OPEN_EXR_MULTILAYER'
    settings.color_depth = '32'
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    image = oiio.ImageInput.open(str(path))
    channels = {}
    try:
        index = 0
        while image.seek_subimage(index, 0):
            pixels = image.read_image(format=oiio.FLOAT)
            for i, name in enumerate(image.spec().channelnames):
                channels[name.removeprefix('ViewLayer.')] = pixels[:, :, i]
            index += 1
    finally:
        image.close()
    settings.media_type = 'IMAGE'
    settings.file_format = 'PNG'
    bpy.data.images['Render Result'].save_render(str(root / (label + '.png')))
    rgb = np.stack([channels['Combined.' + channel] for channel in 'RGB'], axis=-1)
    assert np.isfinite(rgb).all(), label
    if not steps:
        # At x=198 the top row shows paint over the wall. External passes must still see the wall.
        z, velocity = channels['Depth.Z'], channels['Vector.X']
        assert abs(z[56, 198] - 12) < .01 and abs(z[168, 198] - 6) < .01
        assert abs(velocity[56, 198] + (20 if label.startswith('camera') else 0)) < .2
        assert abs(velocity[56, 160] + 40) < .2
    return rgb


def check_winner(scene, extension):
    # Two disjoint surfaces with overlapping bands. Only the red band moves vertically.
    # The taller blue band covers the complete probe strip when it is in front.
    extension.animation_data_clear()
    set_linear_location_animation(extension, (0, -424 / unit, 0), (0, 536 / unit, 0))
    other, mat, _, _ = rect('Competitor', 64, 132, 56, 0)
    tree = capture_tree(mat, 12)
    info = tree.nodes.new('ShaderNodeNPR_RegionInfo')
    tree.links.new(tree.nodes['Image Extend'].outputs[0], info.inputs[0])
    color = tree.nodes.new('ShaderNodeCombineColor')
    tree.links.new(info.outputs['Is Extended'], color.inputs[2])
    tree.links.new(color.outputs[0], tree.nodes['NPR Output'].inputs[0])
    for z in (-1, 1):
        factor = (6 - z) / 6
        other.location = (80 * factor / unit, 56 * factor / unit, z)
        other.scale = (32 * factor / unit, 66 * factor / unit, 1)
        rgb = render(scene, 'overlap' + str(z), 1)
        strip = rgb[96:101, 198:202, 0]
        print('OVERLAP', z, strip.mean(), flush=True)
        if z < 0:
            assert strip.mean() > .05 and rgb[56, 199, 0] > .9
        else:
            assert strip.max() < .01 and rgb[56, 199, 2] > .9


def main():
    scene, camera, extension, reference = build()
    print('BUILD', bpy.app.build_hash, flush=True)
    for case in ('object', 'camera'):
        move(case, scene, camera, extension, reference)
        for steps in (0, 1, 4, 8):
            rgb = render(scene, case + str(steps), steps, samples=16 if steps else 1)
            # Avoid the round corners of the extension and square corners of the control.
            rows = np.stack([rgb[48:64].mean(0), rgb[160:176].mean(0)])
            delta = float(np.abs(rows[0] - rows[1]).max())
            tails = rows[:, 204:231, 0].sum(axis=1)
            print('RESULT', case, steps, delta, 'tails', tails, flush=True)
            assert delta < (.002 if steps == 0 else .09), (case, steps, delta)
            if steps:
                assert min(tails) > 2, (case, tails)

    # Changing the extension's opacity must change both the composite and its motion.
    move('object', scene, camera, extension, reference)
    tree = extension.active_material.node_tree.nodes['Material Output'].nprtree
    mask = tree.nodes['Region Info']
    grow = tree.nodes['Image Extend']
    opacity = tree.nodes.new('ShaderNodeMath')
    opacity.operation = 'MAXIMUM'
    tree.links.new(mask.outputs['Is Surface'], opacity.inputs[0])
    tree.links.new(opacity.outputs[0], tree.nodes['NPR Output'].inputs['Alpha'])
    opacity.inputs[1].default_value = 0
    invisible = render(scene, 'transparent', 1)
    grow.radius = 0
    disabled = render(scene, 'disabled', 1)
    assert np.max(abs(invisible - disabled)) < .005
    grow.radius = 12
    opacity.inputs[1].default_value = .5
    partial = render(scene, 'partial', 1)
    assert 2 < partial[56, :, 0].sum() < 20
    opacity.inputs[1].default_value = 1
    check_winner(scene, extension)
    print('DONE', flush=True)


if __name__ == '__main__':
    main()
