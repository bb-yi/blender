import bpy
import os
import tempfile


RESOLUTION = 256
ORTHO_SCALE = 8.0


def clear_scene():
    bpy.ops.object.select_all(action="SELECT")
    bpy.ops.object.delete()


def configure_scene():
    scene = bpy.context.scene
    scene.render.engine = "BLENDER_EEVEE"
    scene.render.resolution_x = RESOLUTION
    scene.render.resolution_y = RESOLUTION
    scene.render.resolution_percentage = 100
    scene.eevee.taa_samples = 1
    scene.eevee.taa_render_samples = 1
    scene.view_settings.view_transform = "Standard"
    scene.view_settings.look = "None"
    scene.world.use_nodes = False
    scene.world.color = (0.0, 0.0, 0.0)


def make_camera():
    camera_data = bpy.data.cameras.new("Camera")
    camera_data.type = "ORTHO"
    camera_data.ortho_scale = ORTHO_SCALE
    camera = bpy.data.objects.new("Camera", camera_data)
    camera.location = (0.0, 0.0, 6.0)
    bpy.context.scene.collection.objects.link(camera)
    bpy.context.scene.camera = camera
    return camera


def make_shader_info_material(name, output_name, exponent=16.0):
    material = bpy.data.materials.new(name)
    material.use_nodes = True

    nodes = material.node_tree.nodes
    links = material.node_tree.links
    nodes.clear()

    output = nodes.new("ShaderNodeOutputMaterial")
    output.location = (420.0, 0.0)

    emission = nodes.new("ShaderNodeEmission")
    emission.location = (220.0, 0.0)
    emission.inputs["Strength"].default_value = 1.0

    shader_info = nodes.new("ShaderNodeShaderInfo")
    shader_info.location = (0.0, 0.0)

    exponent_value = nodes.new("ShaderNodeValue")
    exponent_value.location = (0.0, -140.0)
    exponent_value.outputs[0].default_value = exponent

    links.new(exponent_value.outputs[0], shader_info.inputs["Exponent"])
    links.new(shader_info.outputs[output_name], emission.inputs["Color"])
    links.new(emission.outputs["Emission"], output.inputs["Surface"])
    return material


def make_shader_info_material_with_normal(name, output_name, normal_xyz, exponent=16.0):
    material = bpy.data.materials.new(name)
    material.use_nodes = True

    nodes = material.node_tree.nodes
    links = material.node_tree.links
    nodes.clear()

    output = nodes.new("ShaderNodeOutputMaterial")
    output.location = (620.0, 0.0)

    emission = nodes.new("ShaderNodeEmission")
    emission.location = (420.0, 0.0)
    emission.inputs["Strength"].default_value = 1.0

    shader_info = nodes.new("ShaderNodeShaderInfo")
    shader_info.location = (200.0, 0.0)

    normal_value = nodes.new("ShaderNodeCombineXYZ")
    normal_value.location = (0.0, -120.0)
    normal_value.inputs["X"].default_value = normal_xyz[0]
    normal_value.inputs["Y"].default_value = normal_xyz[1]
    normal_value.inputs["Z"].default_value = normal_xyz[2]

    exponent_value = nodes.new("ShaderNodeValue")
    exponent_value.location = (0.0, -260.0)
    exponent_value.outputs[0].default_value = exponent

    links.new(normal_value.outputs["Vector"], shader_info.inputs["Normal"])
    links.new(exponent_value.outputs[0], shader_info.inputs["Exponent"])
    links.new(shader_info.outputs[output_name], emission.inputs["Color"])
    links.new(emission.outputs["Emission"], output.inputs["Surface"])
    return material


def make_plane(material):
    bpy.ops.mesh.primitive_plane_add(size=8.0, location=(0.0, 0.0, 0.0))
    plane = bpy.context.active_object
    plane.name = "ShaderInfoPlane"
    plane.data.materials.append(material)
    return plane


def make_sphere(material):
    bpy.ops.mesh.primitive_uv_sphere_add(
        radius=1.5,
        location=(0.0, 0.0, 0.0),
        segments=128,
        ring_count=64,
    )
    sphere = bpy.context.active_object
    sphere.name = "ShaderInfoSphere"
    sphere.data.materials.append(material)
    return sphere


def make_blocker():
    bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0.0, 0.0, 1.0))
    blocker = bpy.context.active_object
    blocker.name = "ShaderInfoBlocker"
    blocker.scale = (0.5, 0.5, 1.0)
    return blocker


