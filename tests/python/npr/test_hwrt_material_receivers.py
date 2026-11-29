# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import os
import sys
import tempfile
from pathlib import Path

import bpy
import gpu
import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_shadow_precision_penumbra import fixture, render_mask


def emission_material(name, color):
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    tree = material.node_tree
    emission = tree.nodes.new("ShaderNodeEmission")
    emission.inputs["Color"].default_value = color
    output = next(node for node in tree.nodes if node.type == "OUTPUT_MATERIAL")
    tree.links.new(emission.outputs[0], output.inputs["Surface"])
    return material


def blended_emission(name, color, opacity=.5):
    material = emission_material(name, color)
    material.surface_render_method = "BLENDED"
    material.use_transparent_shadow = True
    tree = material.node_tree
    output = next(n for n in tree.nodes if n.type == "OUTPUT_MATERIAL")
    emission = next(n for n in tree.nodes if n.type == "EMISSION")
    mix = tree.nodes.new("ShaderNodeMixShader")
    mix.inputs[0].default_value = opacity
    tree.links.new(tree.nodes.new("ShaderNodeBsdfTransparent").outputs[0], mix.inputs[1])
    tree.links.new(emission.outputs[0], mix.inputs[2])
    tree.links.new(mix.outputs[0], output.inputs["Surface"])
    return material, emission


