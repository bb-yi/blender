# SPDX-FileCopyrightText: 2009-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from bpy.types import Operator, Panel
from bpy.props import EnumProperty
from bpy.app.translations import contexts as i18n_contexts


DECAL_CHANNELS = ("diffuse", "reflection", "roughness", "normal", "emission")
CHANNEL_ITEMS = tuple((key, key.title(), "") for key in DECAL_CHANNELS)
OVERRIDE_ITEMS = (
    ('INHERIT', "Inherit", "Use the shared material settings"),
    ('OFF', "Off", "Prevent this object from writing this channel"),
    ('WRITE', "Write", "Set the contribution for this object"),
)


class OBJECT_OT_decal_override(Operator):
    """Choose how this object overrides a decal channel"""
    bl_idname = "object.decal_override"
    bl_label = "Decal Channel Override"
    bl_options = {'UNDO', 'INTERNAL'}

    channel: EnumProperty(items=CHANNEL_ITEMS)
    mode: EnumProperty(items=OVERRIDE_ITEMS)

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.is_editable and ob.type == 'EMPTY' and
                ob.empty_display_type == 'DECAL' and ob.decal_material is not None)

    def execute(self, context):
        ob = context.object
        channel = self.channel
        override = "decal_override_" + channel
        write = "write_" + channel
        local = ob.decal_settings
        shared = ob.decal_material.decal_settings
        if self.mode == 'INHERIT':
            setattr(ob, override, False)
            return {'FINISHED'}

        # Seed an override from the effective shared contribution. Turning it off and
        # back on preserves the object's local adjustments.
        if not getattr(ob, override):
            if not shared.use_channels:
                setattr(local, channel, 1.0)
            elif getattr(shared, write):
                setattr(local, channel, getattr(shared, channel))
            if channel == 'normal':
                local.combine_normal = shared.combine_normal
            elif channel == 'emission':
                local.add_emission = shared.add_emission
        setattr(local, write, self.mode == 'WRITE')
        setattr(ob, override, True)
        return {'FINISHED'}


def draw_decal_modes(layout, settings, channel):
    if channel == 'normal':
        layout.prop(settings, "normal_mode")
    elif channel == 'emission':
        layout.prop(settings, "emission_mode")


def draw_decal_overrides(layout, ob):
    local = ob.decal_settings
    shared = ob.decal_material.decal_settings
    layout.use_property_split = False
    layout.use_property_decorate = False
    layout.prop(ob, "decal_override_final_color", text="Override Target / Blend")
    if ob.decal_override_final_color:
        layout.prop(local, "target", expand=True)
        if local.target == 'FINAL_COLOR':
            layout.prop(local, "color_blend")
            return
    elif shared.target == 'FINAL_COLOR':
        layout.label(text=f"Target: Final Color ({shared.color_blend.title()})", translate=False)
        return
    for channel in DECAL_CHANNELS:
        override = getattr(ob, "decal_override_" + channel)
        write = "write_" + channel
        mode = (2 if getattr(local, write) else 1) if override else 0
        row = layout.row(align=True)
        row.label(text=local.bl_rna.properties[channel].name)
        op = row.operator_menu_enum("object.decal_override", "mode", text=OVERRIDE_ITEMS[mode][1],
                                    text_ctxt=i18n_contexts.default)
        op.channel = channel
        if mode == 2:
            row.prop(local, channel, text="", slider=True)
            draw_decal_modes(layout, local, channel)
        elif mode == 0 and (not shared.use_channels or getattr(shared, write)):
            value = getattr(shared, channel) if shared.use_channels else 1.0
            row.label(text=f"{value:.3f}", translate=False)
        else:
            row.label(text="Off" if mode == 0 else "—")


class DataButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "data"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY')