def make_self_shadow_caster(material):
    mesh = bpy.data.meshes.new("ShaderInfoSelfShadowMesh")
    vertices = [
        (-4.0, -4.0, 0.0),
        (4.0, -4.0, 0.0),
        (4.0, 4.0, 0.0),
        (-4.0, 4.0, 0.0),
        (-0.5, -0.5, 0.0),
        (0.5, -0.5, 0.0),
        (0.5, 0.5, 0.0),
        (-0.5, 0.5, 0.0),
        (-0.5, -0.5, 2.0),
        (0.5, -0.5, 2.0),
        (0.5, 0.5, 2.0),
        (-0.5, 0.5, 2.0),
    ]
    faces = [
        (0, 1, 2, 3),
        (8, 9, 10, 11),
        (4, 5, 9, 8),
        (5, 6, 10, 9),
        (6, 7, 11, 10),
        (7, 4, 8, 11),
    ]
    mesh.from_pydata(vertices, [], faces)
    mesh.update()

    obj = bpy.data.objects.new("ShaderInfoSelfShadowCaster", mesh)
    bpy.context.scene.collection.objects.link(obj)
    obj.data.materials.append(material)
    return obj


def make_light():
    light_data = bpy.data.lights.new("ShaderInfoPoint", type="POINT")
    light_data.energy = 5000.0
    light_data.shadow_soft_size = 0.05
    light_data.use_shadow = True
    light = bpy.data.objects.new("ShaderInfoPoint", light_data)
    light.location = (-4.0, 0.0, 4.0)
    bpy.context.scene.collection.objects.link(light)
    return light


def find_node(tree, bl_idname):
    active = None
    first = None
    for node in tree.nodes:
        if node.bl_idname != bl_idname:
            continue
        first = first or node
        if getattr(node, "is_active_output", False):
            active = node
    return active or first


def clear_socket_links(tree, socket):
    for link in list(socket.links):
        tree.links.remove(link)


def configure_light_shader_output(light_object, color, intensity=1.0, attenuation=1.0):
    light_data = light_object.data
    light_data.use_nodes = True
    tree = light_data.node_tree
    assert tree is not None, "Expected light node tree to exist"
    output = find_node(tree, "ShaderNodeEeveeLightShaderOutput")
    assert output is not None, "Expected Eevee Light Shader Output node"

    for socket_name in ("Color", "Intensity", "Attenuation"):
        clear_socket_links(tree, output.inputs[socket_name])
    output.inputs["Color"].default_value = color
    output.inputs["Intensity"].default_value = intensity
    output.inputs["Attenuation"].default_value = attenuation
    if hasattr(output, "range_scale"):
        output.range_scale = 10.0
    bpy.context.view_layer.update()


def configure_light_shader_output_default_attenuation(light_object, color):
    light_data = light_object.data
    light_data.use_nodes = True
    tree = light_data.node_tree
    assert tree is not None, "Expected light node tree to exist"
    output = find_node(tree, "ShaderNodeEeveeLightShaderOutput")
    info = find_node(tree, "ShaderNodeEeveeLightShaderInfo")
    assert output is not None, "Expected Eevee Light Shader Output node"
    assert info is not None, "Expected Eevee Light Shader Info node"

    for socket_name in ("Color", "Intensity", "Attenuation"):
        clear_socket_links(tree, output.inputs[socket_name])
    output.inputs["Color"].default_value = color
    output.inputs["Intensity"].default_value = 1.0
    if hasattr(output, "range_scale"):
        output.range_scale = 10.0
    tree.links.new(info.outputs["Default Attenuation"], output.inputs["Attenuation"])
    bpy.context.view_layer.update()


def make_centered_point_light():
    light_data = bpy.data.lights.new("ShaderInfoPointCentered", type="POINT")
    light_data.energy = 5000.0
    light_data.shadow_soft_size = 0.05
    light_data.use_shadow = True
    light = bpy.data.objects.new("ShaderInfoPointCentered", light_data)
    light.location = (-4.0, 0.0, 4.0)
    bpy.context.scene.collection.objects.link(light)
    return light


def make_sun_light():
    light_data = bpy.data.lights.new("ShaderInfoSun", type="SUN")
    light_data.energy = 5.0
    light_data.use_shadow = True
    light = bpy.data.objects.new("ShaderInfoSun", light_data)
    light.rotation_euler = (0.0, 0.78539816339, 0.0)
    bpy.context.scene.collection.objects.link(light)
    return light


def configure_world_sky():
    world = bpy.context.scene.world
    world.use_nodes = True
    world.sun_threshold = 0.01

    nodes = world.node_tree.nodes
    links = world.node_tree.links
    nodes.clear()

    output = nodes.new("ShaderNodeOutputWorld")
    output.location = (420.0, 0.0)

    background = nodes.new("ShaderNodeBackground")
    background.location = (220.0, 0.0)
    background.inputs["Strength"].default_value = 10.0

    sky = nodes.new("ShaderNodeTexSky")
    sky.location = (0.0, 0.0)
    if hasattr(sky, "sky_type"):
        sky.sky_type = "PREETHAM"
    if hasattr(sky, "sun_elevation"):
        sky.sun_elevation = 0.9
    if hasattr(sky, "sun_rotation"):
        sky.sun_rotation = 0.0

    links.new(sky.outputs["Color"], background.inputs["Color"])
    links.new(background.outputs["Background"], output.inputs["Surface"])


