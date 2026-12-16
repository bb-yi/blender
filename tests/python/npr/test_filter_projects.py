# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Build four self-contained Filter Graph projects and verify their saved render results."""

import math
from pathlib import Path
import random
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from filter_graph_test_utils import new_filter_graph, refresh_tree
from material_compat_test_utils import bpy, glsl, OUT, render, scene


def node(tree, kind, x, y, label=''):
    n = tree.nodes.new(kind)
    n.location = (x, y)
    n.label = label
    n.select = False
    return n


def source_scene():
    s, _, sky = scene()
    s.render.resolution_x, s.render.resolution_y = 960, 540
    bpy.context.preferences.filepaths.save_version = 0
    for area in bpy.context.screen.areas:
        if area.type == 'VIEW_3D':
            area.spaces.active.region_3d.view_perspective = 'CAMERA'
            area.spaces.active.overlay.show_overlays = False
    s.camera.data.ortho_scale = 2
    sky.inputs['Color'].default_value = (.94, .84, .67, 1)
    rng = random.Random(211)
    brush = bpy.context.view_layer.aovs.add()
    brush.name = 'Brush Direction'
    brush.type = 'COLOR'
    colors = {}

    def polygon(name, points, z, color):
        mesh = bpy.data.meshes.new(name)
        mesh.from_pydata([(x, y, z) for x, y in points], [], [list(range(len(points)))])
        mesh.update()
        obj = bpy.data.objects.new(name, mesh)
        s.collection.objects.link(obj)
        if color not in colors:
            mat = bpy.data.materials.new(name)
            t = mat.node_tree
            t.nodes.clear()
            out = node(t, 'ShaderNodeOutputMaterial', 310, 40)
            emit = node(t, 'ShaderNodeEmission', 20, 40)
            emit.inputs[0].default_value = (*color, 1)
            t.links.new(emit.outputs[0], out.inputs[0])
            if name == 'Sun':
                aov = node(t, 'ShaderNodeOutputAOV', 310, -210)
                aov.aov_name = brush.name
                coords = node(t, 'ShaderNodeTexCoord', 20, -210)
                t.links.new(coords.outputs['Generated'], aov.inputs['Color'])
            colors[color] = mat
        obj.data.materials.append(colors[color])
        return obj

    sun = polygon('Sun', [(.32 + .235 * math.cos(t), .186 + .235 * math.sin(t))
                          for t in np.linspace(0, 2 * math.pi, 144, endpoint=False)],
                  .03, (.88, .189, .076))
    for i, color in enumerate([(.60, .61, .51), (.32, .49, .45), (.127, .32, .32)]):
        points = [(-1.1, -.65)]
        for j in range(161):
            x = j * 2.2 / 160 - 1.1
            y = .156 - .122 * i + .10 * math.sin(5 * x + i) + .042 * math.sin(14 * x - i)
            y += .11 * abs(x) - .19 * math.exp(-((x - .25) ** 2) * 7) + rng.uniform(-.01, .01)
            points.append((x, y))
        polygon(f'Ridge {i}', points + [(1.1, -.65)], .08 + i * .035, color)
    polygon('Water', [(-1.1, -.162), (1.1, -.162), (1.1, -.65), (-1.1, -.65)],
            .20, (.56, .67, .58))
    for j in range(60):
        y = rng.uniform(-.56, -.18)
        x = rng.uniform(-1, 1)
        length = rng.uniform(.016, .128)
        color = (.96, .65, .34) if abs(x - .32) < .19 else (.77, .77, .61)
        polygon('Reflection', [(x, y), (x + length, y), (x + length * .4, y + .006)],
                .21 + j * .0002, color)
    ink = (.022, .094, .103)
    for j in range(14):
        x = rng.uniform(-1.02, -.48)
        h = rng.uniform(.14, .56) * (1 - (x + 1) * .65)
        y = -.32 + rng.uniform(-.04, .02)
        for k in range(4):
            w = h * (.19 - k * .027)
            base = y + k * h * .16
            polygon('Pine', [(x - w, base), (x, base + h * .55), (x + w, base),
                             (x, base + h * .029)], .3 + j * .012 + k * .002, ink)
    polygon('Bank', [(-1.08, -.21), (-.71, -.245), (-.45, -.28), (-.23, -.346),
                     (-.41, -.376), (-1.05, -.492)], .52, ink)
    for i in range(6):
        x, y = rng.uniform(-.35, .09), rng.uniform(.29, .474)
        polygon('Swift', [(x - .04, y + .013), (x - .018, y + .013), (x, y),
                          (x + .015, y + .022), (x + .042, y + .024), (x + .015, y + .016),
                          (x, y - .012), (x - .019, y + .007)], .57 + i * .01, ink)
    graph = new_filter_graph(s)
    source = node(graph, 'EeveeFilterGraphNodeSceneColor', -900, 310)
    stage = node(graph, 'EeveeFilterGraphNodeStageOutput', 970, 310)
    stage.execution_stage = 'BEFORE_COMPOSITE'
    stage.is_active_output = True
    return graph, source, stage, sun


