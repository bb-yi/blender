# SPDX-FileCopyrightText: 2009-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.types import Menu, Panel, UIList
from bpy.app.translations import contexts as i18n_contexts, pgettext_rpt as rpt_
from rna_prop_ui import PropertyPanel
from bpy_extras.node_utils import find_node_input

from bl_ui.space_properties import PropertiesAnimationMixin
from .properties_data_empty import CHANNEL_ITEMS, DECAL_CHANNELS, draw_decal_modes


class MATERIAL_MT_context_menu(Menu):
    bl_label = "Material Specials"

    def draw(self, _context):
        layout = self.layout

        layout.operator("material.copy", icon='COPYDOWN')
        layout.operator("object.material_slot_copy")
        layout.operator("material.paste", icon='PASTEDOWN')
        layout.operator("object.material_slot_remove_unused")
        layout.operator("object.material_slot_remove_all")


class MATERIAL_UL_matslots(UIList):

    def draw_item(self, _context, layout, _data, item, icon, _active_data, _active_propname, _index):
        # assert(isinstance(item, bpy.types.MaterialSlot)
        # ob = data
        slot = item
        ma = slot.material

        layout.context_pointer_set("id", ma)
        layout.context_pointer_set("material_slot", slot)

        if ma:
            layout.prop(ma, "name", text="", emboss=False, icon_value=icon)
        else:
            layout.label(text="", icon_value=icon)


class MaterialButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "material"
    # COMPAT_ENGINES must be defined in each subclass, external engines can add themselves here

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and (context.engine in cls.COMPAT_ENGINES) and not mat.grease_pencil


class MATERIAL_PT_preview(MaterialButtonsPanel, Panel):
    bl_label = "Preview"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        self.layout.template_preview(context.material)


class MATERIAL_PT_custom_props(MaterialButtonsPanel, PropertyPanel, Panel):
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }
    _context_path = "material"
    _property_type = bpy.types.Material


class EEVEE_MATERIAL_PT_context_material(MaterialButtonsPanel, Panel):
    bl_label = ""
    bl_context = "material"
    bl_options = {'HIDE_HEADER'}
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    @classmethod
    def poll(cls, context):
        ob = context.object
        mat = context.material

        if mat and mat.grease_pencil:
            return False
        if ob and ob.type == 'GREASEPENCIL':
            return False

        return (
            (ob or mat) and
            (context.engine in cls.COMPAT_ENGINES)
        )

    def draw(self, context):
        layout = self.layout

        mat = context.material
        ob = context.object
        if ob and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL':
            layout.template_ID(ob, "decal_material", new="material.new")
            return
        slot = context.material_slot
        space = context.space_data

        if ob:
            is_sortable = len(ob.material_slots) > 1
            rows = 3
            if is_sortable:
                rows = 5

            row = layout.row()

            row.template_list("MATERIAL_UL_matslots", "", ob, "material_slots", ob, "active_material_index", rows=rows)

            col = row.column(align=True)
            col.operator("object.material_slot_add", icon='ADD', text="")
            col.operator("object.material_slot_remove", icon='REMOVE', text="")

            col.separator()

            col.menu("MATERIAL_MT_context_menu", icon='DOWNARROW_HLT', text="")

            if is_sortable:
                col.separator()

                col.operator("object.material_slot_move", icon='TRIA_UP', text="").direction = 'UP'
                col.operator("object.material_slot_move", icon='TRIA_DOWN', text="").direction = 'DOWN'

        row = layout.row()

        if ob:
            row.template_ID(ob, "active_material", new="material.new")

            if slot:
                row.prop(slot, "link", icon_only=True)

            if ob.mode == 'EDIT':
                row = layout.row(align=True)
                row.operator("object.material_slot_assign", text="Assign")
                if ob.type != 'FONT':
                    row.operator("object.material_slot_select", text="Select")
                    row.operator("object.material_slot_deselect", text="Deselect")

        elif mat:
            row.template_ID(space, "pin_id")


