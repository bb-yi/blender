# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

from pathlib import Path
from tempfile import TemporaryDirectory

import bpy


tree = bpy.data.node_groups.new("Parallax", "ShaderNodeTree")
node = tree.nodes.new("ShaderNodeParallax")
assert node.space == 'UV'
source = tree.nodes.new("ShaderNodeImageToClosure")
tree.links.new(source.outputs[0], node.inputs["Height Source"])
node.inputs["Offset"].default_value = .25
node.mode = 'PLANE_OFFSET'
node.mode = 'RELIEF'
assert node.inputs["Height Source"].is_linked
assert node.inputs["Offset"].default_value == .25
node.space = 'WORLD'
assert node.outputs["Depth Offset"].enabled
assert node.inputs["Height"].enabled and not any(s.enabled and s.name == "Scale" for s in node.inputs)


def plane(z, color):
    bpy.ops.mesh.primitive_plane_add(size=2, location=(0, 0, z))
    mat = bpy.data.materials.new("Layer")
    mat.use_nodes = True
    bpy.context.object.data.materials.append(mat)
    tree = mat.node_tree
    tree.nodes.clear()
    output = tree.nodes.new("ShaderNodeOutputMaterial")
    emission = tree.nodes.new("ShaderNodeEmission")
    emission.inputs[0].default_value = (*color, 1)
    tree.links.new(emission.outputs[0], output.inputs["Surface"])
    return tree, output


bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.render.engine = "BLENDER_EEVEE"
scene.eevee.taa_render_samples = 1
scene.render.resolution_x = scene.render.resolution_y = 64
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = "PNG"
scene.view_settings.view_transform = "Standard"
bpy.ops.object.camera_add(location=(0, 0, 3))
scene.camera = bpy.context.object
scene.camera.data.type = 'ORTHO'
scene.camera.data.ortho_scale = 2
plane(-.12, (1, 0, 0))
tree, output = plane(0, (0, 1, 0))
node = tree.nodes.new("ShaderNodeParallax")
node.space = 'WORLD'
node.inputs["Height"].default_value = .24
source = tree.nodes.new("ShaderNodeImageToClosure")
image = bpy.data.images.new("Step", width=16, height=16, float_buffer=True)
image.colorspace_settings.name = "Non-Color"
image.pixels[:] = ([.25, .25, .25, 1] * 8 + [.75, .75, .75, 1] * 8) * 16
image.update()
source.image = image
tree.links.new(source.outputs[0], node.inputs["Height Source"])
tree.links.new(node.outputs["Depth Offset"], output.inputs["Depth Offset"])
with TemporaryDirectory() as tmp:
    # A perpendicular view has no UV travel but still has a nonzero depth.
    scene.render.filepath = str(Path(tmp) / "occlusion.png")
    bpy.ops.render.render(write_still=True)
    result = bpy.data.images.load(scene.render.filepath)
    for x, expected in [(16, (1, 0, 0)), (48, (0, 1, 0))]:
        i = (32 * 64 + x) * 4
        actual = result.pixels[i:i + 3]
        assert max(abs(a - b) for a, b in zip(actual, expected)) < .05, actual
    bpy.data.images.remove(result)

node.use_shadow = True
light = tree.nodes.new("ShaderNodeLightEvaluation")
accum = tree.nodes.new("ShaderNodeLightAccumulation")
tree.links.new(accum.outputs[0], output.inputs["Surface"])
tree.links.new(node.outputs["UV"], accum.inputs["Diffuse Color"])
tree.links.new(node.outputs["Shadow"], accum.inputs["Diffuse Light"])
sun = node.inputs["Sun Direction (World Space)"]
tree.links.new(light.outputs["Direction"], sun)
bpy.context.view_layer.update()
assert sun.links[0].is_valid
node.use_shadow = False
node.use_shadow = True
assert node.inputs["Sun Direction (World Space)"].is_linked
assert node.outputs["Shadow"].is_linked
print("PARALLAX_DEPTH_OK")
