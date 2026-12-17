# SPDX-License-Identifier: GPL-2.0-or-later
"""Runtime 2D image handles retain their grid through GLSL samplers and Evaluate Closure."""

import sys
from pathlib import Path
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from material_compat_test_utils import OUT, bpy, center, glsl, near, render, scene
from filter_graph_test_utils import attach_filter_material, refresh_tree

s, _, emission = scene()
emission.inputs['Color'].default_value = (.125, .25, .5, 1)
m = bpy.data.materials.new('Handle')
m.eevee_domain = 'FILTER'
t = m.node_tree
t.nodes.clear()
src = t.nodes.new('ShaderNodeFilterGraphInput')
adapter = t.nodes.new('ShaderNodeImageToClosure')
assert adapter.inputs['Image'].type == 'IMAGE'
t.links.new(src.outputs['Image'], adapter.inputs['Image'])
out = t.nodes.new('ShaderNodeOutputFilter')
out.inputs['Alpha'].default_value = 1
fn = glsl(t, """
vec3 inspect_grid(sampler2D src) {
    ivec2 sz = textureSize(src, 0);
    return vec3(vec2(sz), texelFetch(src, sz - ivec2(1), 0).r);
}
vec3 grid(sampler2D img) {
    return inspect_grid(img);
}
""", 'grid')
assert fn.inputs['img'].type == 'CLOSURE'
t.links.new(adapter.outputs[0], fn.inputs['img'])
t.links.new(fn.outputs[0], out.inputs[0])
refresh_tree(t)
g, p, stage = attach_filter_material(m)
p.resolution_basis = 'FIXED'
p.resolution_width, p.resolution_height = 41, 27
tex = g.nodes.new('EeveeFilterGraphNodeImageTexture')
g.links.new(tex.outputs[0], p.inputs['Image'])
im = bpy.data.images.new('Grid', width=17, height=9, float_buffer=True)
pixels = np.ones((9, 17, 4), dtype=np.float32)
pixels[:, :, 0] = 0
pixels[-1, -1, 0] = .75
pixels[3:5, 5:7, 0] = [[.125, .25], [.375, .5]]
im.pixels.foreach_set(pixels.ravel())
im.update()
im.pack()
tex.image = im
near(center(render('grid')), [17, 9, .75])
assert fn.parse_status == 'READY', fn.error_message
sample = glsl(t, """
vec3 probe(sampler2D img) {
    vec2 uv = vec2(5.5, 3.5) / vec2(textureSize(img, 0));
    return vec3(texture(img, uv).r, textureLod(img, uv, 0.0).r,
                textureGrad(img, uv, vec2(.01), vec2(.01)).r);
}
""", 'probe')
t.links.new(adapter.outputs[0], sample.inputs['img'])
t.links.new(sample.outputs[0], out.inputs[0])
near(center(render('sample')), [.125] * 3)
gather = glsl(t, """
vec3 gather_probe(sampler2D img) {
    return textureGather(img, vec2(6.0/17.0, 4.0/9.0), 0).rgb;
}
""", 'gather_probe')
t.links.new(adapter.outputs[0], gather.inputs['img'])
t.links.new(gather.outputs[0], out.inputs[0])
near(center(render('gather')), [.375, .5, .25])
evaluate = t.nodes.new('NodeEvaluateClosure')
evaluate.input_items.new('VECTOR', 'UV')
evaluate.output_items.new('RGBA', 'Color')
evaluate.output_items.new('FLOAT', 'Alpha')
refresh_tree(t)
t.links.new(adapter.outputs[0], evaluate.inputs['Closure'])
evaluate.inputs['UV'].default_value = (5.5/17, 3.5/9, 0)
t.links.new(evaluate.outputs['Color'], out.inputs[0])
near(center(render('evaluate')), [.125, 1, 1])

# Force the last two grids into the shared padded array. The same helper must
# accept either image without hard-coding one instance or the physical extent.
for i in range(1, 6):
    src.interface_items.new(f'Grid {i}')
refresh_tree(t)
refresh_tree(g)
handles = []
for i in range(1, 6):
    a = g.nodes.new('EeveeFilterGraphNodeCreateImage')
    a.size_mode = 'FIXED'
    a.inputs['Width'].default_value = i * 4 + 1
    a.inputs['Height'].default_value = i * 2 + 1
    a.inputs['Value'].default_value = (i * .125, 0, 0, 1)
    g.links.new(a.outputs[0], p.inputs[i])
    if i >= 4:
        provider = t.nodes.new('ShaderNodeImageToClosure')
        t.links.new(src.outputs[i], provider.inputs['Image'])
        handles.append(provider)
pair = glsl(t, """
vec3 inspect_pair(sampler2D tex) {
    sampler2D alias_tex = tex;
    ivec2 sz = textureSize(alias_tex, 0);
    return vec3(vec2(sz), texelFetch(alias_tex, sz - ivec2(1), 0).r);
}
vec3 pair_grid(sampler2D a, sampler2D b) {
    return inspect_pair(a) + inspect_pair(b);
}
""", 'pair_grid')
for name, provider in zip(('a', 'b'), handles):
    t.links.new(provider.outputs[0], pair.inputs[name])
