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
assert decal.decal_write_color and not decal.decal_write_specular
decal.decal_write_specular = True
outliner = next(area.spaces.active for area in bpy.context.screen.areas if area.type == 'OUTLINER')
assert outliner.use_filter_object_decal
outliner.use_filter_object_decal = False
assert outliner.use_filter_object_empty and not outliner.use_filter_object_decal
material = bpy.data.materials.new('Paint')
assert material.decal_receive_roughness and material.decal_receive_color
decal.decal_material = material
assert decal.active_material == material and material.users == 1
decal.decal_size = (3, 2, 1)
decal.decal_sort_order = -2
decal.decal_opacity = 0.5
decal.decal_write_metallic = True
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
    assert decal.decal_write_metallic and decal.decal_write_color
    assert decal.decal_write_specular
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
