# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""Integration tests for static input-demand analysis across Compositor NodeGroups.

Covers:
- T1: `Is Viewport -> Switch` wrapped in 1-level and 2-level NodeGroups (render selects False),
      plus static constant-True pruning of an expensive Kuwahara branch (verifies real skip).
- T2: Forwarded `Group Input` boolean condition across 2 nesting levels, `GeometryNodeIndexSwitch`,
      and `GeometryNodeMenuSwitch` inside NodeGroups.
- T3: Conservative fallbacks:
      * Dynamic condition (`Value -> Math(GREATER_THAN) -> Switch`)
      * Side-effect `CompositorNodeOutputFile` inside a NodeGroup detached from Group Output
      * Multi-output NodeGroup (1 linked output vs 2 linked outputs)
      * Multiple `NodeGroupInput` nodes inside one NodeGroup
      * Missing / unlinked nested NodeGroup inside a NodeGroup
      * Empty / muted `Group Output` inside a NodeGroup
"""
from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import time

import bpy
import numpy as np

_dll_directories = []
if os.environ.get("BLENDER_TEST_LIBDIR"):
    _libraries = Path(os.environ["BLENDER_TEST_LIBDIR"])
    sys.path[:0] = [str(_libraries / "OpenImageIO/lib/python3.13/site-packages")]
    if os.name == "nt":
        for _directory in _libraries.glob("*/bin"):
            _dll_directories.append(os.add_dll_directory(str(_directory)))

import OpenImageIO as oiio


OUT_ENV = os.environ.get("BLENDER_TEST_OUTPUT_DIR")
if OUT_ENV:
    OUT_DIR = Path(OUT_ENV).resolve()
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    _TEMP_CTX = None
else:
    _TEMP_CTX = tempfile.TemporaryDirectory(prefix="comp_group_lazy_")
    OUT_DIR = Path(_TEMP_CTX.name).resolve()

W = H = 16
PERF_W = PERF_H = 512

RED = (1.0, 0.0, 0.0, 1.0)
GREEN = (0.0, 1.0, 0.0, 1.0)
BLUE = (0.0, 0.0, 1.0, 1.0)
YELLOW = (1.0, 1.0, 0.0, 1.0)
CYAN = (0.0, 1.0, 1.0, 1.0)


_IMG_SEQ = 0


def reset_scene(width: int = W, height: int = H) -> bpy.types.Scene:
    scene = bpy.context.scene
    scene.render.engine = "BLENDER_EEVEE"
    scene.eevee.taa_render_samples = 1
    scene.render.resolution_x = width
    scene.render.resolution_y = height
    scene.render.resolution_percentage = 100
    scene.render.compositor_precision = "FULL"
    scene.render.image_settings.file_format = "OPEN_EXR"
    scene.render.image_settings.color_mode = "RGBA"
    scene.render.image_settings.color_depth = "32"
    scene.display_settings.display_device = "sRGB"
    scene.view_settings.view_transform = "Raw"
    scene.use_nodes = True
    return scene


def make_root_tree(scene: bpy.types.Scene, name: str) -> bpy.types.NodeTree:
    tree = bpy.data.node_groups.new(name, "CompositorNodeTree")
    tree.interface.new_socket(name="Image", in_out="OUTPUT", socket_type="NodeSocketColor")
    scene.compositing_node_group = tree
    return tree


def add_color_image_node(
    tree: bpy.types.NodeTree,
    name: str,
    rgba: tuple[float, float, float, float],
    width: int = W,
    height: int = H,
) -> bpy.types.Node:
    global _IMG_SEQ
    _IMG_SEQ += 1
    img = bpy.data.images.new(
        f"{name}_{_IMG_SEQ}", width=width, height=height, alpha=True, float_buffer=True
    )
    img.colorspace_settings.name = "Non-Color"
    arr = np.empty((height, width, 4), dtype=np.float32)
    arr[...] = rgba
    img.pixels.foreach_set(arr.ravel())
    img.update()
    node = tree.nodes.new("CompositorNodeImage")
    node.image = img
    node.name = name
    return node


def add_checker_image_node(
    tree: bpy.types.NodeTree,
    name: str,
    width: int,
    height: int,
) -> bpy.types.Node:
    global _IMG_SEQ
    _IMG_SEQ += 1
    img = bpy.data.images.new(
        f"{name}_{_IMG_SEQ}", width=width, height=height, alpha=True, float_buffer=True
    )
    img.colorspace_settings.name = "Non-Color"
    yy, xx = np.mgrid[0:height, 0:width]
    arr = np.zeros((height, width, 4), dtype=np.float32)
    arr[..., 0] = ((xx // 8 + yy // 8) % 2).astype(np.float32)
    arr[..., 1] = ((xx // 16) % 2).astype(np.float32)
    arr[..., 2] = ((yy // 16) % 2).astype(np.float32)
    arr[..., 3] = 1.0
    img.pixels.foreach_set(arr.ravel())
    img.update()
    node = tree.nodes.new("CompositorNodeImage")
    node.image = img
    node.name = name
    return node


def add_heavy_kuwahara_chain(
    tree: bpy.types.NodeTree,
    src_socket: bpy.types.NodeSocket,
    count: int = 4,
    size: float = 48.0,
) -> bpy.types.NodeSocket:
    cur = src_socket
    for idx in range(count):
        k = tree.nodes.new("CompositorNodeKuwahara")
        k.name = f"HeavyKuwahara_{idx}"
        k.inputs["Size"].default_value = size
        k.inputs["Type"].default_value = "Anisotropic"
        k.inputs["Uniformity"].default_value = 30
        tree.links.new(cur, k.inputs["Image"])
        cur = k.outputs["Image"]
    return cur


def make_group_output(tree: bpy.types.NodeTree) -> bpy.types.Node:
    out = tree.nodes.new("NodeGroupOutput")
    return out


def make_group_input(tree: bpy.types.NodeTree) -> bpy.types.Node:
    inp = tree.nodes.new("NodeGroupInput")
    return inp


def render_and_read(scene: bpy.types.Scene, tag: str, device: str) -> tuple[np.ndarray, float]:
    out_path = OUT_DIR / f"{tag}_{device.lower()}.exr"
    if out_path.exists():
        out_path.unlink()
    scene.render.compositor_device = device
    scene.render.filepath = str(out_path)
    t0 = time.perf_counter()
    bpy.ops.render.render(write_still=True)
    dt = time.perf_counter() - t0
    assert out_path.exists(), f"Missing rendered file: {out_path}"
    return read_exr(out_path), dt


def read_exr(path: Path) -> np.ndarray:
    inp = oiio.ImageInput.open(str(path))
    assert inp is not None, f"Failed to open {path}: {oiio.geterror()}"
    spec = inp.spec()
    channels = [c.rsplit(".", 1)[-1].upper() for c in spec.channelnames]
    data = inp.read_image(format="float")
    inp.close()
    assert data is not None, f"Failed to read pixels from {path}"
    order = [channels.index(c) for c in "RGBA"]
    return np.asarray(data, dtype=np.float32)[..., order]


def assert_solid_color(
    pixels: np.ndarray,
    expected: tuple[float, float, float, float],
    label: str,
    tol: float = 1e-3,
) -> None:
    target = np.array(expected, dtype=np.float32)
    diff = np.max(np.abs(pixels - target))
    mean = tuple(float(v) for v in np.mean(pixels, axis=(0, 1)))
    assert diff <= tol, f"[{label}] expected {expected}, got mean {mean}, max_diff={diff:.6f}"


def make_only_render_group(name: str = "CM-only_render") -> bpy.types.NodeTree:
    nt = bpy.data.node_groups.new(name, "CompositorNodeTree")
    nt.interface.new_socket(name="Render", in_out="INPUT", socket_type="NodeSocketColor")
    nt.interface.new_socket(name="Viewport", in_out="INPUT", socket_type="NodeSocketColor")
    nt.interface.new_socket(name="Output", in_out="OUTPUT", socket_type="NodeSocketColor")
    gin = make_group_input(nt)
    gout = make_group_output(nt)
    is_vp = nt.nodes.new("GeometryNodeIsViewport")
    sw = nt.nodes.new("GeometryNodeSwitch")
    sw.input_type = "RGBA"
    nt.links.new(is_vp.outputs["Is Viewport"], sw.inputs["Switch"])
    nt.links.new(gin.outputs["Render"], sw.inputs["False"])
    nt.links.new(gin.outputs["Viewport"], sw.inputs["True"])
    nt.links.new(sw.outputs["Output"], gout.inputs["Output"])
    return nt


def make_const_switch_group(name: str, select_true: bool) -> bpy.types.NodeTree:
    nt = bpy.data.node_groups.new(name, "CompositorNodeTree")
    nt.interface.new_socket(name="FalseBranch", in_out="INPUT", socket_type="NodeSocketColor")
    nt.interface.new_socket(name="TrueBranch", in_out="INPUT", socket_type="NodeSocketColor")
    nt.interface.new_socket(name="Output", in_out="OUTPUT", socket_type="NodeSocketColor")
    gin = make_group_input(nt)
    gout = make_group_output(nt)
    sw = nt.nodes.new("GeometryNodeSwitch")
    sw.input_type = "RGBA"
    sw.inputs["Switch"].default_value = select_true
    nt.links.new(gin.outputs["FalseBranch"], sw.inputs["False"])
    nt.links.new(gin.outputs["TrueBranch"], sw.inputs["True"])
    nt.links.new(sw.outputs["Output"], gout.inputs["Output"])
    return nt


def make_nested_wrapper_group(name: str, inner_tree: bpy.types.NodeTree) -> bpy.types.NodeTree:
    nt = bpy.data.node_groups.new(name, "CompositorNodeTree")
    for item in inner_tree.interface.items_tree:
        if item.item_type == "SOCKET":
            nt.interface.new_socket(
                name=item.name, in_out=item.in_out, socket_type=item.socket_type
            )
    gin = make_group_input(nt)
    gout = make_group_output(nt)
    gn = nt.nodes.new("CompositorNodeGroup")
    gn.node_tree = inner_tree
    for s_in in gn.inputs:
        nt.links.new(gin.outputs[s_in.name], s_in)
    for s_out in gn.outputs:
        nt.links.new(s_out, gout.inputs[s_out.name])
    return nt


def add_rgba_add_node(
    tree: bpy.types.NodeTree,
    src_a: bpy.types.NodeSocket,
    src_b: bpy.types.NodeSocket,
) -> bpy.types.NodeSocket:
    mix = tree.nodes.new("ShaderNodeMix")
    mix.data_type = "RGBA"
    mix.blend_type = "ADD"
    mix.inputs["Factor"].default_value = 1.0
    rgba_inputs = [s for s in mix.inputs if s.type == "RGBA"]
    rgba_outputs = [s for s in mix.outputs if s.type == "RGBA"]
    tree.links.new(src_a, rgba_inputs[0])
    tree.links.new(src_b, rgba_inputs[1])
    return rgba_outputs[0]


def test_t1_is_viewport_and_pruning_perf(device: str) -> None:
    # 1-level & 2-level Is Viewport -> Switch in final render must select Render branch.
    for levels in (1, 2):
        scene = reset_scene()
        root = make_root_tree(scene, f"T1_IsVP_L{levels}")
        gout = make_group_output(root)
        red = add_color_image_node(root, "Red", RED)
        green = add_color_image_node(root, "Green", GREEN)
        inner = make_only_render_group(f"OnlyRender_L{levels}")
        outer = make_nested_wrapper_group(f"OnlyRenderWrap_L{levels}", inner) if levels == 2 else inner
        gn = root.nodes.new("CompositorNodeGroup")
        gn.node_tree = outer
        root.links.new(red.outputs["Image"], gn.inputs["Render"])
        root.links.new(green.outputs["Image"], gn.inputs["Viewport"])
        root.links.new(gn.outputs["Output"], gout.inputs["Image"])
        px, _ = render_and_read(scene, f"t1_isvp_l{levels}", device)
        assert_solid_color(px, RED, f"T1 IsViewport L{levels} {device}")

    # Performance proof on 1-level and 2-level static-pruned heavy Kuwahara branch.
    if device == "CPU":
        perf_dim = 256
        chain_count = 2
        kuwahara_size = 24.0
    else:
        perf_dim = PERF_W
        chain_count = 4
        kuwahara_size = 48.0

    for levels in (1, 2):
        def run_perf(select_true: bool) -> tuple[float, np.ndarray]:
            scene = reset_scene(perf_dim, perf_dim)
            root = make_root_tree(scene, f"T1_Perf_L{levels}_{select_true}")
            gout = make_group_output(root)
            checker = add_checker_image_node(root, "Checker", perf_dim, perf_dim)
            heavy_out = add_heavy_kuwahara_chain(
                root, checker.outputs["Image"], count=chain_count, size=kuwahara_size
            )
            fast = add_color_image_node(root, "FastGreen", GREEN, perf_dim, perf_dim)
            inner = make_const_switch_group(f"ConstSw_L{levels}_{select_true}", select_true=select_true)
            outer = make_nested_wrapper_group(f"ConstSwWrap_L{levels}_{select_true}", inner) if levels == 2 else inner
            gn = root.nodes.new("CompositorNodeGroup")
            gn.node_tree = outer
            root.links.new(heavy_out, gn.inputs["FalseBranch"])
            root.links.new(fast.outputs["Image"], gn.inputs["TrueBranch"])
            root.links.new(gn.outputs["Output"], gout.inputs["Image"])
            # Perform one warmup render on GPU so shader compilation does not skew timing.
            if not select_true and device == "GPU":
                render_and_read(scene, f"t1_perf_l{levels}_warmup", device)
            px, dt = render_and_read(scene, f"t1_perf_l{levels}_{int(select_true)}", device)
            return dt, px

        t_active, _ = run_perf(select_true=False)
        t_pruned, px_pruned = run_perf(select_true=True)
        assert_solid_color(px_pruned, GREEN, f"T1 Perf Pruned L{levels} {device}")
        print(
            f"[T1 L{levels} {device}] active={t_active:.3f}s pruned={t_pruned:.3f}s "
            f"ratio={t_pruned / max(t_active, 1e-6):.3f}",
            flush=True,
        )
        assert t_pruned < t_active * 0.35, (
            f"[T1 L{levels} {device}] expected pruned ({t_pruned:.3f}s) < 0.35 * active ({t_active:.3f}s)"
        )


def test_t2_forwarded_and_multi_switches(device: str) -> None:
    # 2a: Forwarded boolean condition across 2 nesting levels.
    for cond_val, expected in ((False, RED), (True, GREEN)):
        scene = reset_scene()
        root = make_root_tree(scene, f"T2_Fwd_{cond_val}")
        gout = make_group_output(root)
        red = add_color_image_node(root, "Red", RED)
        green = add_color_image_node(root, "Green", GREEN)

        inner = bpy.data.node_groups.new(f"FwdInner_{cond_val}", "CompositorNodeTree")
        inner.interface.new_socket(name="Cond", in_out="INPUT", socket_type="NodeSocketBool")
        inner.interface.new_socket(name="A", in_out="INPUT", socket_type="NodeSocketColor")
        inner.interface.new_socket(name="B", in_out="INPUT", socket_type="NodeSocketColor")
        inner.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
        i_in = make_group_input(inner)
        i_out = make_group_output(inner)
        sw = inner.nodes.new("GeometryNodeSwitch")
        sw.input_type = "RGBA"
        inner.links.new(i_in.outputs["Cond"], sw.inputs["Switch"])
        inner.links.new(i_in.outputs["A"], sw.inputs["False"])
        inner.links.new(i_in.outputs["B"], sw.inputs["True"])
        inner.links.new(sw.outputs["Output"], i_out.inputs["Out"])

        outer = make_nested_wrapper_group(f"FwdOuter_{cond_val}", inner)
        gn = root.nodes.new("CompositorNodeGroup")
        gn.node_tree = outer
        gn.inputs["Cond"].default_value = cond_val
        root.links.new(red.outputs["Image"], gn.inputs["A"])
        root.links.new(green.outputs["Image"], gn.inputs["B"])
        root.links.new(gn.outputs["Out"], gout.inputs["Image"])

        px, _ = render_and_read(scene, f"t2_fwd_{int(cond_val)}", device)
        assert_solid_color(px, expected, f"T2 Forwarded cond={cond_val} {device}")

    # 2b: GeometryNodeIndexSwitch inside NodeGroup (index = 1 -> GREEN).
    scene = reset_scene()
    root = make_root_tree(scene, "T2_IndexSwitch")
    gout = make_group_output(root)
    red = add_color_image_node(root, "Red", RED)
    green = add_color_image_node(root, "Green", GREEN)
    blue = add_color_image_node(root, "Blue", BLUE)

    idx_nt = bpy.data.node_groups.new("IndexSwGroup", "CompositorNodeTree")
    idx_nt.interface.new_socket(name="I0", in_out="INPUT", socket_type="NodeSocketColor")
    idx_nt.interface.new_socket(name="I1", in_out="INPUT", socket_type="NodeSocketColor")
    idx_nt.interface.new_socket(name="I2", in_out="INPUT", socket_type="NodeSocketColor")
    idx_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
    gin = make_group_input(idx_nt)
    gout_sub = make_group_output(idx_nt)
    isw = idx_nt.nodes.new("GeometryNodeIndexSwitch")
    isw.data_type = "RGBA"
    isw.index_switch_items.new()  # index 2 (default already has 0, 1)
    isw.inputs["Index"].default_value = 1
    idx_nt.links.new(gin.outputs["I0"], isw.inputs[1])
    idx_nt.links.new(gin.outputs["I1"], isw.inputs[2])
    idx_nt.links.new(gin.outputs["I2"], isw.inputs[3])
    idx_nt.links.new(isw.outputs["Output"], gout_sub.inputs["Out"])

    gn = root.nodes.new("CompositorNodeGroup")
    gn.node_tree = idx_nt
    root.links.new(red.outputs["Image"], gn.inputs["I0"])
    root.links.new(green.outputs["Image"], gn.inputs["I1"])
    root.links.new(blue.outputs["Image"], gn.inputs["I2"])
    root.links.new(gn.outputs["Out"], gout.inputs["Image"])

    px, _ = render_and_read(scene, "t2_index_switch", device)
    assert_solid_color(px, GREEN, f"T2 IndexSwitch {device}")

    # 2c: GeometryNodeMenuSwitch inside NodeGroup (pick second item -> BLUE).
    scene = reset_scene()
    root = make_root_tree(scene, "T2_MenuSwitch")
    gout = make_group_output(root)
    red = add_color_image_node(root, "Red", RED)
    blue = add_color_image_node(root, "Blue", BLUE)

    menu_nt = bpy.data.node_groups.new("MenuSwGroup", "CompositorNodeTree")
    menu_nt.interface.new_socket(name="A", in_out="INPUT", socket_type="NodeSocketColor")
    menu_nt.interface.new_socket(name="B", in_out="INPUT", socket_type="NodeSocketColor")
    menu_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
    gin = make_group_input(menu_nt)
    gout_sub = make_group_output(menu_nt)
    msw = menu_nt.nodes.new("GeometryNodeMenuSwitch")
    msw.data_type = "RGBA"
    item_names = [item.name for item in msw.enum_items]
    assert len(item_names) >= 2, f"Unexpected MenuSwitch default items: {item_names}"
    msw.inputs["Menu"].default_value = item_names[1]
    menu_nt.links.new(gin.outputs["A"], msw.inputs[item_names[0]])
    menu_nt.links.new(gin.outputs["B"], msw.inputs[item_names[1]])
    menu_nt.links.new(msw.outputs["Output"], gout_sub.inputs["Out"])

    gn = root.nodes.new("CompositorNodeGroup")
    gn.node_tree = menu_nt
    root.links.new(red.outputs["Image"], gn.inputs["A"])
    root.links.new(blue.outputs["Image"], gn.inputs["B"])
    root.links.new(gn.outputs["Out"], gout.inputs["Image"])

    px, _ = render_and_read(scene, "t2_menu_switch", device)
    assert_solid_color(px, BLUE, f"T2 MenuSwitch {device}")


def test_t3_conservative_fallbacks(device: str) -> None:
    # 3a: Dynamic condition inside NodeGroup must evaluate correctly for both 0.0 and 1.0.
    for val, expected in ((0.0, RED), (1.0, GREEN)):
        scene = reset_scene()
        root = make_root_tree(scene, f"T3_Dynamic_{val}")
        gout = make_group_output(root)
        red = add_color_image_node(root, "Red", RED)
        green = add_color_image_node(root, "Green", GREEN)
        vnode = root.nodes.new("ShaderNodeValue")
        vnode.outputs[0].default_value = val

        dyn_nt = bpy.data.node_groups.new(f"DynGroup_{val}", "CompositorNodeTree")
        dyn_nt.interface.new_socket(name="Val", in_out="INPUT", socket_type="NodeSocketFloat")
        dyn_nt.interface.new_socket(name="A", in_out="INPUT", socket_type="NodeSocketColor")
        dyn_nt.interface.new_socket(name="B", in_out="INPUT", socket_type="NodeSocketColor")
        dyn_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
        gin = make_group_input(dyn_nt)
        gout_sub = make_group_output(dyn_nt)
        mnode = dyn_nt.nodes.new("ShaderNodeMath")
        mnode.operation = "GREATER_THAN"
        mnode.inputs[1].default_value = 0.5
        sw = dyn_nt.nodes.new("GeometryNodeSwitch")
        sw.input_type = "RGBA"
        dyn_nt.links.new(gin.outputs["Val"], mnode.inputs[0])
        dyn_nt.links.new(mnode.outputs["Value"], sw.inputs["Switch"])
        dyn_nt.links.new(gin.outputs["A"], sw.inputs["False"])
        dyn_nt.links.new(gin.outputs["B"], sw.inputs["True"])
        dyn_nt.links.new(sw.outputs["Output"], gout_sub.inputs["Out"])

        gn = root.nodes.new("CompositorNodeGroup")
        gn.node_tree = dyn_nt
        root.links.new(vnode.outputs[0], gn.inputs["Val"])
        root.links.new(red.outputs["Image"], gn.inputs["A"])
        root.links.new(green.outputs["Image"], gn.inputs["B"])
        root.links.new(gn.outputs["Out"], gout.inputs["Image"])

        px, _ = render_and_read(scene, f"t3_dynamic_{int(val)}", device)
        assert_solid_color(px, expected, f"T3 Dynamic val={val} {device}")

    # 3b: Side-effect File Output inside NodeGroup detached from Group Output.
    scene = reset_scene()
    root = make_root_tree(scene, "T3_FileOutputSideEffect")
    gout = make_group_output(root)
    red = add_color_image_node(root, "Red", RED)
    blue = add_color_image_node(root, "Blue", BLUE)
    tint = add_color_image_node(root, "Tint", (0.0, 0.25, 0.0, 0.0))
    side_computed = add_rgba_add_node(root, blue.outputs["Image"], tint.outputs["Image"])
    side_dir = OUT_DIR / f"t3_side_effect_{device.lower()}"
    side_dir.mkdir(parents=True, exist_ok=True)
    side_stem = f"side_effect_{device.lower()}"
    side_file = side_dir / f"{side_stem}.exr"
    if side_file.exists():
        side_file.unlink()

    se_nt = bpy.data.node_groups.new("SideEffectGroup", "CompositorNodeTree")
    se_nt.interface.new_socket(name="Main", in_out="INPUT", socket_type="NodeSocketColor")
    se_nt.interface.new_socket(name="Side", in_out="INPUT", socket_type="NodeSocketColor")
    se_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
    gin = make_group_input(se_nt)
    gout_sub = make_group_output(se_nt)
    fout = se_nt.nodes.new("CompositorNodeOutputFile")
    fout.directory = str(side_dir)
    fout.file_name = side_stem
    fout.format.media_type = "IMAGE"
    fout.format.file_format = "OPEN_EXR"
    fout.format.color_mode = "RGBA"
    fout.format.color_depth = "32"
    fout.file_output_items.new("RGBA", "SideOut")
    se_nt.links.new(gin.outputs["Main"], gout_sub.inputs["Out"])
    se_nt.links.new(gin.outputs["Side"], fout.inputs["SideOut"])

    gn = root.nodes.new("CompositorNodeGroup")
    gn.node_tree = se_nt
    root.links.new(red.outputs["Image"], gn.inputs["Main"])
    root.links.new(side_computed, gn.inputs["Side"])
    root.links.new(gn.outputs["Out"], gout.inputs["Image"])

    px, _ = render_and_read(scene, "t3_side_effect_main", device)
    assert_solid_color(px, RED, f"T3 SideEffect Main {device}")
    candidates = sorted(side_dir.glob(f"{side_stem}*.exr"))
    assert candidates, f"[T3 SideEffect {device}] expected File Output EXR in {side_dir}"
    side_px = read_exr(candidates[0])
    assert_solid_color(side_px, (0.0, 0.25, 1.0, 1.0), f"T3 SideEffect FileOutput {device}")

    # 3b_direct: Direct CompositorNodeImage -> GroupNode -> FileOutput (no intermediate compute
    # node) at 16x16 (4 KB) and 32x32 (16 KB), plus direct top-level 2-item FileOutput.
    for dim in (16, 32):
        scene = reset_scene(dim, dim)
        root = make_root_tree(scene, f"T3_DirectGroupFO_{dim}")
        gout = make_group_output(root)
        red = add_color_image_node(root, f"DirectRed_{dim}", RED, dim, dim)
        cyan = add_color_image_node(root, f"DirectCyan_{dim}", CYAN, dim, dim)
        d_dir = OUT_DIR / f"t3_direct_group_fo_{dim}_{device.lower()}"
        d_dir.mkdir(parents=True, exist_ok=True)
        d_stem = f"direct_side_{dim}_{device.lower()}"
        for stale in d_dir.glob(f"{d_stem}*.exr"):
            stale.unlink()

        d_nt = bpy.data.node_groups.new(f"DirectGroupFO_{dim}", "CompositorNodeTree")
        d_nt.interface.new_socket(name="Main", in_out="INPUT", socket_type="NodeSocketColor")
        d_nt.interface.new_socket(name="Side", in_out="INPUT", socket_type="NodeSocketColor")
        d_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
        gin = make_group_input(d_nt)
        gout_sub = make_group_output(d_nt)
        fout = d_nt.nodes.new("CompositorNodeOutputFile")
        fout.directory = str(d_dir)
        fout.file_name = d_stem
        fout.format.media_type = "IMAGE"
        fout.format.file_format = "OPEN_EXR"
        fout.format.color_mode = "RGBA"
        fout.format.color_depth = "32"
        fout.file_output_items.clear()
        fout.file_output_items.new("RGBA", "SideOut")
        d_nt.links.new(gin.outputs["Main"], gout_sub.inputs["Out"])
        d_nt.links.new(gin.outputs["Side"], fout.inputs["SideOut"])

        gn = root.nodes.new("CompositorNodeGroup")
        gn.node_tree = d_nt
        root.links.new(red.outputs["Image"], gn.inputs["Main"])
        root.links.new(cyan.outputs["Image"], gn.inputs["Side"])
        root.links.new(gn.outputs["Out"], gout.inputs["Image"])

        px, _ = render_and_read(scene, f"t3_direct_group_fo_main_{dim}", device)
        assert_solid_color(px, RED, f"T3 DirectGroupFO Main {dim} {device}")
        candidates = sorted(d_dir.glob(f"{d_stem}*.exr"))
        assert candidates, f"[T3 DirectGroupFO {dim} {device}] expected File Output EXR in {d_dir}"
        assert_solid_color(read_exr(candidates[0]), CYAN, f"T3 DirectGroupFO Side {dim} {device}")

    scene = reset_scene(16, 16)
    root = make_root_tree(scene, "T3_DirectTwoFO")
    gout = make_group_output(root)
    red = add_color_image_node(root, "DirectTwoRed", RED, 16, 16)
    cyan = add_color_image_node(root, "DirectTwoCyan", CYAN, 16, 16)
    two_dir = OUT_DIR / f"t3_direct_two_fo_{device.lower()}"
    two_dir.mkdir(parents=True, exist_ok=True)
    for stale in two_dir.glob("*.exr"):
        stale.unlink()
    fout = root.nodes.new("CompositorNodeOutputFile")
    fout.directory = str(two_dir)
    fout.file_name = ""
    fout.format.media_type = "IMAGE"
    fout.format.file_format = "OPEN_EXR"
    fout.format.color_mode = "RGBA"
    fout.format.color_depth = "32"
    fout.file_output_items.clear()
    fout.file_output_items.new("RGBA", f"twoA_{device.lower()}")
    fout.file_output_items.new("RGBA", f"twoB_{device.lower()}")
    root.links.new(red.outputs["Image"], gout.inputs["Image"])
    root.links.new(red.outputs["Image"], fout.inputs[f"twoA_{device.lower()}"])
    root.links.new(cyan.outputs["Image"], fout.inputs[f"twoB_{device.lower()}"])

    px, _ = render_and_read(scene, "t3_direct_two_fo_main", device)
    assert_solid_color(px, RED, f"T3 DirectTwoFO Main {device}")
    two_a = sorted(two_dir.glob(f"twoA_{device.lower()}*.exr"))
    two_b = sorted(two_dir.glob(f"twoB_{device.lower()}*.exr"))
    assert two_a and two_b, f"[T3 DirectTwoFO {device}] expected two EXRs in {two_dir}"
    assert_solid_color(read_exr(two_a[0]), RED, f"T3 DirectTwoFO A {device}")
    assert_solid_color(read_exr(two_b[0]), CYAN, f"T3 DirectTwoFO B {device}")

    # 3c: Multi-output NodeGroup (1 linked output vs 2 linked outputs).
    for link_both in (False, True):
        scene = reset_scene()
        root = make_root_tree(scene, f"T3_MultiOut_{link_both}")
        gout = make_group_output(root)
        red = add_color_image_node(root, "Red", RED)
        green = add_color_image_node(root, "Green", GREEN)

        mo_nt = bpy.data.node_groups.new(f"MultiOutGroup_{link_both}", "CompositorNodeTree")
        mo_nt.interface.new_socket(name="InA", in_out="INPUT", socket_type="NodeSocketColor")
        mo_nt.interface.new_socket(name="InB", in_out="INPUT", socket_type="NodeSocketColor")
        mo_nt.interface.new_socket(name="OutA", in_out="OUTPUT", socket_type="NodeSocketColor")
        mo_nt.interface.new_socket(name="OutB", in_out="OUTPUT", socket_type="NodeSocketColor")
        gin = make_group_input(mo_nt)
        gout_sub = make_group_output(mo_nt)
        mo_nt.links.new(gin.outputs["InA"], gout_sub.inputs["OutA"])
        mo_nt.links.new(gin.outputs["InB"], gout_sub.inputs["OutB"])

        gn = root.nodes.new("CompositorNodeGroup")
        gn.node_tree = mo_nt
        root.links.new(red.outputs["Image"], gn.inputs["InA"])
        root.links.new(green.outputs["Image"], gn.inputs["InB"])
        if link_both:
            add_out = add_rgba_add_node(root, gn.outputs["OutA"], gn.outputs["OutB"])
            root.links.new(add_out, gout.inputs["Image"])
            expected = (1.0, 1.0, 0.0, 1.0)
        else:
            root.links.new(gn.outputs["OutA"], gout.inputs["Image"])
            expected = RED

        px, _ = render_and_read(scene, f"t3_multi_out_{int(link_both)}", device)
        assert_solid_color(px, expected, f"T3 MultiOut both={link_both} {device}")

    # 3d: Multiple NodeGroupInput nodes inside a single NodeGroup.
    scene = reset_scene()
    root = make_root_tree(scene, "T3_MultiGroupInput")
    gout = make_group_output(root)
    red = add_color_image_node(root, "Red", RED)
    blue = add_color_image_node(root, "Blue", BLUE)

    mi_nt = bpy.data.node_groups.new("MultiGroupInput", "CompositorNodeTree")
    mi_nt.interface.new_socket(name="InA", in_out="INPUT", socket_type="NodeSocketColor")
    mi_nt.interface.new_socket(name="InB", in_out="INPUT", socket_type="NodeSocketColor")
    mi_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
    gin1 = make_group_input(mi_nt)
    gin2 = make_group_input(mi_nt)
    gout_sub = make_group_output(mi_nt)
    add_out = add_rgba_add_node(mi_nt, gin1.outputs["InA"], gin2.outputs["InB"])
    mi_nt.links.new(add_out, gout_sub.inputs["Out"])

    gn = root.nodes.new("CompositorNodeGroup")
    gn.node_tree = mi_nt
    root.links.new(red.outputs["Image"], gn.inputs["InA"])
    root.links.new(blue.outputs["Image"], gn.inputs["InB"])
    root.links.new(gn.outputs["Out"], gout.inputs["Image"])

    px, _ = render_and_read(scene, "t3_multi_group_input", device)
    assert_solid_color(px, (1.0, 0.0, 1.0, 1.0), f"T3 MultiGroupInput {device}")

    # 3e: Missing / muted nested NodeGroup inside a NodeGroup (conservative fallback).
    # Note: GeometryNodeRepeatInput and NodeClosureInput are blocked by tree poll in
    # CompositorNodeTree on this branch ("Not a shader or geometry node tree"); scheduler.cc
    # still retains conservative fallback guards for child zones and NodeEvaluateClosure.
    scene = reset_scene()
    root = make_root_tree(scene, "T3_MissingAndMutedGroup")
    gout = make_group_output(root)
    red = add_color_image_node(root, "Red", RED)
    missing_nt = bpy.data.node_groups.new("MissingNestedGroup", "CompositorNodeTree")
    missing_nt.interface.new_socket(name="In", in_out="INPUT", socket_type="NodeSocketColor")
    missing_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
    gin = make_group_input(missing_nt)
    gout_sub = make_group_output(missing_nt)
    empty_gn = missing_nt.nodes.new("CompositorNodeGroup")
    empty_gn.node_tree = None
    sw = missing_nt.nodes.new("GeometryNodeSwitch")
    sw.input_type = "RGBA"
    sw.inputs["Switch"].default_value = False
    missing_nt.links.new(gin.outputs["In"], sw.inputs["False"])
    missing_nt.links.new(sw.outputs["Output"], gout_sub.inputs["Out"])

    gn = root.nodes.new("CompositorNodeGroup")
    gn.node_tree = missing_nt
    root.links.new(red.outputs["Image"], gn.inputs["In"])
    root.links.new(gn.outputs["Out"], gout.inputs["Image"])
    px, _ = render_and_read(scene, "t3_missing_nested_group", device)
    assert_solid_color(px, RED, f"T3 MissingNestedGroup {device}")

    # 3f: Muted / empty Group Output inside NodeGroup must not crash.
    for mute_output in (False, True):
        scene = reset_scene()
        root = make_root_tree(scene, f"T3_EmptyOut_{mute_output}")
        gout = make_group_output(root)
        red = add_color_image_node(root, "Red", RED)
        emp_nt = bpy.data.node_groups.new(f"EmptyOutGroup_{mute_output}", "CompositorNodeTree")
        emp_nt.interface.new_socket(name="In", in_out="INPUT", socket_type="NodeSocketColor")
        emp_nt.interface.new_socket(name="Out", in_out="OUTPUT", socket_type="NodeSocketColor")
        if mute_output:
            sub_out = make_group_output(emp_nt)
            sub_out.mute = True
        gn = root.nodes.new("CompositorNodeGroup")
        gn.node_tree = emp_nt
        root.links.new(red.outputs["Image"], gn.inputs["In"])
        root.links.new(gn.outputs["Out"], gout.inputs["Image"])
        px, _ = render_and_read(scene, f"t3_empty_out_{int(mute_output)}", device)
        assert px.shape == (H, W, 4), f"Unexpected shape {px.shape}"


def main() -> None:
    try:
        bpy.ops.wm.read_factory_settings(use_empty=True)
        for device in ("CPU", "GPU"):
            test_t1_is_viewport_and_pruning_perf(device)
            test_t2_forwarded_and_multi_switches(device)
            test_t3_conservative_fallbacks(device)
        print("COMPOSITOR_GROUP_LAZY_EVAL_OK", flush=True)
    finally:
        if _TEMP_CTX is not None:
            _TEMP_CTX.cleanup()


if __name__ == "__main__":
    main()
