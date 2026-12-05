# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check that the node header override is per node and survives a file round trip."""

from pathlib import Path
from tempfile import TemporaryDirectory

import bpy


def assert_rgb(actual, expected):
    assert len(actual) == 3 and all(
        abs(a - b) < 1e-6 for a, b in zip(actual, expected)
    ), (tuple(actual), expected)


def test_node_header_color():
    group = bpy.data.node_groups.new("Header Color Regression", "ShaderNodeTree")
    group.use_fake_user = True
    node = group.nodes.new("ShaderNodeValue")
    control = group.nodes.new("ShaderNodeValue")
    assert not node.use_custom_header_color
    assert not control.use_custom_header_color

    node["header_color"] = "add-on metadata"
    node.color = (0.1, 0.3, 0.5)
    node.use_custom_color = True
    node.header_color = (-0.25, 0.4, 1.25)
    node.use_custom_header_color = True
    assert_rgb(node.header_color, (0.0, 0.4, 1.0))
    assert_rgb(node.color, (0.1, 0.3, 0.5))
    assert node["header_color"] == "add-on metadata"
    assert not control.use_custom_header_color

    name, node_name, control_name = group.name, node.name, control.name
    copied = group.copy().nodes[node_name]
    assert copied.use_custom_header_color
    assert_rgb(copied.header_color, (0.0, 0.4, 1.0))
    copied.use_custom_header_color = False
    assert node.use_custom_header_color

    with TemporaryDirectory(dir=bpy.app.tempdir) as temporary_dir:
        path = str(Path(temporary_dir) / "header_color.blend")
        bpy.ops.wm.save_as_mainfile(filepath=path)
        bpy.ops.wm.open_mainfile(filepath=path)
        group = bpy.data.node_groups[name]
        loaded = group.nodes[node_name]
        assert loaded.use_custom_header_color
        assert_rgb(loaded.header_color, (0.0, 0.4, 1.0))
        assert loaded.use_custom_color
        assert_rgb(loaded.color, (0.1, 0.3, 0.5))
        assert loaded["header_color"] == "add-on metadata"
        assert not group.nodes[control_name].use_custom_header_color
        loaded.use_custom_header_color = False
        assert_rgb(loaded.header_color, (0.0, 0.4, 1.0))


if __name__ == "__main__":
    test_node_header_color()
    print("Node header RGB regression passed")