def material(name, items=(), image=True):
    mat = bpy.data.materials.new(name)
    mat.eevee_domain = 'FILTER'
    t = mat.node_tree
    t.nodes.clear()
    inputs = node(t, 'ShaderNodeFilterGraphInput', -1140, 160) if image else None
    for label, kind in items:
        item = inputs.interface_items.new(label)
        item.socket_type = kind
    output = node(t, 'ShaderNodeOutputFilter', 640, 160)
    output.inputs['Alpha'].default_value = 1
    refresh_tree(t)
    return mat, inputs, output


def shader(t, name, code, x, y, **sockets):
    fn = glsl(t, code, name)
    fn.location = (x, y)
    fn.width = 235
    for key, socket in sockets.items():
        t.links.new(socket, fn.inputs[key])
    return fn.outputs['Result']


def sample(t, source, x, y, offset=None, mode='PIXEL'):
    n = node(t, 'ShaderNodeNPR_ImageSample', x, y)
    n.offset_type = mode
    t.links.new(source, n.inputs[0])
    if offset is not None:
        t.links.new(offset, n.inputs[1])
    return n.outputs['Color']


def run_pass(graph, mat, x, y, **settings):
    n = node(graph, 'EeveeFilterGraphNodeFilterMaterial', x, y)
    n.material = mat
    n.width = 230
    refresh_tree(graph)
    for name, value in settings.items():
        if isinstance(value, bpy.types.NodeSocket):
            graph.links.new(value, n.inputs[name])
        else:
            n.inputs[name].default_value = value
    return n


def gaussian(graph, source, stage, sun):
    mat, params, out = material('Gaussian Blur', [('Radius', 'FLOAT'), ('Direction', 'VECTOR')])
    t = mat.node_tree
    taps = {}
    for i, name in enumerate(['a', 'b', 'c', 'd', 'e']):
        y = 530 - 210 * i
        mul = node(t, 'ShaderNodeMath', -872, y)
        mul.operation = 'MULTIPLY'
        mul.inputs[1].default_value = (i - 2) * .5
        t.links.new(params.outputs['Radius'], mul.inputs[0])
        scale = node(t, 'ShaderNodeVectorMath', -635, y)
        scale.operation = 'SCALE'
        t.links.new(params.outputs['Direction'], scale.inputs[0])
        t.links.new(mul.outputs[0], scale.inputs['Scale'])
        taps[name] = sample(t, params.outputs['Image'], -352, y, scale.outputs[0])
    result = shader(t, 'gaussian', """
vec4 gaussian(vec4 a, vec4 b, vec4 c, vec4 d, vec4 e) {
  return (a + e + 4.0 * (b + d) + 6.0 * c) / 16.0;
}
""", 150, 190, **taps)
    t.links.new(result, out.inputs['Color'])
    radius = node(graph, 'ShaderNodeValue', -860, -60, 'Horizontal radius')
    radius.outputs[0].default_value = 5
    first = run_pass(graph, mat, -385, 310, Image=source.outputs[0],
                     Direction=(1, 0, 0), Radius=radius.outputs[0])
    second = run_pass(graph, mat, 50, 310, Image=first.outputs[0],
                      Direction=(0, 1, 0), Radius=4)
    second.inputs['Radius'].keyframe_insert('default_value', frame=1)
    second.inputs['Radius'].default_value = 11
    second.inputs['Radius'].keyframe_insert('default_value', frame=40)
    bpy.context.scene.frame_set(1)
    stage.location.x = 470
    graph.links.new(second.outputs[0], stage.inputs[0])