def render_image():
    scene = bpy.context.scene
    file_descriptor, filepath = tempfile.mkstemp(suffix=".exr")
    os.close(file_descriptor)

    scene.render.image_settings.file_format = "OPEN_EXR"
    scene.render.image_settings.color_mode = "RGBA"
    scene.render.image_settings.color_depth = "32"
    scene.render.filepath = filepath

    bpy.ops.render.render(write_still=False)
    bpy.data.images["Render Result"].save_render(filepath)

    image = bpy.data.images.load(filepath, check_existing=False)
    try:
        pixels = list(image.pixels[:])
        width = image.size[0]
        height = image.size[1]
    finally:
        bpy.data.images.remove(image)
        if os.path.exists(filepath):
            os.remove(filepath)

    return pixels, width, height


def sample_world_point(pixels, width, height, world_x, world_y):
    x_ratio = (world_x / ORTHO_SCALE) + 0.5
    y_ratio = (world_y / ORTHO_SCALE) + 0.5
    x = min(width - 1, max(0, int(width * x_ratio)))
    y = min(height - 1, max(0, int(height * y_ratio)))
    index = (y * width + x) * 4
    return list(pixels[index:index + 4])


def build_scene(output_name, with_light=True, with_blocker=False, world_mode="black"):
    clear_scene()
    configure_scene()
    if world_mode == "sky":
        configure_world_sky()
    make_camera()
    make_plane(make_shader_info_material(f"{output_name}Material", output_name))
    if with_blocker:
        make_blocker()
    if with_light:
        make_light()


def build_self_shadow_scene(output_name):
    clear_scene()
    configure_scene()
    make_camera()
    make_self_shadow_caster(make_shader_info_material(f"{output_name}SelfCasterMaterial", output_name))
    make_light()


def assert_ambient_only_matches_combined_outputs():
    build_scene("Ambient Lighting", with_light=False)
    bpy.context.scene.world.color = (0.2, 0.35, 0.5)
    tree = bpy.data.objects["ShaderInfoPlane"].active_material.node_tree
    info = find_node(tree, "ShaderNodeShaderInfo")
    emission = find_node(tree, "ShaderNodeEmission")
    standalone = sample_world_point(*render_image(), 0.0, 0.0)

    # Shadow is one without lights. Consuming it switches back to the full light evaluator.
    multiply = tree.nodes.new("ShaderNodeMixRGB")
    multiply.blend_type = "MULTIPLY"
    multiply.inputs[0].default_value = 1.0
    tree.links.new(info.outputs["Ambient Lighting"], multiply.inputs[1])
    tree.links.new(info.outputs["Shadow"], multiply.inputs[2])
    tree.links.new(multiply.outputs[0], emission.inputs["Color"])
    combined = sample_world_point(*render_image(), 0.0, 0.0)
    assert min(standalone[:3]) > 0.01, standalone
    assert max(abs(a - b) for a, b in zip(standalone[:3], combined[:3])) < 0.002, (
        standalone, combined
    )


def assert_diffuse_response():
    build_scene("Diffuse Shading", with_light=True, with_blocker=False)
    lit_pixels, lit_width, lit_height = render_image()
    lit = sample_world_point(lit_pixels, lit_width, lit_height, 0.0, 0.0)

    build_scene("Diffuse Shading", with_light=False, with_blocker=False)
    dark_pixels, dark_width, dark_height = render_image()
    unlit = sample_world_point(dark_pixels, dark_width, dark_height, 0.0, 0.0)

    assert lit[0] > unlit[0] + 0.2, f"Diffuse shading should react to light, got lit={lit} unlit={unlit}"
    assert lit[0] > 0.2, f"Diffuse shading should not stay black under direct light, got {lit}"


def assert_light_shader_output_response():
    build_scene("Diffuse Shading", with_light=True, with_blocker=False)
    configure_light_shader_output(bpy.data.objects["ShaderInfoPoint"], (1.0, 0.0, 0.0, 1.0))
    red_pixels, red_width, red_height = render_image()
    red = sample_world_point(red_pixels, red_width, red_height, 0.0, 0.0)

    build_scene("Diffuse Shading", with_light=True, with_blocker=False)
    configure_light_shader_output(
        bpy.data.objects["ShaderInfoPoint"], (1.0, 1.0, 1.0, 1.0), attenuation=0.2
    )
    dim_pixels, dim_width, dim_height = render_image()
    dim = sample_world_point(dim_pixels, dim_width, dim_height, 0.0, 0.0)

    assert red[0] > 1.0e-5, f"Shader Info should receive custom light color, got {red}"
    assert red[1] < red[0] * 0.2 + 1.0e-6 and red[2] < red[0] * 0.2 + 1.0e-6, (
        f"Shader Info should apply custom light color to diffuse output, got {red}"
    )
    assert dim[0] < red[0] * 0.45, (
        f"Shader Info should apply custom light attenuation, got red={red} dim={dim}"
    )


