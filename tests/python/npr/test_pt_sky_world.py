# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""The PT environment must illuminate a diffuse surface through the evaluated sky graph."""

import math
import os
from pathlib import Path
import re
import sys

import bpy
import gpu
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def main():
    out_dir = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    out_dir.mkdir(parents=True, exist_ok=True)
    scene = fixture(96, mode="NATIVE_BSDF", light_count=0)
    bpy.data.objects["Blocker"].hide_render = True
    receiver = bpy.data.objects["Receiver"].active_material
    receiver.node_tree.nodes.get("Principled BSDF").inputs["Specular IOR Level"].default_value = 0.0
    scene.world.use_nodes = True
    tree = scene.world.node_tree
    tree.nodes.clear()
    output = tree.nodes.new("ShaderNodeOutputWorld")
    background = tree.nodes.new("ShaderNodeBackground")
    sky = tree.nodes.new("ShaderNodeTexSky")
    sky.sky_type = 'SINGLE_SCATTERING'
    sky.sun_size = math.radians(30.0)
    sky.sun_elevation = math.radians(19.8)
    sky.sun_rotation = math.radians(-122.1)
    sky.sun_intensity = 0.4
    sky.altitude = 0.0
    sky.ozone_density = 4.112244606
    hue = tree.nodes.new("ShaderNodeHueSaturation")
    tree.links.new(sky.outputs["Color"], hue.inputs["Color"])
    tree.links.new(hue.outputs["Color"], background.inputs["Color"])
    tree.links.new(background.outputs["Background"], output.inputs["Surface"])

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = 'PATH_TRACING'
    eevee.use_performance_profiler = True
    eevee.pathtracing_res_scale_mode = '100'
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_max_bounces = 2
    eevee.taa_render_samples = 16

    def evaluate(label, strength, saturation, use_sun):
        hue.inputs["Saturation"].default_value = saturation
        sky.sun_disc = use_sun
        background.inputs["Strength"].default_value = strength
        pixels, _ = render_mask(scene, out_dir / f"{label}.exr")
        assert gpu.platform.backend_type_get() == 'VULKAN'
        report = eevee.performance_profiler_render_report
        assert re.search(r'PT\.Trace\s+.*?\([1-9][0-9]* calls', report), report
        rgb = pixels[16:-16, 16:-16].mean(axis=(0, 1), dtype=np.float64)
        print("PT_WORLD", label, rgb.tolist(), flush=True)
        return rgb

    full = evaluate("splash", 0.2, 0.6, True)
    half = evaluate("half", 0.1, 0.6, True)
    gray = evaluate("gray", 0.2, 0.0, True)
    no_disc = evaluate("no-disc", 0.2, 0.6, False)
    # The reference crop is entirely the white receiver. A fallback of 0.05 * 0.2
    # is both neutral and insensitive to the sun, independently of sky orientation.
    assert np.min(full) > 0.02, full
    assert np.allclose(2 * half, full, rtol=0.05), (half, full)
    assert np.ptp(gray) < 0.015 * gray.mean(), gray
    assert np.ptp(no_disc) > 0.03 * no_disc.mean(), no_disc
    assert full.mean() > 1.02 * no_disc.mean(), (full, no_disc)
    print("PT_SKY_WORLD_OK", flush=True)


if __name__ == "__main__":
    main()