def distance(graph, sun):
    mask = node(graph, 'ShaderNodeFilterObjectMask', -900, -210, 'Sun')
    mask.object = sun
    sdf = node(graph, 'EeveeFilterGraphNodeMaskToSDF', -610, -180)
    graph.links.new(mask.outputs[0], sdf.inputs['Mask'])
    return sdf


def outlines(graph, source, stage, sun):
    sdf = distance(graph, sun)
    field = node(graph, 'EeveeFilterGraphNodeAOVInput', -610, -480)
    field.aov_name = 'Brush Direction'
    projection = node(graph, 'EeveeFilterGraphNodeWarp', -280, -295, 'Boundary color')
    projection.mode = 'UV'
    graph.links.new(field.outputs['Color'], projection.inputs['Image'])
    graph.links.new(sdf.outputs['Nearest UV'], projection.inputs['Field'])
    gradient = node(graph, 'EeveeFilterGraphNodeGradient', -280, -30)
    graph.links.new(sdf.outputs['Distance'], gradient.inputs['Image'])
    mat, params, out = material('Contour', [('SDF', 'IMAGE'), ('Field', 'IMAGE'), ('Gradient', 'IMAGE'),
                                            ('Inner', 'FLOAT'), ('Outer', 'FLOAT'),
                                            ('Offset', 'FLOAT'), ('Strokes', 'FLOAT')])
    t = mat.node_tree
    inp = params.outputs
    probe = node(t, 'ShaderNodeSeparateXYZ', -520, 510)
    t.links.new(sample(t, inp['SDF'], -820, 510), probe.inputs[0])
    unit = node(t, 'ShaderNodeVectorMath', -670, 10, 'Contour normal')
    unit.operation = 'NORMALIZE'
    t.links.new(sample(t, inp['Gradient'], -900, 10), unit.inputs[0])
    direction = unit.outputs[0]
    shift = node(t, 'ShaderNodeVectorMath', -455, 22, 'Normal offset')
    shift.operation = 'SCALE'
    t.links.new(direction, shift.inputs[0])
    t.links.new(inp['Offset'], shift.inputs['Scale'])
    shifted = sample(t, inp['Image'], -231, 22, shift.outputs[0])
    color = shader(t, 'contour', """
vec4 contour(vec4 base, vec4 shifted, float dist, vec3 normal, vec4 field,
             float insideWidth, float outsideWidth, float offsetPixels, float strokes) {
  vec2 tangent = vec2(-normal.y, normal.x);
  float width = 0.68 + 0.32 * abs(tangent.x);
  float influence = 1.0 - smoothstep(abs(offsetPixels) + 1.0, abs(offsetPixels) + 3.0, abs(dist));
  base = mix(base, shifted, influence);
  dist += offsetPixels;
  float edge = smoothstep(-insideWidth * width - 1.0, -insideWidth * width, dist);
  edge *= 1.0 - smoothstep(outsideWidth * width, outsideWidth * width + 1.0, dist);
  vec3 ink = mix(vec3(0.17,0.042,0.021), vec3(0.98,0.64,0.22), field.r);
  float along = dot(tangent.xy, field.xy);
  float bristles = smoothstep(0.25, 0.85, abs(sin(1.8 * dist + 2.0 * along)));
  edge *= mix(1.0, bristles, clamp(strokes, 0.0, 1.0));
  return vec4(mix(base.rgb, ink, edge), 1.0);
}
""", 115, 130, base=sample(t, inp['Image'], -355, 298), shifted=shifted, dist=probe.outputs[0],
                   normal=direction, field=sample(t, inp['Field'], -355, -222),
                   insideWidth=inp['Inner'], outsideWidth=inp['Outer'],
                   offsetPixels=inp['Offset'], strokes=inp['Strokes'])
    t.links.new(color, out.inputs['Color'])
    outline = run_pass(graph, mat, 205, 310, Image=source.outputs[0], SDF=sdf.outputs['Distance'],
                       Gradient=gradient.outputs['Gradient'], Field=projection.outputs[0], Inner=2.0, Outer=6.0, Offset=0, Strokes=.35)
    stage.location.x = 630
    graph.links.new(outline.outputs[0], stage.inputs[0])