def assert_light_shader_output_texture_response():
    build_scene("Diffuse Shading", with_light=True, with_blocker=False)
    configure_light_shader_output_default_attenuation(
        bpy.data.objects["ShaderInfoPoint"], (1.0, 0.0, 0.0, 1.0)
    )
    pixels, width, height = render_image()
    color = sample_world_point(pixels, width, height, 0.0, 0.0)

    assert color[0] > 1.0e-7, (
        f"Shader Info should read point-dependent Light Shader Output, got {color}"
    )
    assert color[1] < color[0] * 0.2 + 1.0e-6 and color[2] < color[0] * 0.2 + 1.0e-6, (
        f"Shader Info should apply point-dependent custom color, got {color}"
    )


def assert_unshadowed_response(output_name, min_value=0.2, tolerance=0.05):
    build_scene(output_name, with_light=True, with_blocker=True)
    blocked_pixels, blocked_width, blocked_height = render_image()
    blocked = sample_world_point(blocked_pixels, blocked_width, blocked_height, 1.4, 0.0)

    build_scene(output_name, with_light=True, with_blocker=False)
    clear_pixels, clear_width, clear_height = render_image()
    unblocked = sample_world_point(clear_pixels, clear_width, clear_height, 1.4, 0.0)

    assert unblocked[0] > min_value, (
        f"{output_name} should produce visible lighting without the blocker, got {unblocked}"
    )
    assert blocked[0] > min_value, (
        f"{output_name} should remain lit even in the blocker region, got {blocked}"
    )
    assert abs(blocked[0] - unblocked[0]) < tolerance, (
        f"{output_name} should ignore shadowing, got blocked={blocked} unblocked={unblocked}"
    )


def assert_shadow_response(output_name):
    build_scene(output_name, with_light=True, with_blocker=True)
    pixels, width, height = render_image()
    shadowed = sample_world_point(pixels, width, height, 1.4, 0.0)
    lit = sample_world_point(pixels, width, height, -1.4, 0.0)

    build_scene(output_name, with_light=True, with_blocker=False)
    clear_pixels, clear_width, clear_height = render_image()
    unblocked = sample_world_point(clear_pixels, clear_width, clear_height, 1.4, 0.0)

    assert lit[0] > 0.9, f"{output_name} should stay bright on lit region, got {lit}"
    assert unblocked[0] > 0.9, f"{output_name} should stay bright without blocker, got {unblocked}"
    assert shadowed[0] < lit[0] - 0.35, (
        f"{output_name} should darken in shadow, got shadowed={shadowed} lit={lit}"
    )
    assert shadowed[0] < unblocked[0] - 0.35, (
        f"{output_name} should darken with blocker, got shadowed={shadowed} unblocked={unblocked}"
    )


def assert_shadow_ignores_light_falloff():
    build_scene("Shadow", with_light=True, with_blocker=False)
    light = bpy.data.objects["ShaderInfoPoint"].data
    light.use_custom_distance = True
    light.cutoff_distance = 6.0
    pixels, width, height = render_image()
    clear_values = [sample_world_point(pixels, width, height, x, 0.0)[0] for x in (-2.0, 0.0, 2.0)]
    assert all(value > 0.999 for value in clear_values), clear_values


