# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check a narrow HDR environment shadow in Combined and the Film Shadow pass."""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import show_shadow_pass

SIZE = 192
WIDTH, HEIGHT = 1024, 512
SKY, PEAK, ALBEDO = 0.05, 8192.0, 0.7


def plane(name, location, scale, albedo):
    bpy.ops.mesh.primitive_plane_add(size=1, location=location)
    obj = bpy.context.object
    obj.scale = (*scale, 1)
    material = bpy.data.materials.new(name)
    obj.data.materials.append(material)
    tree = material.node_tree
    diffuse = tree.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (albedo, albedo, albedo, 1)
    tree.links.new(diffuse.outputs[0], tree.nodes['Material Output'].inputs['Surface'])
    return obj


def environment(seam, peak=PEAK):
    # The two peaks differ by half a turn. At 45 degrees elevation they point
    # along (+X, 0, +Z) and (-X, 0, +Z). The latter spans both ends of U.
    pixels = np.full((HEIGHT, WIDTH, 4), SKY, dtype=np.float32)
    pixels[..., 3] = 1
    x = 0 if seam else WIDTH // 2
    y = HEIGHT * 3 // 4
    pixels[y - 2:y + 2, (x + np.arange(-2, 2)) % WIDTH, :3] = peak
    image = bpy.data.images.new('Sky seam' if seam else 'Sky center', WIDTH, HEIGHT, float_buffer=True)
    image.pixels.foreach_set(pixels.ravel())
    image.update()
    return image


def profile(scene, path):
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=True) == {'FINISHED'}
    image = bpy.data.images.load(str(path), check_existing=False)
    try:
        pixels = np.asarray(image.pixels[:], dtype=np.float32).reshape(SIZE, SIZE, 4)
        assert np.isfinite(pixels).all(), path
        row = pixels[64:128, 76:116, :3].mean(axis=(0, 2))
    finally:
        bpy.data.images.remove(image)
    lit = (row[:5].mean() + row[-5:].mean()) * 0.5
    shadow = 1 - row / max(lit, 1e-6)
    core = shadow[19:21].mean()
    # Average the two-pixel steps across the known edges at +/-3 pixels.
    # A wider penumbra can conserve the integral while losing both edges.
    edge = (shadow[17:19].mean() - shadow[15:17].mean() +
            shadow[21:23].mean() - shadow[23:25].mean()) * 0.5
    print('PT_WORLD_SHADOW', path.stem, 'lit', lit, 'core', core, 'edge', edge,
          'integral', shadow[8:32].sum(), flush=True)
    return np.array([lit, core, edge], dtype=np.float64)