class DATA_PT_empty(DataButtonsPanel, Panel):
    bl_label = "Empty"
    bl_translation_context = i18n_contexts.id_id

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        ob = context.object

        layout.prop(ob, "empty_display_type", text="Display As")
        if ob.empty_display_type == 'DECAL':
            layout.prop(ob, "decal_mode", text="Mode", expand=True)
            if ob.decal_mode == 'MESH':
                layout.prop(ob, "decal_source")
                layout.prop(ob, "decal_space", expand=True)
                layout.prop(ob, "decal_mesh_projection", expand=True)
                if ob.decal_mesh_projection == 'ORTHOGRAPHIC':
                    layout.prop(ob, "decal_projection_axis")
                    col = layout.column(align=True)
                    col.prop(ob, "decal_depth_front")
                    col.prop(ob, "decal_depth_back")
                    layout.prop(ob, "decal_angle_fade")
                else:
                    layout.prop(ob, "decal_max_distance")
            row = layout.row(align=True)
            row.template_ID(ob, "decal_material", new="material.new")
            if ob.decal_material and context.engine == 'BLENDER_EEVEE':
                row.prop_enum(context.space_data, "context", 'MATERIAL', text="", icon='MATERIAL')
            layout.prop(ob, "decal_opacity")
            layout.prop(ob, "decal_sort_order")
            if ob.decal_mode == 'PROJECT':
                header, body = layout.panel("decal_size", default_closed=False)
                header.label(text="Projection Size")
                if body:
                    col = body.column(align=True)
                    col.prop(ob, "decal_size", index=0, text="Width X")
                    col.prop(ob, "decal_size", index=1, text="Height Y")
                    col.prop(ob, "decal_size", index=2, text="Depth Z")
            if ob.decal_material and context.engine == 'BLENDER_EEVEE':
                header, body = layout.panel("decal_object_override", default_closed=True)
                header.label(text="Object Overrides")
                count = (sum(getattr(ob, "decal_override_" + key) for key in DECAL_CHANNELS) +
                         int(ob.decal_override_final_color))
                header.label(text=f"{count} / {len(DECAL_CHANNELS) + 1}", translate=False)
                if body:
                    draw_decal_overrides(body, ob)
            if context.engine == 'BLENDER_EEVEE':
                header, body = layout.panel("decal_linking", default_closed=True)
                header.label(text="Decal Linking")
                if body:
                    from bl_ui.properties_object import draw_receiver_linking
                    draw_receiver_linking(body, ob.light_linking)
            return
        layout.prop(ob, "empty_display_size", text="Size")

        if ob.empty_display_type == 'IMAGE':
            col = layout.column(align=True)
            col.prop(ob, "empty_image_offset", text="Offset X", index=0)
            col.prop(ob, "empty_image_offset", text="Y", index=1)

            col = layout.column()
            depth_row = col.row()
            depth_row.enabled = not ob.show_in_front
            depth_row.prop(ob, "empty_image_depth", text="Depth", expand=True)
            col.row().prop(ob, "empty_image_side", text="Side", expand=True)

            col = layout.column(heading="Show In", align=True)
            col.prop(ob, "show_empty_image_orthographic", text="Orthographic")
            col.prop(ob, "show_empty_image_perspective", text="Perspective")
            col.prop(ob, "show_empty_image_only_axis_aligned", text="Only Axis Aligned")

            col = layout.column(align=False, heading="Opacity")
            col.use_property_decorate = False
            row = col.row(align=True)
            sub = row.row(align=True)
            sub.prop(ob, "use_empty_image_alpha", text="")
            sub = sub.row(align=True)
            sub.active = ob.use_empty_image_alpha
            sub.prop(ob, "color", text="", index=3, slider=True)
            row.prop_decorator(ob, "color", index=3)


class DATA_PT_empty_image(DataButtonsPanel, Panel):
    bl_label = "Image"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'IMAGE')

    def draw(self, context):
        layout = self.layout
        ob = context.object
        layout.template_ID(ob, "data", open="image.open", unlink="object.unlink_data")
        layout.separator()
        layout.template_image(ob, "data", ob.image_user, compact=True)


classes = (
    OBJECT_OT_decal_override,
    DATA_PT_empty,
    DATA_PT_empty_image,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