t.links.new(pair.outputs[0], out.inputs[0])
near(center(render('packed')), [38, 20, 1.125])
levels = glsl(t, """
vec3 levels(sampler2D img) {
    return vec3(float(textureQueryLevels(img)), textureLod(img, vec2(.5), 4.0).r,
                float(textureSize(img, 1).x));
}
""", 'levels')
t.links.new(handles[0].outputs[0], levels.inputs['img'])
t.links.new(levels.outputs[0], out.inputs[0])
near(center(render('single_level')), [1, .5, 0])

# A closure crossing a group boundary must retain its handle. Use two GLSL nodes
# in the same shader so they also exercise the shared generated helper library.
group = bpy.data.node_groups.new('Sample grid', 'ShaderNodeTree')
group.interface.new_socket(name='Image', in_out='INPUT', socket_type='NodeSocketClosure')
group.interface.new_socket(name='Color', in_out='OUTPUT', socket_type='NodeSocketColor')
start = group.nodes.new('NodeGroupInput')
end = group.nodes.new('NodeGroupOutput')
shared = glsl(group, 'vec3 read_grid(sampler2D src) { return vec3(textureSize(src, 0), 0); }',
              'read_grid')
group.links.new(start.outputs['Image'], shared.inputs['src'])
group.links.new(shared.outputs[0], end.inputs[0])
instance = t.nodes.new('ShaderNodeGroup')
instance.node_tree = group
t.links.new(handles[1].outputs[0], instance.inputs[0])
add = t.nodes.new('ShaderNodeVectorMath')
add.operation = 'ADD'
t.links.new(instance.outputs[0], add.inputs[0])
t.links.new(levels.outputs[0], add.inputs[1])
t.links.new(add.outputs[0], out.inputs[0])
near(center(render('group')), [22, 11.5, 0])

# A link takes precedence, but disconnecting it restores the original image.
adapter.image = bpy.data.images.new('Local', width=2, height=3, float_buffer=True)
adapter.image.pixels[:] = [.25, 0, 0, 1] * 6
adapter.image.update()
t.links.new(fn.outputs[0], out.inputs[0])
near(center(render('linked')), [17, 9, .75])
t.links.remove(adapter.inputs['Image'].links[0])
near(center(render('local')), [2, 3, .25])
t.links.new(src.outputs['Image'], adapter.inputs['Image'])
adapter.image = None

# No local image: cutting the link makes the sampler invalid. Its scalar result
# must still be safe to share between an intermediate node and Filter Output.
alpha = glsl(t, 'float mask(sampler2D img) { return texture(img, vec2(.5)).g; }', 'mask')
t.links.new(adapter.outputs[0], alpha.inputs['img'])
scale = t.nodes.new('ShaderNodeVectorMath')
scale.operation = 'SCALE'
scale.inputs[0].default_value = (.25, .5, .75)
t.links.new(alpha.outputs[0], scale.inputs['Scale'])
t.links.new(scale.outputs[0], out.inputs['Color'])
t.links.new(alpha.outputs[0], out.inputs['Alpha'])
near(center(render('before_cut')), [.25, .5, .75])
t.links.remove(adapter.inputs['Image'].links[0])
near(center(render('cut')), [0, 0, 0])
t.links.new(src.outputs['Image'], adapter.inputs['Image'])
near(center(render('reconnected')), [.25, .5, .75])
t.links.remove(out.inputs['Alpha'].links[0])
t.links.new(fn.outputs[0], out.inputs['Color'])
path = str(OUT / 'Handle.blend')
bpy.ops.wm.save_as_mainfile(filepath=path)
bpy.ops.wm.open_mainfile(filepath=path)
near(center(render('reopened')), [17, 9, .75])

s, mat, emission = scene()
emission.inputs['Color'].default_value = (.125, .25, .5, 1)
npr = bpy.data.node_groups.new('NPR Handle', 'ShaderNodeTree')
src = npr.nodes.new('ShaderNodeNPR_Input')
adapter = npr.nodes.new('ShaderNodeImageToClosure')
npr.links.new(src.outputs['Combined Color'], adapter.inputs['Image'])
fn = glsl(npr, """
vec3 npr_probe(sampler2D img) {
    ivec2 sz = textureSize(img, 0);
    return vec3(vec2(sz)/128.0, texelFetch(img, sz / 2, 0).b);
}
""", 'npr_probe')
npr.links.new(adapter.outputs[0], fn.inputs['img'])
npr.links.new(fn.outputs[0], npr.nodes.new('ShaderNodeNPR_Output').inputs['Color'])
next(n for n in mat.node_tree.nodes if n.type == 'OUTPUT_MATERIAL').nprtree = npr
near(center(render('npr')), [.5, .375, .5])
print('IMAGE_CLOSURE_HANDLE_OK', flush=True)
