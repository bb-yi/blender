# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise decal creation, material users, filtering and file round-trip."""

from pathlib import Path
import tempfile

import bpy


bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.object.empty_add(type='DECAL')
decal = bpy.context.object
assert decal.type == 'EMPTY' and decal.empty_display_type == 'DECAL'
assert not decal.material_slots and decal.data is None
assert bpy.ops.material.new.poll() and not bpy.ops.object.material_slot_add.poll()
assert decal.name == 'Decal' and tuple(decal.decal_size) == (1, 1, 0.25)
assert not decal.decal_override_normal and decal.decal_settings.write_normal
decal.decal_override_normal = True
decal.decal_settings.normal = 0.25
outliner = next(area.spaces.active for area in bpy.context.screen.areas if area.type == 'OUTLINER')
assert outliner.use_filter_object_decal
outliner.use_filter_object_decal = False
assert outliner.use_filter_object_empty and not outliner.use_filter_object_decal
material = bpy.data.materials.new('Paint')
info = material.node_tree.nodes.new('ShaderNodeDecalInfo')
assert list(info.outputs.keys()) == ['UV', 'Generated', 'Position', 'Surface Normal', 'Tangent',
                                     'Bitangent', 'Direction', 'Facing', 'Edge Distance', 'Depth',
                                     'Screen Size', 'Random', 'Surface Edge Distance']
assert material.decal_receive_roughness and material.decal_receive_diffuse
decal.decal_material = material
assert decal.active_material == material and material.users == 1
decal.decal_size = (3, 2, 1)
decal.decal_sort_order = -2
decal.decal_opacity = 0.5
material.decal_settings.add_emission = True
duplicate = decal.copy()
bpy.context.collection.objects.link(duplicate)
assert material.users == 2
duplicate.empty_display_type = 'CUBE'
assert duplicate.active_material is None
duplicate.empty_display_type = 'DECAL'
assert duplicate.active_material == material
bpy.data.objects.remove(duplicate, do_unlink=True)
assert material.users == 1
name = decal.name
with tempfile.TemporaryDirectory() as folder:
    filepath = str(Path(folder) / 'decal.blend')
    bpy.ops.wm.save_as_mainfile(filepath=filepath)
    bpy.ops.wm.open_mainfile(filepath=filepath)
    decal = bpy.data.objects[name]
    assert tuple(decal.decal_size) == (3, 2, 1)
    assert decal.decal_opacity == 0.5 and decal.decal_sort_order == -2
    assert decal.decal_override_normal and decal.decal_settings.normal == 0.25
    assert decal.decal_material.decal_settings.add_emission
    material = bpy.data.materials['Paint']
    assert decal.decal_material == material and material.users == 1
    graph = bpy.context.evaluated_depsgraph_get()
    assert decal.evaluated_get(graph).decal_material.original == material
    replacement = bpy.data.materials.new('Replacement')
    material.user_remap(replacement)
    assert decal.decal_material == replacement
    decal.decal_material = None
    assert replacement.users == 0
print('Decal object round-trip passed')