def assert_self_and_cast_shadow_classification():
    build_self_shadow_scene("Self Shadow")
    self_pixels, self_width, self_height = render_image()
    self_shadowed = sample_world_point(self_pixels, self_width, self_height, 1.4, 0.0)
    self_lit = sample_world_point(self_pixels, self_width, self_height, -1.4, 0.0)

    build_self_shadow_scene("Cast Shadow")
    self_cast_pixels, self_cast_width, self_cast_height = render_image()
    self_cast_shadowed = sample_world_point(
        self_cast_pixels, self_cast_width, self_cast_height, 1.4, 0.0
    )
    self_cast_lit = sample_world_point(
        self_cast_pixels, self_cast_width, self_cast_height, -1.4, 0.0
    )

    build_scene("Self Shadow", with_light=True, with_blocker=True)
    cast_self_pixels, cast_self_width, cast_self_height = render_image()
    cast_self_shadowed = sample_world_point(
        cast_self_pixels, cast_self_width, cast_self_height, 1.4, 0.0
    )
    cast_self_lit = sample_world_point(cast_self_pixels, cast_self_width, cast_self_height, -1.4, 0.0)

    build_scene("Cast Shadow", with_light=True, with_blocker=True)
    cast_pixels, cast_width, cast_height = render_image()
    cast_shadowed = sample_world_point(cast_pixels, cast_width, cast_height, 1.4, 0.0)
    cast_lit = sample_world_point(cast_pixels, cast_width, cast_height, -1.4, 0.0)

    assert self_lit[0] > 0.9, f"Self Shadow should stay bright outside self-shadow, got {self_lit}"
    assert self_shadowed[0] < self_lit[0] - 0.35, (
        "Self Shadow should darken when the caster and receiver are the same object, "
        f"got shadowed={self_shadowed} lit={self_lit}"
    )
    assert self_cast_shadowed[0] > 0.8, (
        "Cast Shadow should ignore same-object self-shadow, "
        f"got shadowed={self_cast_shadowed} lit={self_cast_lit}"
    )
    assert abs(self_cast_shadowed[0] - self_cast_lit[0]) < 0.1, (
        "Cast Shadow should remain stable in the same-object self-shadow region, "
        f"got shadowed={self_cast_shadowed} lit={self_cast_lit}"
    )

    assert cast_lit[0] > 0.9, f"Cast Shadow should stay bright outside cast shadow, got {cast_lit}"
    assert cast_shadowed[0] < cast_lit[0] - 0.35, (
        "Cast Shadow should darken when a different object casts the shadow, "
        f"got shadowed={cast_shadowed} lit={cast_lit}"
    )
    assert cast_self_shadowed[0] > 0.8, (
        "Self Shadow should ignore different-object cast shadow, "
        f"got shadowed={cast_self_shadowed} lit={cast_self_lit}"
    )
    assert abs(cast_self_shadowed[0] - cast_self_lit[0]) < 0.1, (
        "Self Shadow should remain stable in the different-object cast-shadow region, "
        f"got shadowed={cast_self_shadowed} lit={cast_self_lit}"
    )


def assert_no_light_value(output_name, expected=0.0):
    build_scene(output_name, with_light=False, with_blocker=False)
    pixels, width, height = render_image()
    center = sample_world_point(pixels, width, height, 0.0, 0.0)
    assert abs(center[0] - expected) < 0.05, (
        f"{output_name} should output {expected} without scene lights, got {center}"
    )


def assert_world_sun_value(output_name, expected=0.0):
    build_scene(output_name, with_light=False, with_blocker=False, world_mode="sky")
    pixels, width, height = render_image()
    center = sample_world_point(pixels, width, height, 0.0, 0.0)
    assert abs(center[0] - expected) < 0.05, (
        f"{output_name} should output {expected} with only an Eevee world sun, got {center}"
    )


def assert_half_lambert_lifts_negative_ndotl():
    clear_scene()
    configure_scene()
    make_camera()
    make_plane(
        make_shader_info_material_with_normal(
            "HalfLambertNegativeNdotLMaterial",
            "Half-Lambert Factor",
            (1.0, 0.0, 0.0),
        )
    )
    make_centered_point_light()
    half_pixels, half_width, half_height = render_image()
    half_value = sample_world_point(half_pixels, half_width, half_height, 0.0, 0.0)

    clear_scene()
    configure_scene()
    make_camera()
    make_plane(
        make_shader_info_material_with_normal(
            "DiffuseNegativeNdotLMaterial",
            "Diffuse Shading",
            (1.0, 0.0, 0.0),
        )
    )
    make_centered_point_light()
    diffuse_pixels, diffuse_width, diffuse_height = render_image()
    diffuse_value = sample_world_point(diffuse_pixels, diffuse_width, diffuse_height, 0.0, 0.0)

    assert half_value[0] > 0.1, (
        f"Half-Lambert should stay above black for negative NdotL, got {half_value}"
    )
    assert diffuse_value[0] < 0.05, (
        f"Diffuse Shading should stay near black for negative NdotL, got {diffuse_value}"
    )


def assert_half_lambert_gradient_on_sphere():
    clear_scene()
    configure_scene()
    make_camera()
    make_sphere(make_shader_info_material("HalfLambertSphereMaterial", "Half-Lambert Factor"))
    make_light()

    pixels, width, height = render_image()
    bright_side = sample_world_point(pixels, width, height, -1.0, 0.0)
    center = sample_world_point(pixels, width, height, 0.0, 0.0)
    dark_side = sample_world_point(pixels, width, height, 1.0, 0.0)

    assert bright_side[0] > center[0] > dark_side[0], (
        "Half-Lambert should form a smooth light-to-dark gradient across the sphere, "
        f"got bright={bright_side} center={center} dark={dark_side}"
    )
    assert dark_side[0] > 0.1, (
        f"Half-Lambert dark side should stay above black unless fully opposite, got {dark_side}"
    )


