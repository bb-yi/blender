# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Verify Light Probe Color in PT surface capture and the camera NPR tree."""

from pathlib import Path
import tempfile

import bpy
import gpu
import numpy as np


SIZE = 64


def make_emission_material(name, color):
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    nodes = material.node_tree.nodes
    links = material.node_tree.links
    nodes.clear()
    output = nodes.new("ShaderNodeOutputMaterial")
    emission = nodes.new("ShaderNodeEmission")
    emission.inputs["Color"].default_value = (*color, 1.0)
    emission.inputs["Strength"].default_value = 1.0
    links.new(emission.outputs["Emission"], output.inputs["Surface"])
    return material


def setup_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = "BLENDER_EEVEE"
    scene.render.resolution_x = SIZE
    scene.render.resolution_y = SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = "OPEN_EXR"
    scene.render.image_settings.color_depth = "32"
    scene.view_settings.view_transform = "Standard"
    scene.view_settings.look = "None"

    world = bpy.data.worlds.new("Black World")
    scene.world = world
    world.use_nodes = True
    world.node_tree.nodes["Background"].inputs["Color"].default_value = (0.0, 0.0, 0.0, 1.0)
    world.node_tree.nodes["Background"].inputs["Strength"].default_value = 0.0

    camera_data = bpy.data.cameras.new("Camera")
    camera_data.type = "ORTHO"
    camera_data.ortho_scale = 2.0
    camera = bpy.data.objects.new("Camera", camera_data)
    camera.location = (0.0, 0.0, 4.0)
    scene.collection.objects.link(camera)
    scene.camera = camera

    bpy.ops.mesh.primitive_plane_add(
        size=2.0, location=(0.0, 0.0, 2.0), rotation=(np.pi, 0.0, 0.0)
    )
    ceiling = bpy.context.object
    ceiling.name = "Green Probe Ceiling"
    ceiling.data.materials.append(make_emission_material("Green Ceiling", (0.0, 1.0, 0.0)))

    bpy.ops.mesh.primitive_plane_add(size=2.0, location=(0.0, 0.0, 0.0))
    receiver = bpy.context.object
    receiver.name = "Probe Receiver"
    receiver.data.materials.append(make_emission_material("Receiver", (1.0, 0.0, 0.0)))

    bpy.ops.object.lightprobe_add(type="SPHERE", location=(0.0, 0.0, 0.75))
    probe = bpy.context.object
    probe.name = "PT Sphere Probe"
    probe.data.influence_distance = 10.0
    probe.data.falloff = 1.0
    probe.scale = (3.0, 3.0, 3.0)

    eevee = scene.eevee
    eevee.use_raytracing = True
    eevee.ray_tracing_method = "PATH_TRACING"
    eevee.pathtracing_res_scale_mode = "100"
    eevee.pathtracing_use_denoise = False
    eevee.pathtracing_use_sharc = False
    eevee.pathtracing_use_neeat = False
    eevee.pathtracing_use_caustics = False
    eevee.pathtracing_max_bounces = 2
    eevee.pathtracing_diffuse_bounces = 1
    bpy.context.view_layer.update()
    assert bpy.ops.object.lightprobe_cache_bake(subset="ALL") == {"FINISHED"}
    return scene, receiver


def render_center(scene, receiver, material, path):
    receiver.data.materials.clear()
    receiver.data.materials.append(material)
    scene.render.filepath = str(path)
    assert bpy.ops.render.render(write_still=True) == {"FINISHED"}
    image = bpy.data.images.load(str(path), check_existing=False)
    try:
        pixels = np.asarray(image.pixels[:], dtype=np.float32).reshape(SIZE, SIZE, 4)
        return pixels[SIZE // 2, SIZE // 2, :3].copy()
    finally:
        bpy.data.images.remove(image)


def make_probe_material(output_name):
    material = bpy.data.materials.new(f"PT Probe {output_name}")
    material.use_nodes = True
    nodes = material.node_tree.nodes
    links = material.node_tree.links
    nodes.clear()
    output = nodes.new("ShaderNodeOutputMaterial")
    emission = nodes.new("ShaderNodeEmission")
    probe_color = nodes.new("ShaderNodeLightProbeColor")
    links.new(probe_color.outputs[output_name], emission.inputs["Color"])
    links.new(emission.outputs["Emission"], output.inputs["Surface"])
    return material


def make_npr_probe_material():
    material = make_emission_material("PT Probe NPR Base", (1.0, 0.0, 0.0))
    output = next(node for node in material.node_tree.nodes if node.bl_idname == "ShaderNodeOutputMaterial")
    npr_tree = bpy.data.node_groups.new("PT Probe NPR Tree", "ShaderNodeTree")
    probe_color = npr_tree.nodes.new("ShaderNodeLightProbeColor")
    npr_output = npr_tree.nodes.new("ShaderNodeNPR_Output")
    npr_tree.links.new(probe_color.outputs["Reflection"], npr_output.inputs["Color"])
    output.nprtree = npr_tree
    return material


def run(directory):
    scene, receiver = setup_scene()
    for output_name in ("Reflection", "Irradiance", "Combined"):
        pixel = render_center(
            scene, receiver, make_probe_material(output_name), directory / f"{output_name}.exr"
        )
        assert pixel[1] > 0.5 and pixel[0] < 0.1 and pixel[2] < 0.1, (output_name, pixel)
        print("PT_LIGHT_PROBE_COLOR", output_name, pixel, flush=True)

    pixel = render_center(scene, receiver, make_npr_probe_material(), directory / "NPR.exr")
    assert pixel[1] > 0.5 and pixel[0] < 0.1 and pixel[2] < 0.1, ("NPR", pixel)
    print("PT_LIGHT_PROBE_COLOR NPR", pixel, flush=True)

    print("PT_LIGHT_PROBE_COLOR_OK", flush=True)


if __name__ == "__main__":
    gpu.init()
    assert gpu.platform.backend_type_get() == "VULKAN"
    with tempfile.TemporaryDirectory() as directory:
        run(Path(directory))