def forward_scene():
    scene = fixture(96, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    return scene


def test_cached_forward_depth_offset(directory):
    scene = forward_scene()
    blocker = bpy.data.objects["Blocker"]
    blocker.visible_camera = False
    blocker.hide_render = True
    bpy.data.objects["Receiver"].active_material = emission_material("Blue background", (0, 0, 1, 1))
    material, _ = blended_emission("Unlit offset", (1, 0, 0, 1))
    tree = material.node_tree
    offset = tree.nodes.new("ShaderNodeValue")
    offset.outputs[0].default_value = .01
    output = next(node for node in tree.nodes if node.type == "OUTPUT_MATERIAL")
    tree.links.new(offset.outputs[0], output.inputs["Depth Offset"])
    for x, mat in ((-.9, material), (.9, material.copy())):
        bpy.ops.mesh.primitive_plane_add(size=1.6, location=(x, 0, .25))
        bpy.context.object.data.materials.append(mat)
        bpy.context.object.visible_shadow = False
    right = bpy.context.object
    right.hide_render = True
    single, _ = render_mask(scene, directory / "cached-offset-single.exr")
    np.testing.assert_allclose(single[48, 28], [.5, 0, .5], atol=.025)
    np.testing.assert_allclose(single[48, 68], [0, 0, 1], atol=.025)

    # A distinct GPUMaterial reuses the first material's shader and its shadow classification.
    right.hide_render = False
    both, _ = render_mask(scene, directory / "cached-offset-both.exr")
    np.testing.assert_allclose(both[48, [28, 68]], [[.5, 0, .5]] * 2, atol=.025)

    # Editing only the copy must restore actual shadow reception for its new pass.
    tree = right.active_material.node_tree
    emission = next(node for node in tree.nodes if node.type == "EMISSION")
    tree.links.new(tree.nodes.new("ShaderNodeShaderInfo").outputs["Shadow"], emission.inputs["Color"])
    blocker.hide_render = False
    shadowed, _ = render_mask(scene, directory / "cached-offset-edited.exr")
    np.testing.assert_allclose(shadowed[48, 28], [.5, 0, .5], atol=.025)
    np.testing.assert_allclose(shadowed[48, 68], [0, 0, .5], atol=.025)
    blocker.hide_render = True
    clear, _ = render_mask(scene, directory / "cached-offset-edited-clear.exr")
    np.testing.assert_allclose(clear[48, 68], [.5, .5, 1], atol=.025)


def test_shadow_only_in_aov(directory):
    scene = forward_scene()
    material, _ = blended_emission("Shadow used only by AOV", (1, 0, 0, 1), .75)
    bpy.data.objects["Receiver"].active_material = material
    bpy.data.objects["Blocker"].visible_camera = False
    aov = scene.view_layers[0].aovs.add()
    aov.name = "Receiver visibility"
    aov.type = 'VALUE'
    tree = material.node_tree
    writer = tree.nodes.new("ShaderNodeOutputAOV")
    writer.aov_name = aov.name
    scene.use_nodes = True
    compositor = bpy.data.node_groups.new("Read visibility AOV", "CompositorNodeTree")
    scene.compositing_node_group = compositor
    compositor.interface.new_socket(name="Image", in_out="OUTPUT", socket_type="NodeSocketColor")
    layers = compositor.nodes.new("CompositorNodeRLayers")
    compositor.links.new(layers.outputs[aov.name], compositor.nodes.new("NodeGroupOutput").inputs["Image"])
    unconnected, _ = render_mask(scene, directory / "receiver-no-aov-link.exr")
    info = tree.nodes.new("ShaderNodeShaderInfo")
    tree.links.new(info.outputs["Shadow"], writer.inputs["Value"])
    blocked, _ = render_mask(scene, directory / "receiver-shadow-aov.exr")
    bpy.data.objects["Blocker"].hide_render = True
    clear, _ = render_mask(scene, directory / "receiver-clear-aov.exr")
    assert unconnected[48, 24, 0] < .05 and blocked[48, 24, 0] > .60
    assert blocked[48, 72, 0] < .05 and clear[48, 72, 0] > .60


def test_unlit_transparent_caster(directory):
    scene = forward_scene()
    bpy.data.objects["Blocker"].hide_render = True
    bpy.data.objects["TestLight0"].rotation_euler.y = -np.pi / 4
    bpy.ops.mesh.primitive_plane_add(size=.8, location=(-.5, 0, 1))
    caster = bpy.context.object
    material, _ = blended_emission("Visible unlit half caster", (1, 0, 0, 1))
    caster.data.materials.append(material)
    shadow, _ = render_mask(scene, directory / "unlit-casts.exr")
    caster.visible_shadow = False
    clear, _ = render_mask(scene, directory / "unlit-no-cast.exr")
    # The caster stays in the camera. The angled sun puts its shadow on the other side.
    np.testing.assert_allclose(shadow[48, 60, 0], .5, atol=.035)
    np.testing.assert_allclose(clear[48, 60, 0], 1, atol=.035)
    np.testing.assert_allclose(shadow[48, 35], clear[48, 35], atol=.01)


def test_interleaved_forward_layers(directory):
    scene = forward_scene()
    middle = bpy.data.objects["Receiver"]
    middle.visible_shadow = False
    material, emission = blended_emission("Lit middle layer", (0, 1, 0, 1))
    middle.active_material = material
    tree = material.node_tree
    mask = tree.nodes.new("ShaderNodeShaderInfo")
    green = tree.nodes.new("ShaderNodeCombineXYZ")
    tree.links.new(mask.outputs["Shadow"], green.inputs["Y"])
    tree.links.new(green.outputs[0], emission.inputs["Color"])
    for name, z, color in (("Blue back", -.25, (0, 0, 1, 1)), ("Red front", .25, (1, 0, 0, 1))):
        bpy.ops.mesh.primitive_plane_add(size=8, location=(0, 0, z))
        layer = bpy.context.object
        layer.name = name
        layer.visible_shadow = False
        mat, _ = blended_emission(name, color)
        layer.data.materials.append(mat)
    bpy.data.objects["Blocker"].visible_camera = False
    pixels, _ = render_mask(scene, directory / "interleaved-front.exr")
    np.testing.assert_allclose(pixels[48, 24], [.5, .25, .125], atol=.025)
    np.testing.assert_allclose(pixels[48, 72], [.5, 0, .125], atol=.025)
    bpy.data.objects["Red front"].location.z = -.5
    swapped, _ = render_mask(scene, directory / "interleaved-back.exr")
    np.testing.assert_allclose(swapped[48, 24], [.125, .5, .25], atol=.025)
    np.testing.assert_allclose(swapped[48, 72], [.125, 0, .25], atol=.025)
    # Finite emitter and a moving external caster also exercise packed receiver RNG.
    scene.render.resolution_x = scene.render.resolution_y = 192
    scene.eevee.taa_render_samples = 16
    scene.eevee.hardware_raytracing_shadow_samples = 8
    bpy.data.objects["TestLight0"].data.angle = .25
    for frame in range(1, 4):
        scene.frame_set(frame)
        bpy.data.objects["Blocker"].location.x = .02 * (frame - 1)
        soft, _ = render_mask(scene, directory / f"interleaved-soft-{frame}.exr")
        profile = soft[64:128, :, 1].mean(axis=0) * 2
        assert profile[48] > .96 and profile[144] < .04
        assert np.count_nonzero((profile[48:144] > .1) & (profile[48:144] < .9)) >= 2


def test_shadow_coverage(directory):
    scene = fixture(96, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    scene.eevee.taa_render_samples = 2
    receiver = bpy.data.objects["Receiver"]
    material = emission_material("Shadow-controlled coverage", (1, 0, 0, 1))
    receiver.data.materials[0] = material
    tree = material.node_tree
    output = next(node for node in tree.nodes if node.type == "OUTPUT_MATERIAL")
    emission = next(node for node in tree.nodes if node.type == "EMISSION")
    info = tree.nodes.new("ShaderNodeShaderInfo")
    normals = tree.nodes.new("ShaderNodeNewGeometry")
    tree.links.new(normals.outputs["Normal"], info.inputs["Normal"])
    transparent = tree.nodes.new("ShaderNodeBsdfTransparent")
    mix = tree.nodes.new("ShaderNodeMixShader")
    tree.links.new(info.outputs["Shadow"], mix.inputs[0])
    tree.links.new(transparent.outputs[0], mix.inputs[1])
    tree.links.new(emission.outputs[0], mix.inputs[2])
    tree.links.new(mix.outputs[0], output.inputs["Surface"])
    bpy.ops.mesh.primitive_plane_add(size=9, location=(0, 0, -.5))
    bpy.context.object.data.materials.append(emission_material("Behind", (0, 0, 1, 1)))
    for method in ("DITHERED", "BLENDED"):
        material.surface_render_method = method
        masked, _ = render_mask(scene, directory / f"coverage-{method}.exr")
        left, right = masked[48, 24], masked[48, 72]
        assert left[0] > .94 and right[2] > .94, (method, left, right)
        bpy.data.objects["Blocker"].hide_render = True
        lit, _ = render_mask(scene, directory / f"unblocked-{method}.exr")
        assert np.min(lit[32:64, 24:73, 0]) > .94, (method, lit[48, 72])
        bpy.data.objects["Blocker"].hide_render = False
    material.surface_render_method = "DITHERED"
    scene.view_layers[0].use_pass_vector = True
    receiver.keyframe_insert(data_path="location", frame=1)
    receiver.location.x += .08
    receiver.keyframe_insert(data_path="location", frame=2)
    scene.frame_set(2)
    moving, _ = render_mask(scene, directory / "coverage-velocity.exr")
    assert moving[48, 24, 0] > .94 and moving[48, 72, 2] > .94
    tree.links.remove(mix.inputs[0].links[0])
    mix.inputs[0].default_value = .5
    material.surface_render_method = "BLENDED"
    scene.eevee.taa_render_samples = 1
    for feature in ("gi", "reflections", "refractions", "secondary_gi"):
        setattr(scene.eevee, "use_hardware_raytracing_" + feature, False)
    scene.eevee.use_hardware_raytracing_shadows = True
    bpy.data.objects["Blocker"].hide_render = True
    for method in ("SCREEN", "PROBE", "HARDWARE"):
        scene.eevee.ray_tracing_method = method
        pixels, _ = render_mask(scene, directory / f"fractional-blended-{method}.exr")
        assert np.max(np.abs(pixels[32:64, 24:73] - [.5, 0, .5])) < .035, method


def test_shell_displacement(directory):
    scene = fixture(128, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    bpy.data.objects["Blocker"].hide_render = True
    bpy.ops.mesh.primitive_plane_add(size=.5, location=(-.7, 0, .5))
    caster = bpy.context.object
    caster.visible_camera = False
    material = emission_material("Offset shell", (0, 0, 0, 1))
    caster.data.materials.append(material)
    shell = material.node_tree.nodes.new("ShaderNodeOutputOutlineShell")
    vector = material.node_tree.nodes.new("ShaderNodeCombineXYZ")
    vector.inputs["X"].default_value = 1
    material.node_tree.links.new(vector.outputs[0], shell.inputs["Displacement"])
    shell.inputs["Strength"].default_value = 1.4
    material.use_outline_shell_shadow = False
    base, _ = render_mask(scene, directory / "shell-disabled.exr")
    material.use_outline_shell_shadow = True
    shadow, _ = render_mask(scene, directory / "shell-shifted.exr")
    shell.inputs["Strength"].default_value = 0
    collapsed, _ = render_mask(scene, directory / "shell-collapsed.exr")
    region = np.s_[52:76, 72:105, 0]
    assert (base[region] - shadow[region]).max() > .9
    assert np.max(np.abs(base[region] - collapsed[region])) < .02
    shell.inputs["Strength"].default_value = 1.4
    shell.inputs["Alpha"].default_value = 0
    clear, _ = render_mask(scene, directory / "shell-clear.exr")
    assert np.max(np.abs(base[region] - clear[region])) < .02
    shell.inputs["Alpha"].default_value = .5
    soft, _ = render_mask(scene, directory / "shell-partial.exr")
    core = (base[region] - shadow[region]) > .94
    assert .42 < np.mean(soft[region][core]) < .58


def test_shell_cold_texture(directory):
    scene = fixture(96, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    bpy.data.objects["Blocker"].hide_render = True
    bpy.ops.mesh.primitive_plane_add(size=.5, location=(-.7, 0, .5))
    caster = bpy.context.object
    caster.visible_camera = False
    material = emission_material("Cold textured outline caster", (0, 0, 0, 1))
    caster.data.materials.append(material)
    tree = material.node_tree
    shell = tree.nodes.new("ShaderNodeOutputOutlineShell")
    shell.inputs["Strength"].default_value = 1.4
    displacement = tree.nodes.new("ShaderNodeCombineXYZ")
    tree.links.new(displacement.outputs[0], shell.inputs["Displacement"])
    base, _ = render_mask(scene, directory / "shell-cold-base.exr")

    texture_path = directory / "shell-displacement.png"
    image = bpy.data.images.new("Shell displacement fixture", 4, 4)
    image.pixels[:] = (1.0, 0.0, 0.0, 1.0) * 16
    image.filepath_raw = str(texture_path)
    image.file_format = "PNG"
    image.save()
    bpy.data.images.remove(image)
    texture = tree.nodes.new("ShaderNodeTexImage")
    texture.image = bpy.data.images.load(str(texture_path), check_existing=False)
    separate = tree.nodes.new("ShaderNodeSeparateColor")
    tree.links.new(texture.outputs["Color"], separate.inputs["Color"])
    tree.links.new(separate.outputs["Red"], displacement.inputs["X"])
    material.use_outline_shell_shadow = True
    assert not texture.image.has_data

    shadow, _ = render_mask(scene, directory / "shell-cold-shadow.exr")
    region = np.s_[39:57, 54:79, 0]
    assert (base[region] - shadow[region]).max() > .9


def test_planar_receiver(directory):
    scene = fixture(96, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.taa_render_samples = 2
    receiver = bpy.data.objects["Receiver"]
    receiver.location.z = 2
    # The mirror sees the receiver's backface. Use geometric visibility as the probe signal.
    shadow_info = next(
        node for node in receiver.active_material.node_tree.nodes if node.bl_idname == "ShaderNodeShaderInfo"
    )
    shadow_info.use_smooth_self_shadow = False
    receiver.visible_camera = False
    receiver.visible_shadow = False
    blocker = bpy.data.objects["Blocker"]
    blocker.location.z = 2
    blocker.visible_camera = False
    blocker.hide_probe_plane = True
    probe = bpy.data.objects.new("Mirror view", bpy.data.lightprobes.new("Mirror", "PLANE"))
    scene.collection.objects.link(probe)
    probe.scale = (6, 6, 1)
    probe.data.influence_distance = 10
    probe.data.clip_start = .001
    bpy.ops.mesh.primitive_plane_add(size=12)
    mirror = bpy.context.object
    mirror.visible_shadow = False
    mirror.hide_probe_plane = True
    surface = emission_material("Captured visibility", (0, 0, 0, 1))
    mirror.data.materials.append(surface)
    planar = surface.node_tree.nodes.new("ShaderNodePlanarProbe")
    planar.selection = "OBJECT"
    planar.probe_object = probe
    emission = next(node for node in surface.node_tree.nodes if node.type == "EMISSION")
    surface.node_tree.links.new(planar.outputs["Color"], emission.inputs["Color"])
    samples = {}
    for hardware in (False, True):
        scene.eevee.ray_tracing_options.use_hardware_shadows = hardware
        blocker.hide_render = False
        mask, _ = render_mask(scene, directory / f"mirror-shadow-{hardware}.exr")
        blocker.hide_render = True
        lit, _ = render_mask(scene, directory / f"mirror-lit-{hardware}.exr")
        samples[hardware] = [float((lit - mask)[40:56, left:left + 8, 0].mean()) for left in (24, 64)]
        assert max(samples[hardware]) > .8 and min(samples[hardware]) < .05, samples
    assert np.max(np.abs(np.array(samples[False]) - samples[True])) < .05, samples

    # A shadow-dependent, textured Alpha crosses the reflection clipping plane.
    # Adjacent visible lanes still need the original implicit texture derivatives.
    material, emission = blended_emission("Cutout crossing mirror", (1, 1, 1, 1))
    material.surface_render_method = "DITHERED"
    receiver.active_material = material
    receiver.location.z = 0
    blocker.hide_render = False
    blocker.location.x = 25.0
    tree = material.node_tree
    tex = tree.nodes.new("ShaderNodeTexImage")
    tex.image = bpy.data.images.new("Clip edge texels", width=32, height=32)
    y, x = np.indices((32, 32))
    texels = np.ones((32, 32, 4), dtype=np.float32)
    texels[:, :, 0] = ((x // 3 + y // 5) % 2) * .75 + .25
    tex.image.pixels.foreach_set(texels.ravel())
    tex.image.update()
    tree.links.new(tex.outputs["Color"], emission.inputs["Color"])
    mul = tree.nodes.new("ShaderNodeMath")
    mul.operation = "MULTIPLY"
    shadow_info = tree.nodes.new("ShaderNodeShaderInfo")
    shadow_info.use_smooth_self_shadow = False
    tree.links.new(shadow_info.outputs["Shadow"], mul.inputs[0])
    tree.links.new(tex.outputs["Color"], mul.inputs[1])
    tree.links.new(mul.outputs[0], next(n for n in tree.nodes if n.type == "MIX_SHADER").inputs[0])
    scene.eevee.taa_render_samples = 8
    sides = []
    for label, slope in (("left", .22), ("right", -.22)):
        receiver.rotation_euler.y = slope
        pixels, _ = render_mask(scene, directory / f"planar-clip-{label}.exr")
        sides.append([pixels[32:64, col:col + 12, 0].mean() for col in (18, 66)])
    assert max(sides[0]) > .15 and max(sides[1]) > .15, sides
    assert np.argmin(sides[0]) != np.argmin(sides[1]) and max(min(v) for v in sides) < .05, sides


def test_receiver_position(directory):
    scene = fixture(96, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    material = bpy.data.objects["Receiver"].active_material
    bpy.data.objects["Receiver"].visible_shadow = False
    tree = material.node_tree
    output = next(node for node in tree.nodes if node.type == "OUTPUT_MATERIAL")
    offset = tree.nodes.new("ShaderNodeValue")
    offset.outputs[0].default_value = 2
    tree.links.new(offset.outputs[0], output.inputs["Depth Offset"])
    readings = []
    for affect in (False, True):
        material.depth_offset_affect_lighting = affect
        pixels, _ = render_mask(scene, directory / f"receiver-depth-{affect}.exr")
        readings.append(float(pixels[40:56, 64:72, 0].mean()))
    assert readings[0] < .05 and readings[1] > .94, readings
    tree.links.remove(output.inputs["Depth Offset"].links[0])
    accumulation = tree.nodes.new("ShaderNodeLightAccumulation")
    raycast = tree.nodes.new("ShaderNodeShadowRaycast")
    raycast.inputs["Softness"].default_value = 0
    tree.links.new(raycast.outputs[0], accumulation.inputs["Diffuse Light"])
    tree.links.new(accumulation.outputs[0], output.inputs["Surface"])
    position = tree.nodes.new("ShaderNodeNewGeometry")
    add = tree.nodes.new("ShaderNodeVectorMath")
    add.operation = "ADD"
    tree.links.new(position.outputs["Position"], add.inputs[0])
    tree.links.new(add.outputs[0], raycast.inputs["Position"])
    readings = []
    for height in (0, 2):
        add.inputs[1].default_value = (0, 0, height)
        pixels, _ = render_mask(scene, directory / f"accumulation-offset-{height}.exr")
        readings.append(float(pixels[40:56, 64:72, 0].mean()))
    assert readings[0] < .05 and readings[1] > readings[0] + .15, readings


def test_foreach_and_modes(directory):
    from test_npr_foreach_light import setup_render_scene, add_point_light

    bpy.ops.wm.read_factory_settings(use_empty=False)
    setup_render_scene("Hardware foreach shadow", "shadow")
    scene = bpy.context.scene
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    scene.eevee.use_hardware_raytracing_shadows = True
    for feature in ("gi", "reflections", "refractions", "secondary_gi"):
        setattr(scene.eevee, "use_hardware_raytracing_" + feature, False)
    add_point_light("Off-axis source", (1, 1, 1), location=(1, 0, 2), use_shadow=True)
    bpy.ops.mesh.primitive_cube_add(size=.5, location=(.5, 0, 1))
    blocker = bpy.context.object
    for method in ("SCREEN", "PROBE", "HARDWARE"):
        scene.eevee.ray_tracing_method = method
        blocker.hide_render = False
        dark, _ = render_mask(scene, directory / f"foreach-{method}-shadow.exr")
        blocker.hide_render = True
        lit, _ = render_mask(scene, directory / f"foreach-{method}-lit.exr")
        middle = lit.shape[0] // 2
        assert lit[middle, middle, 0] > .5 and dark[middle, middle, 0] < .2, (
            method, lit[middle, middle], dark[middle, middle])


def test_thickness(directory):
    scene = fixture(96, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    scene.eevee.taa_render_samples = 4
    receiver = bpy.data.objects["Receiver"]
    receiver.visible_shadow = False
    mat = bpy.data.materials.new("Shadow thickness slab")
    mat.use_nodes = True
    receiver.data.materials[0] = mat
    tree = mat.node_tree
    principled = tree.nodes.get("Principled BSDF")
    principled.inputs["Base Color"].default_value = (.9, .65, .35, 1)
    principled.inputs["Subsurface Weight"].default_value = 1
    principled.inputs["Subsurface Scale"].default_value = .4
    output = next(node for node in tree.nodes if node.type == "OUTPUT_MATERIAL")
    thickness = tree.nodes.new("ShaderNodeValue")
    tree.links.new(thickness.outputs[0], output.inputs["Thickness"])
    shadow_lamp = next(obj for obj in scene.objects if obj.type == "LIGHT")
    shadow_lamp.data.energy = .25
    shadow_lamp.rotation_euler.x = np.pi
    bpy.ops.object.light_add(type="SUN", rotation=(np.pi, 0, 0))
    bpy.context.object.data.use_shadow = False
    bpy.context.object.data.energy = 3
    bpy.data.objects["Blocker"].hide_render = True
    bpy.ops.mesh.primitive_plane_add(size=8, location=(0, 0, -.2))
    bpy.context.object.visible_camera = False
    samples = []
    for name, limit, use_shadow in (("large", 1.5, False), ("thin", .2, False), ("amended", 1.5, True)):
        thickness.outputs[0].default_value = limit
        mat.use_thickness_from_shadow = use_shadow
        pixels, _ = render_mask(scene, directory / f"thickness-{name}.exr")
        samples.append(pixels[40:56, 40:56].mean(axis=(0, 1)))
    separation = np.max(np.abs(samples[0] - samples[1]))
    print("HWRT_THICKNESS", samples, flush=True)
    assert separation > .015 and np.max(np.abs(samples[2] - samples[1])) < max(.008, .15 * separation), samples


def test_glsl_visibility(directory):
    from test_glsl_function_light_access_render import assert_shadow_response

    bpy.ops.wm.read_factory_settings(use_empty=False)
    scene = bpy.context.scene
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    scene.eevee.ray_tracing_options.use_hardware_shadows = True
    previous = tempfile.tempdir
    try:
        tempfile.tempdir = str(directory)
        assert_shadow_response()
    finally:
        tempfile.tempdir = previous


def test_forward_npr(directory):
    from test_principled_npr_v2 import assign, new_material

    scene = fixture(80, radius=0, classify=False)
    scene.eevee.use_raytracing = True
    scene.eevee.ray_tracing_method = "SCREEN"
    mat, node, output = new_material()
    mat.surface_render_method = "BLENDED"
    bpy.data.objects["Receiver"].active_material = mat
    assign(node, base_color=(1, 1, 1, 1), shadow_color=(.02, .02, .02, 1), lit_color=(1, 1, 1, 1),
           highlight_strength=0, reflection_strength=0, ambient_strength=0, rim_strength=0, energy_influence=0)
    tree = mat.node_tree
    emission = tree.nodes.new("ShaderNodeEmission")
    tree.links.new(node.outputs["Diffuse"], emission.inputs["Color"])
    for route, surface in (("diffuse", emission.outputs[0]), ("shader", node.outputs["Shader"]),
                           ("coat", node.outputs["Shader"])):
        if route == "coat":
            # Isolate the native coat closure from the node's mapped diffuse output.
            assign(node, base_color=(0, 0, 0, 1), shadow_color=(0, 0, 0, 1), lit_color=(0, 0, 0, 1),
                   coat_weight=1, coat_ior=2, coat_roughness=.45)
        tree.links.new(surface, output.inputs["Surface"])
        reference = {}
        for hardware in (False, True):
            scene.eevee.ray_tracing_options.use_hardware_shadows = hardware
            samples = {}
            for mode in ("NONE", "CAST_ONLY", "SELF_ONLY", "ALL"):
                node.shadow_mode = mode
                pixels, _ = render_mask(scene, directory / f"npr-{route}-{hardware}-{mode}.exr")
                samples[mode] = np.array([pixels[32:48, x:x + 8, 0].mean() for x in (16, 52)])
            print("FORWARD_NPR", route, hardware, samples, flush=True)
            contrast = samples["NONE"][1] - samples["ALL"][1]
            assert contrast > .01 and samples["ALL"][0] > .01, (route, samples)
            for mode, equivalent in (("NONE", "SELF_ONLY"), ("ALL", "CAST_ONLY")):
                assert np.max(np.abs(samples[mode] - samples[equivalent])) < .01, (route, samples)
            if hardware:
                for mode in samples:
                    np.testing.assert_allclose(samples[mode], reference[mode], atol=.02, rtol=.025)
            else:
                reference = samples


def test_mode_switches(directory):
    scene = fixture(64, radius=0, classify=False)
    eevee = scene.eevee
    eevee.use_raytracing = True
    for feature in ("gi", "reflections", "refractions", "secondary_gi"):
        setattr(eevee, "use_hardware_raytracing_" + feature, False)
    for method in ("SCREEN", "PROBE", "HARDWARE"):
        eevee.ray_tracing_method = method
        for hardware in (False, True):
            eevee.ray_tracing_options.use_hardware_shadows = hardware if method != "HARDWARE" else not hardware
            eevee.use_hardware_raytracing_shadows = hardware if method == "HARDWARE" else not hardware
            print("SHADOW_SWITCH_BEGIN", method, "hardware" if hardware else "native", flush=True)
            pixels, _ = render_mask(scene, directory / f"switch-{method}-{hardware}.exr")
            left = pixels[24:40, 12:20, 0].mean()
            right = pixels[24:40, 44:52, 0].mean()
            assert left > .94 and right < .06, (method, hardware, left, right)
            print("SHADOW_SWITCH_END", flush=True)


if __name__ == "__main__":
    gpu.init()
    if not bpy.context.scene.eevee.is_hardware_raytracing_supported:
        print("Skipping hardware shadow test: Vulkan ray queries are unavailable")
        sys.exit(0)
    directory = Path(os.environ["BLENDER_TEST_OUTPUT_DIR"])
    directory.mkdir(parents=True, exist_ok=True)
    cases = {"coverage": test_shadow_coverage, "planar": test_planar_receiver,
             "shell": test_shell_displacement, "shell-cold": test_shell_cold_texture,
             "offset": test_receiver_position,
             "foreach": test_foreach_and_modes, "thickness": test_thickness, "glsl": test_glsl_visibility,
             "npr": test_forward_npr, "switches": test_mode_switches,
             "aov-only": test_shadow_only_in_aov, "unlit-caster": test_unlit_transparent_caster,
             "interleaved": test_interleaved_forward_layers, "cached-offset": test_cached_forward_depth_offset}
    selected = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else list(cases)
    for name in selected:
        cases[name](directory)
        print("HARDWARE_MATERIAL_CASE_OK", name, flush=True)
    print("HARDWARE_MATERIAL_RECEIVERS_OK", flush=True)