def check(directory):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_EEVEE'
    scene.render.resolution_x = scene.render.resolution_y = SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.render.image_settings.color_depth = '32'
    scene.view_settings.view_transform = 'Raw'
    scene.view_settings.look = 'None'
    scene.world = bpy.data.worlds.new('Environment only')
    tree = scene.world.node_tree
    env = tree.nodes.new('ShaderNodeTexEnvironment')
    env.interpolation = 'Linear'
    tree.links.new(env.outputs['Color'], tree.nodes['Background'].inputs['Color'])
    tree.nodes['Background'].inputs['Strength'].default_value = 1
    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.pathtracing_preset = 'CUSTOM'
    eevee.pathtracing_use_custom_samples = True
    eevee.pathtracing_render_samples = eevee.taa_render_samples = 32
    eevee.pathtracing_samples_per_pixel = 1
    eevee.pathtracing_denoiser_backend = 'NRD_SH'
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_restir_gi = False
    eevee.pathtracing_use_psr = False
    eevee.pathtracing_use_caustics = False
    bpy.ops.object.camera_add(location=(0, 0, 3))
    scene.camera = bpy.context.object
    scene.camera.data.type = 'ORTHO'
    scene.camera.data.ortho_scale = 3
    plane('Receiver', (0, 0, 0), (5, 5), ALBEDO)
    # The overhead camera sees the black blocker 32 pixels to either side of
    # the centered six-pixel projection, outside the entire measurement window.
    blocker = plane('Blocker', (0.5, 0, 0.5), (6 * 3 / SIZE, 1.5), 0)
    # Lambertian radiance at 45 degrees is approximately pi * L / (W * H) per texel.
    expected = ALBEDO * (SKY + 16 * (PEAK - SKY) * np.pi / (WIDTH * HEIGHT))
    failures = []

    def compare(tag, raw, filtered, intensity=1.0):
        light, contrast, sharpness = filtered / raw
        light /= intensity
        print('PT_WORLD_SHADOW_RATIO', tag, 'lit', light, 'core', contrast, 'edge', sharpness, flush=True)
        if abs(light - 1) > 0.08 or abs(contrast - 1) > 0.10 or abs(sharpness - 1) > 0.15:
            failures.append((tag, 'NRD vs raw', light, contrast, sharpness))

    for seam in (False, True):
        env.image = environment(seam)
        blocker.location.x = -0.5 if seam else 0.5
        for scale in ('100', '67'):
            eevee.pathtracing_res_scale_mode = scale
            tag = f'world-shadow-{"seam" if seam else "center"}-{scale}'
            rows = []
            for backend in ('Off', 'NRD'):
                eevee.pathtracing_use_denoise = backend == 'NRD'
                rows.append(profile(scene, directory / f'{tag}-{backend}.exr'))
                assert eevee.pathtracing_active_denoiser_backend == backend, tag
                assert eevee.pathtracing_active_res_scale == scale + '%', tag
            raw, filtered = rows
            if abs(raw[0] / expected - 1) > 0.15 or raw[1] < 0.8 or raw[2] < 0.4:
                failures.append((tag, 'invalid raw shadow or irradiance', raw.tolist(), expected))
                continue
            compare(tag, raw, filtered)

    # Keep the seam fixture at 67%. Requesting a Film pass changes the reconstruction
    # path, but must not soften the shadow in the single-layer Combined output.
    layer = scene.view_layers[0]
    for label, shadow, diffuse, direct, intensity, spp in (
            ('shadow-pass', True, False, True, 1, 1),
            ('diffuse-pass', False, True, True, 1, 1),
            ('indirect-only', False, False, False, 1, 1),
            ('scaled', False, False, True, 0.25, 1),
            ('split-scaled', True, True, False, 0.25, 4),
            ('multi', False, False, True, 1, 4)):
        layer.use_pass_shadow = shadow
        layer.use_pass_diffuse_direct = diffuse
        # Environment diffuse belongs to indirect light even when sampled explicitly.
        eevee.pathtracing_use_direct = direct
        eevee.indirect_light_intensity = intensity
        eevee.pathtracing_samples_per_pixel = spp
        filtered = profile(scene, directory / f'{tag}-{label}.exr')
        backend = eevee.pathtracing_active_denoiser_backend
        assert backend == ('NRD (Split Passes)' if shadow or diffuse else 'NRD'), (label, backend)
        assert eevee.pathtracing_active_res_scale == '67%', label
        compare(label, raw, filtered, intensity)

    # Removing the peak must remove its contribution and its narrow shadow together.
    eevee.pathtracing_samples_per_pixel = 1
    sun_image = env.image
    env.image = environment(True, peak=SKY)
    lit, core, edge = profile(scene, directory / 'uniform.exr')
    if abs(lit / (ALBEDO * SKY) - 1) > 0.15 or abs(core) > 0.15 or abs(edge) > 0.1:
        failures.append(('uniform', lit, core, edge))
    env.image = sun_image
    compare('restored', raw, profile(scene, directory / 'restored.exr'))

    # A correct Combined frame can still have a white visibility pass. Read the actual
    # layer through the NPR filter graph for both the original and split estimators.
    show_shadow_pass(scene)
    visibility = []
    for denoise in (False, True):
        eevee.pathtracing_use_denoise = denoise
        lit, core, edge = profile(scene, directory / f'visibility-{denoise}.exr')
        visibility.append([lit, core, edge])
        if abs(lit - 1) > 0.03 or core < 0.7 or edge < 0.4:
            failures.append(('visibility', denoise, lit, core, edge))
    np.testing.assert_allclose(*visibility, atol=0.025)
    assert not failures, failures
    print('PT_WORLD_SHADOW_OK', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as temporary:
        check(Path(temporary))