def assert_half_lambert_point_gradient_on_plane():
    clear_scene()
    configure_scene()
    make_camera()
    make_plane(make_shader_info_material("HalfLambertPlaneMaterial", "Half-Lambert Factor"))
    make_light()

    pixels, width, height = render_image()
    bright_side = sample_world_point(pixels, width, height, -2.0, 0.0)
    upper_mid = sample_world_point(pixels, width, height, -1.0, 0.0)
    center = sample_world_point(pixels, width, height, 0.0, 0.0)
    lower_mid = sample_world_point(pixels, width, height, 1.0, 0.0)
    dark_side = sample_world_point(pixels, width, height, 2.0, 0.0)

    assert dark_side[0] < lower_mid[0] < center[0] < upper_mid[0] < bright_side[0], (
        "Half-Lambert Factor under a single point light should stay as a smooth local-light "
        f"falloff, got dark={dark_side} lower_mid={lower_mid} center={center} "
        f"upper_mid={upper_mid} bright={bright_side}"
    )


def assert_diffuse_sun_gradient_on_sphere():
    clear_scene()
    configure_scene()
    make_camera()
    make_sphere(make_shader_info_material("DiffuseSunSphereMaterial", "Diffuse Shading"))
    make_sun_light()

    pixels, width, height = render_image()
    dark_side = sample_world_point(pixels, width, height, -1.0, 0.0)
    lower_mid = sample_world_point(pixels, width, height, -0.5, 0.0)
    center = sample_world_point(pixels, width, height, 0.0, 0.0)
    upper_mid = sample_world_point(pixels, width, height, 0.5, 0.0)
    bright_side = sample_world_point(pixels, width, height, 1.0, 0.0)

    assert 0.0 <= dark_side[0] < lower_mid[0] < center[0] < upper_mid[0] < bright_side[0], (
        "Diffuse Shading under a single Sun light should stay as a smooth Goo-style gradient, "
        f"got dark={dark_side} lower_mid={lower_mid} center={center} "
        f"upper_mid={upper_mid} bright={bright_side}"
    )


def assert_diffuse_point_gradient_on_plane():
    clear_scene()
    configure_scene()
    make_camera()
    make_plane(make_shader_info_material("DiffusePointPlaneMaterial", "Diffuse Shading"))
    make_light()

    pixels, width, height = render_image()
    bright_side = sample_world_point(pixels, width, height, -2.0, 0.0)
    upper_mid = sample_world_point(pixels, width, height, -1.0, 0.0)
    center = sample_world_point(pixels, width, height, 0.0, 0.0)
    lower_mid = sample_world_point(pixels, width, height, 1.0, 0.0)
    dark_side = sample_world_point(pixels, width, height, 2.0, 0.0)

    assert dark_side[0] < lower_mid[0] < center[0] < upper_mid[0] < bright_side[0], (
        "Diffuse Shading under a single point light should stay as a smooth local-light falloff, "
        f"got dark={dark_side} lower_mid={lower_mid} center={center} "
        f"upper_mid={upper_mid} bright={bright_side}"
    )


def assert_blinn_phong_gradient_on_sphere():
    clear_scene()
    configure_scene()
    make_camera()
    make_sphere(make_shader_info_material("BlinnPhongSphereMaterial", "Blinn-Phong Factor"))
    make_light()

    pixels, width, height = render_image()
    bright_side = sample_world_point(pixels, width, height, -1.0, 0.0)
    dark_side = sample_world_point(pixels, width, height, 1.0, 0.0)

    assert bright_side[0] > dark_side[0] + 0.1, (
        "Blinn-Phong Factor should concentrate toward the lit side of the sphere, "
        f"got bright={bright_side} dark={dark_side}"
    )


def assert_blinn_phong_point_gradient_on_plane():
    clear_scene()
    configure_scene()
    make_camera()
    make_plane(make_shader_info_material("BlinnPhongPlaneMaterial", "Blinn-Phong Factor"))
    make_light()

    pixels, width, height = render_image()
    bright_side = sample_world_point(pixels, width, height, -2.0, 0.0)
    upper_mid = sample_world_point(pixels, width, height, -1.0, 0.0)
    center = sample_world_point(pixels, width, height, 0.0, 0.0)
    lower_mid = sample_world_point(pixels, width, height, 1.0, 0.0)
    dark_side = sample_world_point(pixels, width, height, 2.0, 0.0)

    assert dark_side[0] < lower_mid[0] < center[0] < upper_mid[0] < bright_side[0], (
        "Blinn-Phong Factor under a single point light should stay as a smooth local-light "
        f"falloff, got dark={dark_side} lower_mid={lower_mid} center={center} "
        f"upper_mid={upper_mid} bright={bright_side}"
    )