def paper(graph, x, y):
    mat, _, out = material('Paper Grain', image=False)
    t = mat.node_tree
    coords = node(t, 'ShaderNodeRenderInfo', -645, 115)
    result = shader(t, 'paper', """
vec4 paper(vec3 xy) {
  // Integer mixing keeps the grain stable across GPU floating-point contraction modes.
  uint h = uint(xy.x) + uint(xy.y) * 1024u;
  h = (h ^ (h >> 16u)) * 2146121005u;
  h = (h ^ (h >> 15u)) * 2221713035u;
  h = h ^ (h >> 16u);
  float speckle = float(h & 65535u) / 65536.0;
  float fibre = (abs(fract(xy.x / 128.0 + xy.y / 32.0) - 0.5) * 4.0 - 1.0)
              * (abs(fract(xy.y / 16.0) - 0.5) * 4.0 - 1.0);
  return vec4(vec3(0.51 + (speckle - 0.5) * 0.78 + fibre * 0.09), 1.0);
}
""", -160, 160, xy=coords.outputs['Pixel'])
    t.links.new(result, out.inputs['Color'])
    n = run_pass(graph, mat, x, y)
    n.resolution_basis = 'FIXED'
    n.resolution_width = 1024
    n.resolution_height = 1024
    return n.outputs[0]


def textures(graph, source, stage, sun):
    grain = paper(graph, -900, -65)
    noise = node(graph, 'EeveeFilterGraphNodeImageTexture', -900, -470)
    pattern = bpy.data.images.new('Noise 256', 256, 256, float_buffer=True)
    data = np.random.default_rng(37).random((256, 256, 4), dtype=np.float32)
    data[:, :, 3] = 1
    pattern.pixels.foreach_set(data.ravel())
    pattern.update()
    pattern.pack()
    noise.image = pattern
    canvas = node(graph, 'EeveeFilterGraphNodeCreateImage', -565, -450)
    canvas.size_mode = 'INPUT'
    canvas.format = 'RG32F'
    canvas.inputs['Value'].default_value = (.86, .23, 0, 0)
    graph.links.new(grain, canvas.inputs['Reference'])
    mat, params, out = material('Paper and Noise', [('Grain', 'IMAGE'), ('Noise', 'IMAGE'),
                                                   ('Weights', 'IMAGE')])
    t = mat.node_tree
    inp = params.outputs
    coords = node(t, 'ShaderNodeRenderInfo', -952, -205)
    uv = shader(t, 'tile_noise', """
vec3 tile_noise(vec3 pixel) {
  return vec3(fract((pixel.xy + 0.5) / 256.0), 0.0);
}
""", -692, -210, pixel=coords.outputs['Pixel'])
    color = shader(t, 'combine_grain', """
vec4 combine_grain(vec4 col, vec4 paperValue, vec4 noiseValue, vec4 weights) {
  float grain = (paperValue.r - 0.5) * weights.x + (noiseValue.r - 0.5) * weights.y;
  return vec4(col.rgb * (1.0 + 0.35 * grain), 1.0);
}
""", 115, 230, col=sample(t, inp['Image'], -317, 428),
                   paperValue=sample(t, inp['Grain'], -317, 210),
                   noiseValue=sample(t, inp['Noise'], -317, -25, uv, 'UV'),
                   weights=sample(t, inp['Weights'], -317, -254))
    t.links.new(color, out.inputs['Color'])
    n = run_pass(graph, mat, -108, 230, Image=source.outputs[0], Grain=grain,
                 Noise=noise.outputs[0], Weights=canvas.outputs[0])
    stage.location.x = 360
    graph.links.new(n.outputs[0], stage.inputs[0])