def panel_node_draw(layout, ntree, _output_type, input_name):
    node = ntree.get_output_node('EEVEE')

    if node:
        input = find_node_input(node, input_name)
        if input:
            layout.template_node_view(ntree, node, input)
        else:
            layout.label(text="Incompatible output node")
    else:
        layout.label(text="No output node")


def material_npr_tree(material):
    ntree = material.node_tree
    if ntree is None:
        return None

    output = ntree.get_output_node('EEVEE')
    if output is None:
        return None

    return getattr(output, "nprtree", None)


def draw_stencil_mask_bits(layout, mat, label, mask_property):
    row = layout.row(heading=label, align=True)
    for bit in reversed(range(4)):
        row.prop(mat, mask_property, index=bit, text=str(bit), toggle=True)


class MATERIAL_OT_decal_solo(bpy.types.Operator):
    """Write only the selected channel on all decals using this material"""
    bl_idname = "material.decal_solo"
    bl_label = "Only This Channel"
    bl_options = {'UNDO', 'INTERNAL'}

    channel: bpy.props.EnumProperty(items=CHANNEL_ITEMS)

    @classmethod
    def poll(cls, context):
        mat = getattr(context, "material", None)
        return mat and mat.is_editable

    def execute(self, context):
        settings = context.material.decal_settings
        settings.use_channels = True
        for channel in DECAL_CHANNELS:
            setattr(settings, "write_" + channel, self.channel == channel)
        return {'FINISHED'}