def make_shader_info_multiply_material(name, shadow_socket):
    material = bpy.data.materials.new(name)
    material.use_nodes = True

    nodes = material.node_tree.nodes
    links = material.node_tree.links
    nodes.clear()

    output = nodes.new("ShaderNodeOutputMaterial")
    emission = nodes.new("ShaderNodeEmission")
    emission.inputs["Strength"].default_value = 1.0
    shader_info = nodes.new("ShaderNodeShaderInfo")
    multiply = nodes.new("ShaderNodeMix")
    multiply.data_type = "RGBA"
    multiply.blend_type = "MULTIPLY"
    multiply.clamp_result = False
    multiply.clamp_factor = True
    multiply.inputs["Factor"].default_value = 1.0

    links.new(shader_info.outputs["Diffuse Shading"], multiply.inputs["A"])
    links.new(shader_info.outputs[shadow_socket], multiply.inputs["B"])
    links.new(multiply.outputs["Result"], emission.inputs["Color"])
    links.new(emission.outputs["Emission"], output.inputs["Surface"])
    return material


def make_white_diffuse_material(name):
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    nodes = material.node_tree.nodes
    links = material.node_tree.links
    nodes.clear()
    output = nodes.new("ShaderNodeOutputMaterial")
    diffuse = nodes.new("ShaderNodeBsdfDiffuse")
    diffuse.inputs["Color"].default_value = (1.0, 1.0, 1.0, 1.0)
    links.new(diffuse.outputs["BSDF"], output.inputs["Surface"])
    return material


def assert_multilight_diffuse_energy_shadow_weighting():
    """Verify multi-light Shadow weights follow actual diffuse irradiance, not shape radiance."""
    clear_scene()
    configure_scene()
    make_camera()

    # Large-radius bright POINT light vs smaller weaker further AREA light.
    # Old shape_power weighting inverted their weights (~24% vs ~76%).
    point_data = bpy.data.lights.new("EnergyPoint", type="POINT")
    point_data.energy = 150.0
    point_data.shadow_soft_size = 1.0
    point_data.use_shadow = True
    point = bpy.data.objects.new("EnergyPoint", point_data)
    point.location = (-1.5, 0.0, 1.8)
    bpy.context.scene.collection.objects.link(point)

    area_data = bpy.data.lights.new("EnergyArea", type="AREA")
    area_data.energy = 35.0
    area_data.size = 1.0
    area_data.use_shadow = True
    area = bpy.data.objects.new("EnergyArea", area_data)
    area.location = (2.6, 0.0, 1.8)
    area.rotation_euler = (0.0, -0.78539816339, 0.0)
    bpy.context.scene.collection.objects.link(area)

    # Block the point light at (0.0, 0.0, 0.0) while leaving the area light unblocked.
    bpy.ops.mesh.primitive_cube_add(size=1.0, location=(-0.75, 0.0, 0.9))
    blocker = bpy.context.active_object
    blocker.scale = (0.25, 1.5, 0.35)

    si_mat = make_shader_info_multiply_material("MultiLightSI", "Shadow")
    bsdf_mat = make_white_diffuse_material("MultiLightBSDF")
    plane = make_plane(si_mat)

    si_pixels, w, h = render_image()
    si_blocked = sample_world_point(si_pixels, w, h, 0.0, 0.0)
    si_lit = sample_world_point(si_pixels, w, h, -1.8, 0.0)

    plane.data.materials[0] = bsdf_mat
    bsdf_pixels, w, h = render_image()
    bsdf_blocked = sample_world_point(bsdf_pixels, w, h, 0.0, 0.0)
    bsdf_lit = sample_world_point(bsdf_pixels, w, h, -1.8, 0.0)

    assert bsdf_blocked[0] < bsdf_lit[0] * 0.5, (
        f"Expected point light to dominate irradiance, got bsdf_blocked={bsdf_blocked} bsdf_lit={bsdf_lit}"
    )
    assert max(abs(a - b) for a, b in zip(si_blocked[:3], bsdf_blocked[:3])) < 0.02, (
        f"Shader Info (Diffuse * Shadow) should match Diffuse BSDF in blocked region, "
        f"got si={si_blocked} bsdf={bsdf_blocked}"
    )
    assert max(abs(a - b) for a, b in zip(si_lit[:3], bsdf_lit[:3])) < 0.02, (
        f"Shader Info (Diffuse * Shadow) should match Diffuse BSDF in lit region, "
        f"got si={si_lit} bsdf={bsdf_lit}"
    )