def watercolor(graph, source, stage, sun):
    sdf = distance(graph, sun)
    paper_texture = paper(graph, -885, -520)
    mat, params, out = material('Watercolor Diffusion', [
        ('Depth', 'IMAGE'), ('Paper', 'IMAGE'), ('Water', 'FLOAT'),
        ('Spread', 'FLOAT'), ('Bleed', 'FLOAT'), ('Depth Guard', 'FLOAT')])
    t = mat.node_tree
    inp = params.outputs
    taps = {}
    for i, (key, axis) in enumerate([('left', (-1, 0, 0)), ('right', (1, 0, 0)),
                                     ('down', (0, -1, 0)), ('up', (0, 1, 0))]):
        y = 580 - i * 385
        delta = node(t, 'ShaderNodeVectorMath', -860, y)
        delta.operation = 'SCALE'
        delta.inputs[0].default_value = axis
        t.links.new(inp['Spread'], delta.inputs['Scale'])
        taps[key] = sample(t, inp['Image'], -608, y, delta.outputs[0])
        taps['z' + key] = sample(t, inp['Depth'], -370, y - 115, delta.outputs[0])
    result = shader(t, 'diffuse_paint', """
vec4 diffuse_paint(vec4 base, vec4 depth, vec4 paperValue, float water, float bleed, float guard,
                   vec4 left, vec4 zleft, vec4 right, vec4 zright,
                   vec4 down, vec4 zdown, vec4 up, vec4 zup) {
  vec4 dz = abs(vec4(zleft.r, zright.r, zdown.r, zup.r) - depth.r);
  vec4 weights = mix(vec4(1.0), exp(-dz * 45.0), clamp(guard, 0.0, 1.0));
  vec3 flux = weights.x * (left.rgb - base.rgb) + weights.y * (right.rgb - base.rgb)
            + weights.z * (down.rgb - base.rgb) + weights.w * (up.rgb - base.rgb);
  float flow = clamp(water * (0.55 + bleed * paperValue.x), 0.0, 1.0);
  return vec4(base.rgb + flux * (flow * 0.25), 1.0);
}
""", 153, 245, base=sample(t, inp['Image'], -185, 930),
                    depth=sample(t, inp['Depth'], -417, 930),
                    paperValue=sample(t, inp['Paper'], -666, 930),
                    water=inp['Water'], bleed=inp['Bleed'], guard=inp['Depth Guard'], **taps)
    t.links.new(result, out.inputs['Color'])
    begin = node(graph, 'GeometryNodeRepeatInput', -571, 315)
    end = node(graph, 'GeometryNodeRepeatOutput', 165, 315)
    begin.pair_with_output(end)
    begin.inputs['Iterations'].default_value = 16
    graph.links.new(source.outputs[0], begin.inputs[1])
    body = run_pass(graph, mat, -173, 333, Image=begin.outputs[1], Paper=paper_texture,
                    Depth=source.outputs['Depth Image'], Water=.88, Spread=1.65, Bleed=.81,
                    **{'Depth Guard': .26})
    graph.links.new(body.outputs[0], end.inputs[0])
    mat, params, out = material('Pigment Composite', [('SDF', 'IMAGE'), ('Grain', 'IMAGE')])
    t = mat.node_tree
    probe = node(t, 'ShaderNodeSeparateXYZ', -560, 45)
    t.links.new(sample(t, params.outputs['SDF'], -820, 45), probe.inputs[0])
    pigment = shader(t, 'pigment', """
vec4 pigment(vec4 col, float dist, vec4 grain) {
  float rim = exp(-abs(dist) * 0.36) * 0.53;
  vec3 wash = mix(col.rgb, vec3(.96, .86, .66), 0.08);
  return vec4(wash * (0.91 + 0.18 * grain.r) * (1.0 - rim), 1.0);
}
""", 111, 180, col=sample(t, params.outputs[0], -560, 291), dist=probe.outputs[0],
                     grain=sample(t, params.outputs['Grain'], -560, -208))
    t.links.new(pigment, out.inputs['Color'])
    finish = run_pass(graph, mat, 525, 312, Image=end.outputs[0],
                      SDF=sdf.outputs['Distance'], Grain=paper_texture)
    graph.links.new(finish.outputs[0], stage.inputs['Image'])


