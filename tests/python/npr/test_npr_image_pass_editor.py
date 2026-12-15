# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Run the material selector operators in isolated NPR and scene filter editors."""

import bpy


def verify_editor(area, local):
    kind = 'ShaderNodeTree' if local else 'EeveeFilterGraphNodeTree'
    tree = bpy.data.node_groups.new('Image pass test', kind)
    if local:
        tree.nodes.new('ShaderNodeNPR_Output')
        node = tree.nodes.new('ShaderNodeNPR_ImagePass')
    else:
        bpy.context.scene.eevee.filter_graph = tree
        node = tree.nodes.new('EeveeFilterGraphNodeFilterMaterial')
    space = area.spaces.active
    space.tree_type = kind
    space.pin = True
    space.node_tree = tree
    tree.nodes.active = node
    region = next(r for r in area.regions if r.type == 'WINDOW')
    with bpy.context.temp_override(area=area, region=region):
        assert bpy.ops.node.filter_pass_new_material() == {'FINISHED'}
        material = node.material
        assert material and material.eevee_domain == 'FILTER'
        assert 'Image' in node.inputs and 'Image' in node.outputs
        output = next(n for n in material.node_tree.nodes if n.bl_idname == 'ShaderNodeOutputFilter')
        expected = 'ShaderNodeNPR_PassInfo' if local else 'ShaderNodeNPR_ImageSample'
        for socket in ('Color', 'Alpha'):
            link = output.inputs[socket].links[0]
            assert link.from_node.bl_idname == expected and link.from_socket.name == socket
        assert bpy.ops.node.filter_pass_clear_material() == {'FINISHED'}
        assert node.material is None
        node.material = material
        assert node.material == material
        assert 'Image' in node.inputs and 'Image' in node.outputs
        print('PASS_EDITOR_OK', kind, flush=True)


def quit_test():
    bpy.ops.wm.quit_blender()


if __name__ == '__main__':
    area = next(a for a in bpy.context.screen.areas if a.type == 'VIEW_3D')
    area.type = 'NODE_EDITOR'
    verify_editor(area, True)
    verify_editor(area, False)
    bpy.app.timers.register(quit_test, first_interval=.3)