class EEVEE_MATERIAL_PT_decal(MaterialButtonsPanel, Panel):
    bl_label = "Decal Write"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (super().poll(context) and ob and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL')

    def draw(self, context):
        layout = self.layout
        layout.use_property_decorate = False
        settings = context.material.decal_settings
        if context.material.users > 1:
            layout.label(text="Shared Material", icon='LINKED')
        layout.prop(settings, "target", expand=True)
        if settings.target == 'FINAL_COLOR':
            layout.prop(settings, "color_blend")
            layout.label(text="Uses Emission / Surface Color (falls back to BSDF color)", icon='INFO')
            return
        layout.prop(settings, "write_mode", expand=True)
        for channel in DECAL_CHANNELS:
            if settings.use_channels:
                row = layout.row(align=True)
                toggle = "write_" + channel
                row.prop(settings, toggle, text="")
                value = row.row(align=True)
                value.active = getattr(settings, toggle)
                value.prop(settings, channel, slider=True)
                button = row.row(align=True)
                button.ui_units_x = 2.6
                button.operator("material.decal_solo", text="Only", text_ctxt=i18n_contexts.default).channel = channel
                if not value.active:
                    continue
            draw_decal_modes(layout, settings, channel)


class EEVEE_MATERIAL_PT_surface(MaterialButtonsPanel, Panel):
    bl_label = "Surface"
    bl_context = "material"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout

        mat = context.material

        layout.use_property_split = True
        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Surface")


class EEVEE_MATERIAL_PT_volume(MaterialButtonsPanel, Panel):
    bl_label = "Volume"
    bl_translation_context = i18n_contexts.id_id
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        engine = context.engine
        mat = context.material
        return mat and (engine in cls.COMPAT_ENGINES) and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout

        layout.use_property_split = True

        mat = context.material

        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Volume")


class EEVEE_MATERIAL_PT_displacement(MaterialButtonsPanel, Panel):
    bl_label = "Displacement"
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        engine = context.engine
        mat = context.material
        return mat and (engine in cls.COMPAT_ENGINES) and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout

        layout.use_property_split = True

        mat = context.material

        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Displacement")


class EEVEE_MATERIAL_PT_thickness(MaterialButtonsPanel, Panel):
    bl_label = "Thickness"
    bl_translation_context = i18n_contexts.id_material
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        engine = context.engine
        mat = context.material
        return mat and (engine in cls.COMPAT_ENGINES) and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout

        layout.use_property_split = True

        mat = context.material

        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Thickness")


def draw_material_surface_settings(layout, mat, is_eevee=True):
    col = layout.column(heading="Culling")
    col.prop(mat, "surface_cull_method", text="Camera")
    col.prop(mat, "use_backface_culling_shadow", text="Shadow")
    col.prop(mat, "use_backface_culling_lightprobe_volume", text="Light Probe Volume")
    col.prop(mat, "depth_offset_affect_lighting", text="Depth Offset Affects Lighting")

    if is_eevee:
        col = layout.column()
        col.prop(mat, "ztest_mode", text="ZTest")

        header, panel = layout.panel("material_surface_stencil_settings", default_closed=True)
        header.label(text="Stencil", text_ctxt="NPR")
        if panel:
            panel.use_property_split = True
            panel.use_property_decorate = False
            draw_material_stencil_settings(panel, mat)

        col = layout.column()
        col.enabled = mat.stencil_mode != 'MARKER_ONLY'
        col.prop(mat, "use_color_write", text="Color Write")
        col.prop(mat, "use_depth_write", text="Depth Write")

    col = layout.column(align=True)

    if is_eevee:
        col.prop(mat, "displacement_method", text="Displacement")
        col = col.column(align=True)

    # NOTE: "max_vertex_displacement" also drives the max offset when using Shadow Ray-cast with a custom Position.
    col.enabled = mat.displacement_method != 'BUMP' or is_eevee

    # Clarify that this is for displacement if the displacement method setting is not above.
    max_diplacement_text = "Max Distance" if is_eevee else "Max Displacement"
    col.prop(mat, "max_vertex_displacement", text=max_diplacement_text)

    if mat.displacement_method == 'DISPLACEMENT':
        layout.label(text="Unsupported displacement method", icon='STATUS_ERROR')

    if is_eevee:
        layout.prop(mat, "use_transparent_shadow")

    col = layout.column()
    col.prop(mat, "surface_render_method", text="Render Method")
    if mat.surface_render_method == 'BLENDED':
        col.prop(mat, "use_transparency_overlap", text="Transparency Overlap")
    elif mat.surface_render_method == 'DITHERED':
        col.prop(mat, "use_raytrace_refraction", text="Raytraced Transmission")

    col = layout.column()
    col.prop(mat, "thickness_mode", text="Thickness")
    if mat.surface_render_method == 'DITHERED':
        col.prop(mat, "use_thickness_from_shadow", text="From Shadow")


def draw_material_stencil_settings(layout, mat):
    layout.prop(mat, "stencil_mode", text="Mode")
    layout.prop(mat, "use_stencil", text="Enabled")
    if mat.stencil_mode != 'STANDARD':
        layout.label(text="Marker writes no color or depth")
        if any(op in {'INCREMENT_CLAMP', 'DECREMENT_CLAMP'} for op in (
                mat.stencil_pass_op, mat.stencil_fail_op, mat.stencil_zfail_op)):
            row = layout.row()
            row.alert = True
            row.label(text="Clamp operations are unsupported for early markers", icon='ERROR')
    if mat.stencil_mode == 'MARKER_ONLY' and not mat.use_stencil:
        layout.label(text="Marker disabled; surface stays hidden", icon='INFO')
    sub = layout.column(align=True)
    sub.active = mat.use_stencil
    sub.prop(mat, "stencil_order", text="Order")
    sub.prop(mat, "stencil_reference", text="Reference")
    draw_stencil_mask_bits(sub, mat, "Read Mask", "stencil_read_mask_bits")
    draw_stencil_mask_bits(sub, mat, "Write Mask", "stencil_write_mask_bits")
    sub.prop(mat, "stencil_test", text="Test")
    # Avoid generic "Pass" (official zh maps it to 通道 / render pass).
    sub.prop(mat, "stencil_pass_op", text="On Pass")
    sub.prop(mat, "stencil_fail_op", text="On Fail")
    sub.prop(mat, "stencil_zfail_op", text="On ZFail")


def draw_material_volume_settings(layout, mat, is_eevee=True):
    layout.prop(mat, "volume_intersection_method", text="Intersection" if is_eevee else "Volume Intersection")


def material_shader_compile_display_material(context):
    ob = context.object
    mat = getattr(context, "material", None)
    if mat is None and ob is not None:
        mat = ob.active_material
    if mat is None or ob is None:
        return mat

    depsgraph = context.evaluated_depsgraph_get()
    ob_eval = ob.evaluated_get(depsgraph)
    candidates = []

    def add_candidate(candidate):
        if candidate is not None and candidate not in candidates:
            candidates.append(candidate)

    add_candidate(ob_eval.active_material)
    for slot in getattr(ob_eval, "material_slots", ()):
        add_candidate(slot.material)
    data = getattr(ob_eval, "data", None)
    for data_mat in getattr(data, "materials", ()):
        add_candidate(data_mat)

    if not candidates:
        return mat

    mat_eval = None
    for candidate in candidates:
        candidate_orig = getattr(candidate, "original", None)
        if candidate_orig is not None and candidate_orig == mat:
            mat_eval = candidate
            break
        if candidate_orig is None and candidate.name == mat.name:
            mat_eval = candidate
            break

    if mat_eval is None:
        return mat

    if mat_eval.shader_compile_status != 'NOT_COMPILED':
        return mat_eval

    return mat


def material_shader_compile_time_text(compile_time):
    if compile_time > 10.0:
        return f"{compile_time:.3f} s"
    return f"{compile_time * 1000.0:.3f} ms"


def draw_material_shader_compilation_status(layout, mat):
    # Keep label and value as separate UI strings so gettext can translate each
    # piece. Runtime concatenation (e.g. "Status: " + name) produces dynamic
    # msgids that never match the catalog.
    status_names = {
        'NOT_COMPILED': "Not Compiled",
        'QUEUED': "Queued",
        'COMPILED': "Compiled",
        'FAILED': "Failed",
    }
    status = getattr(mat, "shader_compile_status", 'NOT_COMPILED')
    compile_time = getattr(mat, "shader_compile_time", 0.0)
    status_text = status_names.get(status, status)

    col = layout.column(align=True)

    row = col.row(align=True)
    row.label(text="Status")
    row.label(text=status_text)

    row = col.row(align=True)
    row.label(text="Compile Time")
    # Numeric timing string; do not run through translations.
    row.label(text=material_shader_compile_time_text(compile_time), translate=False)


def draw_material_settings(self, context):
    layout = self.layout
    layout.use_property_split = True
    layout.use_property_decorate = False

    mat = context.material

    draw_material_surface_settings(layout, mat, False)
    draw_material_volume_settings(layout, mat, False)


class EEVEE_MATERIAL_PT_viewport_settings(MaterialButtonsPanel, Panel):
    bl_label = "Settings"
    bl_context = "material"
    bl_parent_id = "MATERIAL_PT_viewport"
    COMPAT_ENGINES = {'BLENDER_RENDER'}

    def draw(self, context):
        draw_material_settings(self, context)


class EEVEE_MATERIAL_PT_settings(MaterialButtonsPanel, Panel):
    bl_label = "Settings"
    bl_context = "material"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material

        layout.prop(mat, "eevee_domain", text="Domain")
        layout.prop(mat, "pass_index")


class MATERIAL_OT_copy_ray_emission(bpy.types.Operator):
    """Copy the active material's Ray Emission mode to all editable materials on selected objects"""

    bl_idname = "material.copy_ray_emission"
    bl_label = "Copy Ray Emission to Selected Materials"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return bool(context.object and context.object.active_material and context.selected_objects)

    def execute(self, context):
        mode = context.object.active_material.pt_emission_mode
        materials = {slot.material for ob in context.selected_objects for slot in ob.material_slots
                     if slot.material and slot.material.is_editable}
        for mat in materials:
            mat.pt_emission_mode = mode
        self.report({'INFO'}, rpt_("Updated {:d} materials").format(len(materials)))
        return {'FINISHED'}


class EEVEE_MATERIAL_PT_settings_surface(MaterialButtonsPanel, Panel):
    bl_label = "Surface"
    bl_context = "material"
    bl_parent_id = "EEVEE_MATERIAL_PT_settings"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material

        draw_material_surface_settings(layout, mat)

        eevee = context.scene.eevee
        if eevee.use_raytracing and eevee.ray_tracing_method == 'PATH_TRACING':
            col = layout.column(heading="Path Tracing")
            row = col.row(align=True)
            row.prop(mat, "pt_emission_mode")
            row.operator("material.copy_ray_emission", text="", icon='COPYDOWN')
            col.prop(mat, "pt_dominant_bounce", text="Dominant Bounce")
            col.prop(mat, "pt_nested_priority", text="Nested Priority")
            col.prop(mat, "pt_psd_exclude", text="Disable Path Decomp")
            col.prop(mat, "pt_block_mv", text="Block Virtual MVs")

        ob = context.object
        if ob and ob.type == 'MESH':
            header, body = layout.panel("decal_response", default_closed=True)
            header.label(text="Decal Response")
            if body:
                if mat.surface_render_method != 'DITHERED':
                    body.label(text="Blended surfaces skip decals", icon='INFO')
                    return
                uses_outline_control = False
                if mat.node_tree:
                    visited_trees = set()
                    stack = [mat.node_tree]
                    while stack and not uses_outline_control:
                        nt = stack.pop()
                        if nt in visited_trees:
                            continue
                        visited_trees.add(nt)
                        for node in nt.nodes:
                            if node.mute:
                                continue
                            if node.bl_idname == 'ShaderNodeOutlineControl':
                                uses_outline_control = True
                                break
                            if node.type == 'GROUP' and node.node_tree is not None:
                                stack.append(node.node_tree)
                is_forward_surface = (
                    not uses_outline_control and
                    (not mat.use_depth_write or mat.ztest_mode != 'LESS_EQUAL')
                )
                if is_forward_surface:
                    body.label(text="Forward surfaces skip decals", icon='INFO')
                if not ob.receives_decals:
                    body.label(text="Decals disabled on this object", icon='INFO')
                sub = body.column()
                sub.enabled = not is_forward_surface
                sub.use_property_split = False
                for channel in DECAL_CHANNELS:
                    sub.prop(mat, "decal_receive_" + channel)
                sub.prop(mat, "decal_receive_final_color")


class EEVEE_MATERIAL_PT_settings_outline_shell(MaterialButtonsPanel, Panel):
    bl_label = "Outline Shell"
    bl_context = "material"
    bl_parent_id = "EEVEE_MATERIAL_PT_settings"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material

        has_node = mat.node_tree and any(
            node.type == 'OUTPUT_OUTLINE_SHELL' and not node.mute
            for node in mat.node_tree.nodes)
        if not has_node:
            layout.label(
                text="Add an Outline Shell Output node to enable",
                icon='INFO')
        layout.active = has_node

        blended = mat.outline_shell_transparency_method == 'BLENDED'
        col = layout.column()
        col.prop(mat, "outline_shell_transparency_method", text="Transparency")
        if mat.outline_shell_transparency_method == 'CLIP':
            col.prop(mat, "outline_shell_alpha_threshold", text="Alpha Threshold")

        col = layout.column()
        col.enabled = not blended
        col.prop(mat, "outline_shell_render_method", text="Render Method")

        col = layout.column(heading="Culling")
        col.prop(mat, "outline_shell_cull_method", text="Faces")

        col = layout.column()
        col.prop(mat, "outline_shell_ztest_mode", text="ZTest")
        row = col.row()
        row.enabled = not blended
        row.prop(mat, "use_outline_shell_depth_write", text="Depth Write")
        col.prop(mat, "use_outline_shell_shadow", text="Cast Shadow")
        col.prop(mat, "use_outline_shell_self_occlusion", text="Self Occlusion")
        if blended:
            layout.label(text="Blended uses Forward without depth or velocity", icon='INFO')

        col = layout.column()
        col.prop(mat, "max_vertex_displacement", text="Max Distance")


class EEVEE_MATERIAL_PT_settings_volume(MaterialButtonsPanel, Panel):
    bl_label = "Volume"
    bl_context = "material"
    bl_parent_id = "EEVEE_MATERIAL_PT_settings"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material

        draw_material_volume_settings(layout, mat)


class EEVEE_MATERIAL_PT_settings_shader_compilation(MaterialButtonsPanel, Panel):
    bl_label = "Shader Compilation"
    bl_context = "material"
    bl_parent_id = "EEVEE_MATERIAL_PT_settings"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = material_shader_compile_display_material(context)

        draw_material_shader_compilation_status(layout, mat)

        row = layout.row()
        row.use_property_split = False
        row.operator("material.recompile_shader", icon='FILE_REFRESH')


class MATERIAL_PT_viewport(MaterialButtonsPanel, Panel):
    bl_label = "Viewport Display"
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 10

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        mat = context.material

        col = layout.column()
        col.prop(mat, "diffuse_color", text="Color")
        col.prop(mat, "metallic")
        col.prop(mat, "roughness")


class MATERIAL_PT_lineart(MaterialButtonsPanel, Panel):
    bl_label = "Line Art"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 10

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        mat = context.material
        lineart = mat.lineart

        layout.prop(lineart, "use_material_mask", text="Material Mask")

        col = layout.column(align=True)
        col.active = lineart.use_material_mask
        row = col.row(align=True, heading="Masks")
        for i in range(8):
            row.prop(lineart, "use_material_mask_bits", text=" ", index=i, toggle=True)
            if i == 3:
                row = col.row(align=True)

        row = layout.row(align=True, heading="Custom Occlusion")
        row.prop(lineart, "mat_occlusion", text="Levels")

        row = layout.row(heading="Intersection Priority")
        row.prop(lineart, "use_intersection_priority_override", text="")
        subrow = row.row()
        subrow.active = lineart.use_intersection_priority_override
        subrow.prop(lineart, "intersection_priority", text="")


class MATERIAL_PT_animation(MaterialButtonsPanel, Panel, PropertiesAnimationMixin):
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        # MaterialButtonsPanel.poll ensures this is not None.
        material = context.material

        col = layout.column(align=True)
        col.label(text="Material")
        self.draw_action_and_slot_selector(context, col, material)

        if node_tree := material.node_tree:
            col = layout.column(align=True)
            col.label(text="Shader Node Tree")
            self.draw_action_and_slot_selector(context, col, node_tree)

        if npr_tree := material_npr_tree(material):
            col = layout.column(align=True)
            col.label(text="NPR Tree Action")
            self.draw_action_and_slot_selector(context, col, npr_tree)


classes = (
    MATERIAL_OT_copy_ray_emission,
    MATERIAL_OT_decal_solo,
    MATERIAL_MT_context_menu,
    MATERIAL_UL_matslots,
    MATERIAL_PT_preview,
    EEVEE_MATERIAL_PT_context_material,
    EEVEE_MATERIAL_PT_decal,
    EEVEE_MATERIAL_PT_surface,
    EEVEE_MATERIAL_PT_volume,
    EEVEE_MATERIAL_PT_displacement,
    EEVEE_MATERIAL_PT_thickness,
    EEVEE_MATERIAL_PT_settings,
    EEVEE_MATERIAL_PT_settings_surface,
    EEVEE_MATERIAL_PT_settings_outline_shell,
    EEVEE_MATERIAL_PT_settings_volume,
    EEVEE_MATERIAL_PT_settings_shader_compilation,
    MATERIAL_PT_lineart,
    MATERIAL_PT_viewport,
    EEVEE_MATERIAL_PT_viewport_settings,
    MATERIAL_PT_animation,
    MATERIAL_PT_custom_props,
)


if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