def assert_colored_lights_shadow_color_matches_diffuse_bsdf():
    """Verify Diffuse Shading * Shadow Color reconstructs colored shadows and avoids green umbra."""
    clear_scene()
    configure_scene()
    make_camera()

    red_data = bpy.data.lights.new("RedPoint", type="POINT")
    red_data.color = (1.0, 0.1, 0.05)
    red_data.energy = 80.0
    red_data.shadow_soft_size = 0.05
    red_data.use_shadow = True
    red = bpy.data.objects.new("RedPoint", red_data)
    red.location = (-2.2, 0.0, 2.2)
    bpy.context.scene.collection.objects.link(red)

    blue_data = bpy.data.lights.new("BluePoint", type="POINT")
    blue_data.color = (0.05, 0.3, 1.0)
    blue_data.energy = 80.0
    blue_data.shadow_soft_size = 0.05
    blue_data.use_shadow = True
    blue = bpy.data.objects.new("BluePoint", blue_data)
    blue.location = (2.2, 0.0, 2.2)
    bpy.context.scene.collection.objects.link(blue)

    # Small cube casts red-blocked (blue shadow) at +x and blue-blocked (red shadow) at -x.
    # Tall/wide blocker around origin yields a dark umbra where both lights are occluded.
    bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0.0, 0.0, 0.55))
    blocker = bpy.context.active_object
    blocker.scale = (0.8, 1.5, 0.55)

    # Hide blocker from camera rays so (0, 0) reads the ground plane umbra under the cube.
    blocker.visible_camera = False
    si_mat = make_shader_info_multiply_material("ColoredSI", "Shadow")
    sc_mat = make_shader_info_material("ColoredShadowColor", "Shadow")
    bsdf_mat = make_white_diffuse_material("ColoredBSDF")
    plane = make_plane(si_mat)

    si_pixels, w, h = render_image()
    plane.data.materials[0] = bsdf_mat
    bsdf_pixels, w, h = render_image()
    plane.data.materials[0] = sc_mat
    sc_pixels, w, h = render_image()

    # Sample: red-blocked (+1.1, 0), blue-blocked (-1.1, 0), lit (0, 2.4), umbra (0, 0)
    samples = {
        "blue_shadow": (1.1, 0.0),
        "red_shadow": (-1.1, 0.0),
        "lit": (0.0, 2.4),
        "umbra": (0.0, 0.0),
    }
    for label, (wx, wy) in samples.items():
        si = sample_world_point(si_pixels, w, h, wx, wy)
        bsdf = sample_world_point(bsdf_pixels, w, h, wx, wy)
        assert max(abs(a - b) for a, b in zip(si[:3], bsdf[:3])) < 0.02, (
            f"Colored shadow mismatch at {label}: si={si} bsdf={bsdf}"
        )

    blue_shadow = sample_world_point(si_pixels, w, h, 1.1, 0.0)
    red_shadow = sample_world_point(si_pixels, w, h, -1.1, 0.0)
    assert blue_shadow[2] > blue_shadow[0] * 3.0, f"Expected blue shadow, got {blue_shadow}"
    assert red_shadow[0] > red_shadow[2] * 3.0, f"Expected red shadow, got {red_shadow}"

    # Verify umbra Shadow Color falls back to scalar shadow (~0) instead of green (0, 1, 0).
    sc_umbra = sample_world_point(sc_pixels, w, h, 0.0, 0.0)
    assert max(sc_umbra[:3]) < 0.05, f"Expected dark neutral Shadow Color in umbra, got {sc_umbra}"


assert hasattr(bpy.types, "ShaderNodeShaderInfo"), "ShaderNodeShaderInfo is not registered"

assert_ambient_only_matches_combined_outputs()
assert_diffuse_response()
assert_light_shader_output_response()
assert_light_shader_output_texture_response()
assert_diffuse_sun_gradient_on_sphere()
assert_diffuse_point_gradient_on_plane()
assert_unshadowed_response("Diffuse Shading", min_value=0.2, tolerance=0.05)
assert_no_light_value("Diffuse Shading")
assert_world_sun_value("Diffuse Shading")
assert_unshadowed_response("Half-Lambert Factor", min_value=0.2, tolerance=0.05)
assert_half_lambert_lifts_negative_ndotl()
assert_half_lambert_gradient_on_sphere()
assert_half_lambert_point_gradient_on_plane()
assert_unshadowed_response("Blinn-Phong Factor", min_value=0.05, tolerance=0.08)
assert_blinn_phong_gradient_on_sphere()
assert_blinn_phong_point_gradient_on_plane()
assert_shadow_response("Shadow")
assert_shadow_ignores_light_falloff()
assert_self_and_cast_shadow_classification()
assert_multilight_diffuse_energy_shadow_weighting()
assert_colored_lights_shadow_color_matches_diffuse_bsdf()
assert_no_light_value("Blinn-Phong Factor")
assert_no_light_value("Shadow", expected=1.0)
assert_no_light_value("Half-Lambert Factor")
assert_world_sun_value("Blinn-Phong Factor")
assert_world_sun_value("Shadow", expected=1.0)
assert_world_sun_value("Half-Lambert Factor")