def ink(graph, source, stage, sun):
    """One connected example of all ten image operations without a custom Filter material."""
    def operation(name, x, y, image):
        op = node(graph, 'EeveeFilterGraphNode' + name, x, y)
        op.width = 170
        graph.links.new(image, op.inputs[0])
        return op

    source.location = (-1070, 260)
    mask = node(graph, 'ShaderNodeFilterObjectMask', -1070, -180, 'Sun')
    mask.object = sun
    grow = operation('DilateErode', -825, -180, mask.outputs[0])
    grow.inputs['Distance'].default_value = 2
    sdf = operation('MaskToSDF', -598, -180, grow.outputs[0])
    gradient = operation('Gradient', -374, -180, sdf.outputs['Distance'])
    extend = operation('Extend', -816, 260, source.outputs[0])
    extend.inputs['Distance'].default_value = 5
    graph.links.new(mask.outputs[0], extend.inputs['Mask'])
    warp = operation('Warp', -98, 260, extend.outputs[0])
    graph.links.new(gradient.outputs['Gradient'], warp.inputs['Field'])
    warp.inputs['Scale'].default_value = 2.5
    smooth = operation('BilateralBlur', 126, 260, warp.outputs[0])
    smooth.inputs['Radius'].default_value = 2
    smooth.inputs['Threshold'].default_value = .025
    graph.links.new(source.outputs['Depth Image'], smooth.inputs['Guide'])
    kuwahara = operation('Kuwahara', 362, 260, smooth.outputs[0])
    kuwahara.mode = 'ANISOTROPIC'
    kuwahara.inputs['Radius'].default_value = 3
    tensor = operation('StructureTensor', 362, -120, smooth.outputs[0])
    strokes = operation('DirectionalBlur', 615, 260, kuwahara.outputs[0])
    graph.links.new(tensor.outputs['Direction'], strokes.inputs['Field'])
    strokes.inputs['Distance'].default_value = 12
    finish = operation('Blur', 848, 260, strokes.outputs[0])
    finish.inputs['Radius'].default_value = 2
    stage.location = (1100, 260)
    graph.links.new(finish.outputs[0], stage.inputs[0])


for case in [gaussian, outlines, textures, watercolor, ink]:
    graph, source, stage, sun = source_scene()
    case(graph, source, stage, sun)
    refresh_tree(graph)
    graph.name = case.__name__.title()
    for area in bpy.context.screen.areas:
        if area.type == 'VIEW_3D':
            area.spaces.active.shading.type = 'RENDERED'
    # Leave the full camera view in Layout and the filter nodes in the Shading workspace.
    for screen in bpy.data.screens:
        if screen.name == 'Shading':
            for area in screen.areas:
                if area.type == 'NODE_EDITOR':
                    space = area.spaces.active
                    space.tree_type = graph.bl_idname
                    space.pin = True
                    space.node_tree = graph
                elif area.type == 'VIEW_3D':
                    space = area.spaces.active
                    space.region_3d.view_perspective = 'CAMERA'
                    space.overlay.show_overlays = False
                    space.shading.type = 'RENDERED'
    output_path = OUT / (graph.name + '.blend')
    bpy.ops.wm.save_as_mainfile(filepath=str(output_path))
    pixels = render(case.__name__)
    assert np.std(pixels[:, :, :3]) > .1, case.__name__
    assert pixels[180, 180, 1] > pixels[180, 180, 0], case.__name__
    bpy.context.scene.render.image_settings.file_format = 'PNG'
    bpy.data.images['Render Result'].save_render(str(output_path.with_suffix('.png')))
    bpy.ops.wm.open_mainfile(filepath=str(output_path))
    second = render(case.__name__ + '_reloaded')
    np.testing.assert_allclose(second, pixels, atol=.004, rtol=0)
    print('PROJECT_REOPENED', case.__name__, flush=True)
    tree = bpy.context.scene.eevee.filter_graph
    assert any(a.type == 'NODE_EDITOR' and a.spaces.active.node_tree == tree
               for a in bpy.data.screens['Shading'].areas)
    if case is gaussian:
        bpy.context.scene.frame_set(40)
        changed = render('gaussian_animated')
        assert np.max(abs(changed - pixels)) > .05
    if case is outlines:
        contour = next(n for n in tree.nodes if getattr(n, 'material', None) == bpy.data.materials['Contour'])
        contour.inputs['Strokes'].default_value = 0
        contour.inputs['Offset'].default_value = 9
        inner = render('eroded')
        contour.inputs['Offset'].default_value = -9
        outer = render('dilated')
        assert np.max(abs(outer - inner)) > .1
        assert np.count_nonzero(outer[:, :, 0] > .8) > np.count_nonzero(inner[:, :, 0] > .8)
    if case is watercolor:
        repeat = next(n for n in tree.nodes if n.bl_idname == 'GeometryNodeRepeatInput')
        repeat.inputs['Iterations'].default_value = 0
        dry = render('watercolor_dry')
        assert np.max(abs(dry - pixels)) > .03
print('FILTER_PROJECTS_OK', flush=True)
