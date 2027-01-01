# SPDX-FileCopyrightText: 2009-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from bpy.types import Panel
from bpy.app.translations import contexts as i18n_contexts
from bpy.app.translations import pgettext_iface as iface_
from bl_ui.properties_grease_pencil_common import GreasePencilSimplifyPanel
from bl_ui.space_view3d import (
    VIEW3D_PT_shading_lighting,
    VIEW3D_PT_shading_color,
    VIEW3D_PT_shading_options,
    VIEW3D_PT_shading_cavity,
)
from bl_ui.utils import PresetPanel


class RenderButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "render"
    # COMPAT_ENGINES must be defined in each subclass, external engines can add themselves here

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)


class RENDER_PT_context(Panel):
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "render"
    bl_options = {'HIDE_HEADER'}
    bl_label = ""

    @classmethod
    def poll(cls, context):
        return context.scene

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        rd = scene.render

        if rd.has_multiple_engines:
            layout.prop(rd, "engine", text="Render Engine")


class RENDER_PT_color_management(RenderButtonsPanel, Panel):
    bl_label = "Color Management"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 100
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        import gpu

        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        scene = context.scene
        view = scene.view_settings

        flow = layout.grid_flow(row_major=True, columns=0, even_columns=False, even_rows=False, align=True)

        col = flow.column()
        col.prop(scene.display_settings, "display_device")

        col.separator()

        col.prop(view, "view_transform")
        col.prop(view, "look")

        if view.is_hdr and not context.window.support_hdr_color:
            row = col.split(factor=col.property_split_factor)
            row.label()

            if gpu.platform.backend_type_get() == 'OPENGL':
                row.label(text="HDR not supported with OpenGL backend", icon='STATUS_INFO')
            else:
                row.label(text="HDR display not supported", icon='STATUS_INFO')

        col = flow.column()
        col.prop(view, "exposure")
        col.prop(view, "gamma")


class RENDER_PT_color_management_working_space(RenderButtonsPanel, Panel):
    bl_label = "Working Space"
    bl_parent_id = "RENDER_PT_color_management"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        scene = context.scene
        blend_colorspace = context.blend_data.colorspace

        flow = layout.grid_flow(row_major=True, columns=0, even_columns=False, even_rows=False, align=True)

        col = flow.column()

        split = col.split(factor=col.property_split_factor)
        row = split.row()
        row.label(text="File")
        row.alignment = 'RIGHT'
        split.operator_menu_enum(
            "wm.set_working_color_space",
            "working_space",
            text=blend_colorspace.working_space,
            text_ctxt=i18n_contexts.color_management,
        )

        col.prop_with_menu(
            scene.sequencer_colorspace_settings,
            "name",
            text="Sequencer",
            menu="UI_MT_color_space_select")


class RENDER_PT_color_management_advanced(RenderButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "RENDER_PT_color_management"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        scene = context.scene

        col = layout.column()
        col.active = scene.view_settings.support_emulation
        col.prop(scene.display_settings, "emulation")

        colorspace = context.blend_data.colorspace
        source = colorspace.bl_rna.properties["ocio_config_source"].enum_items[colorspace.ocio_config_source]

        split = layout.split(factor=layout.property_split_factor)
        row = split.row()
        row.alignment = 'RIGHT'
        row.label(text="OpenColorIO Config")
        col = split.column()
        col.active = False
        col.label(text=source.name)
        if colorspace.ocio_config_source != 'BLENDER' and colorspace.ocio_config_path:
            col.label(text=colorspace.ocio_config_path, translate=False)


class RENDER_PT_color_management_curves(RenderButtonsPanel, Panel):
    bl_label = "Curves"
    bl_parent_id = "RENDER_PT_color_management"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw_header(self, context):

        scene = context.scene
        view = scene.view_settings

        self.layout.prop(view, "use_curve_mapping", text="")

    def draw(self, context):
        layout = self.layout

        scene = context.scene
        view = scene.view_settings

        layout.use_property_split = False
        layout.use_property_decorate = False  # No animation.

        layout.active = view.use_curve_mapping

        layout.template_curve_mapping(view, "curve_mapping", type='COLOR', levels=True)


class RENDER_PT_color_management_white_balance_presets(PresetPanel, Panel):
    bl_label = "White Balance Presets"
    preset_subdir = "color_management/white_balance"
    preset_operator = "script.execute_preset"
    preset_add_operator = "render.color_management_white_balance_preset_add"


class RENDER_PT_color_management_white_balance(RenderButtonsPanel, Panel):
    bl_label = "White Balance"
    bl_parent_id = "RENDER_PT_color_management"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw_header(self, context):
        scene = context.scene
        view = scene.view_settings

        self.layout.prop(view, "use_white_balance", text="")

    def draw_header_preset(self, context):
        layout = self.layout

        RENDER_PT_color_management_white_balance_presets.draw_panel_header(layout)

        eye = layout.operator("ui.eyedropper_color", text="", icon='EYEDROPPER')
        eye.prop_data_path = "scene.view_settings.white_balance_whitepoint"

    def draw(self, context):
        layout = self.layout

        scene = context.scene
        view = scene.view_settings

        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        layout.active = view.use_white_balance

        col = layout.column()
        col.prop(view, "white_balance_temperature")
        col.prop(view, "white_balance_tint")


class RENDER_PT_eevee_motion_blur(RenderButtonsPanel, Panel):
    bl_label = "Motion Blur"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        scene = context.scene
        props = scene.render
        self.layout.prop(props, "use_motion_blur", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        scene = context.scene
        props = scene.render
        eevee_props = scene.eevee

        layout.active = props.use_motion_blur
        col = layout.column()
        col.prop(props, "motion_blur_position", text="Position")
        col.prop(props, "motion_blur_shutter")
        col.separator()
        col.prop(eevee_props, "motion_blur_depth_scale")
        col.prop(eevee_props, "motion_blur_max")
        col.prop(eevee_props, "motion_blur_steps", text="Steps")


class RENDER_PT_eevee_motion_blur_curve(RenderButtonsPanel, Panel):
    bl_label = "Shutter Curve"
    bl_parent_id = "RENDER_PT_eevee_motion_blur"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        rd = scene.render
        layout.active = rd.use_motion_blur

        col = layout.column()

        col.template_curve_mapping(rd, "motion_blur_shutter_curve")

        col = layout.column(align=True)
        row = col.row(align=True)
        row.operator("render.shutter_curve_preset", icon='SMOOTHCURVE', text="").shape = 'SMOOTH'
        row.operator("render.shutter_curve_preset", icon='SPHERECURVE', text="").shape = 'ROUND'
        row.operator("render.shutter_curve_preset", icon='ROOTCURVE', text="").shape = 'ROOT'
        row.operator("render.shutter_curve_preset", icon='SHARPCURVE', text="").shape = 'SHARP'
        row.operator("render.shutter_curve_preset", icon='LINCURVE', text="").shape = 'LINE'
        row.operator("render.shutter_curve_preset", icon='NOCURVE', text="").shape = 'MAX'


class RENDER_PT_eevee_bake(RenderButtonsPanel, Panel):
    bl_label = "Bake"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        bake = scene.render.bake

        layout.operator("object.bake", text="Bake Color", icon='RENDER_STILL').type = 'EMIT'

        col = layout.column(align=True)
        col.prop(bake, "target", text="Target")
        col.prop(bake, "use_clear", text="Clear Target")
        col.prop(bake, "margin")
        col.prop(bake, "margin_type")


class RENDER_PT_eevee_depth_of_field(RenderButtonsPanel, Panel):
    bl_label = "Depth of Field"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        scene = context.scene
        props = scene.eevee

        col = layout.column()
        col.prop(props, "bokeh_max_size")
        col.prop(props, "bokeh_threshold")
        col.prop(props, "bokeh_neighbor_max")

        col = layout.column(align=False, heading="Jitter Camera")
        row = col.row(align=True)
        sub = row.row(align=True)
        sub.prop(props, "use_bokeh_jittered", text="")
        sub = sub.row(align=True)
        sub.active = props.use_bokeh_jittered
        sub.prop(props, "bokeh_overblur")


class RENDER_PT_eevee_volumes(RenderButtonsPanel, Panel):
    bl_label = "Volumes"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        props = scene.eevee

        layout.prop(props, "volumetric_method")
        if props.volumetric_method == 'HYBRID':
            col = layout.column(align=True)
            col.prop(props, "volumetric_multiple_scattering")
            if not props.use_volumetric_shadows:
                col.label(text="Multiple scattering needs volume shadows", icon='INFO')
            col.prop(props, "use_volumetric_detail")
            if props.use_volumetric_detail:
                col.prop(props, "volumetric_detail_scale")
                layers = min(256, props.volumetric_samples * props.volumetric_detail_scale)
                col.label(text=iface_("Detail Steps: {:d}").format(layers), translate=False)

        col = layout.column(align=True)
        col.prop(props, "volumetric_tile_size", text="Resolution")
        col.prop(props, "volumetric_samples", text="Steps")
        col.prop(props, "volumetric_sample_distribution", text="Distribution")

        col = layout.column()
        col.prop(props, "volumetric_ray_depth", text="Max Depth")


class RENDER_PT_eevee_volumes_range(RenderButtonsPanel, Panel):
    bl_label = "Custom Range"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_volumes"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        scene = context.scene
        props = scene.eevee
        self.layout.prop(props, "use_volume_custom_range", text="")

    def draw(self, context):
        scene = context.scene
        props = scene.eevee

        layout = self.layout
        layout.active = props.use_volume_custom_range
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(align=True)
        col.prop(props, "volumetric_start")
        col.prop(props, "volumetric_end")


class RENDER_PT_eevee_raytracing_presets(PresetPanel, Panel):
    bl_label = "Raytracing Presets"
    preset_subdir = "eevee/raytracing"
    preset_operator = "script.execute_preset"
    preset_add_operator = "render.eevee_raytracing_preset_add"


class RENDER_PT_eevee_raytracing(RenderButtonsPanel, Panel):
    bl_label = "Raytracing"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        props = context.scene.eevee
        self.layout.prop(props, "use_raytracing", text="")

    def draw_header_preset(self, _context):
        RENDER_PT_eevee_raytracing_presets.draw_panel_header(self.layout)

    def draw(self, context):
        scene = context.scene
        props = scene.eevee

        layout = self.layout
        layout.active = props.use_raytracing
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column()
        col.prop(props, "ray_tracing_method", text="Method")

        options = props.ray_tracing_options
        if props.ray_tracing_method == 'PATH_TRACING':
            is_ref = props.pathtracing_use_reference

            col = layout.column(align=True)
            col.prop(props, "pathtracing_use_reference")
            col.prop(props, "pathtracing_viewport_scale")
            if props.pathtracing_seq_enable and props.pathtracing_seq_mode == 'UNBIASED_FINAL':
                split = col.split(factor=0.4, align=True)
                split.enabled = False
                label = split.row()
                label.alignment = 'RIGHT'
                label.label(text="Render Tracing Scale")
                split.label(text="100% (Unbiased Final)")
            else:
                col.prop(props, "pathtracing_render_scale")

            col = layout.column(align=True)
            col.prop(props, "pathtracing_tracing_backend", text="Backend")
            if props.pathtracing_tracing_backend == 'AUTO':
                info = col.row(align=True)
                info.enabled = False
                split = info.split(factor=0.4, align=True)
                split.label(text="")
                split.label(text=f"→ {props.pathtracing_active_tracing_backend}")
            sub = col.column(align=True)
            sub.active = not is_ref
            sub.prop(props, "pathtracing_denoiser_backend", text="Denoiser")
            if not is_ref and props.pathtracing_denoiser_backend in {'AUTO', 'OIDN3'}:
                info = sub.row(align=True)
                info.enabled = False
                split = info.split(factor=0.4, align=True)
                split.label(text="")
                split.label(text=f"→ {props.pathtracing_active_denoiser_backend}")

        if props.ray_tracing_method in {'SCREEN', 'PROBE'}:
            if not props.is_hardware_raytracing_supported:
                if options.use_hardware_shadows:
                    col.label(text="Hardware shadows unsupported on this GPU; disable to use shadow maps", icon='ERROR')
                else:
                    col.label(text="Hardware shadows require NVIDIA RTX and Vulkan", icon='INFO')
            toggle = col.row()
            toggle.active = props.is_hardware_raytracing_supported or options.use_hardware_shadows
            toggle.prop(options, "use_hardware_shadows")
            if options.use_hardware_shadows:
                sub = col.column(align=True)
                sub.active = props.is_hardware_raytracing_supported
                sub.prop(props, "hardware_raytracing_shadow_samples")
                sub.prop(props, "hardware_raytracing_shadow_color_intensity")
                sub.prop(props, "hardware_raytracing_shadow_transparency")

        if props.ray_tracing_method != 'PATH_TRACING':
            col.prop(options, "resolution_scale")


class RENDER_PT_eevee_pathtracing_sampling(RenderButtonsPanel, Panel):
    bl_label = "Sampling & Performance"
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        eevee = context.scene.eevee
        return (context.engine in cls.COMPAT_ENGINES) and eevee.use_raytracing and eevee.ray_tracing_method == 'PATH_TRACING'

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        col = layout.column(align=True)
        col.prop(props, "pathtracing_max_bounces", text="Max Bounces")
        col.prop(props, "pathtracing_diffuse_bounces", text="Diffuse Bounces")
        col.prop(props, "clamp_surface_direct", text="Clamp Direct")
        col.prop(props, "clamp_surface_indirect", text="Clamp Indirect")

        col = layout.column(align=True)
        col.prop(props, "pathtracing_samples_per_pixel", text="Paths per Sample")
        col.prop(props, "pathtracing_use_custom_samples", text="Custom PT Samples")
        custom_col = col.column(align=True)
        custom_col.active = props.pathtracing_use_custom_samples
        custom_col.prop(props, "pathtracing_viewport_samples", text="Viewport Samples")
        custom_col.prop(props, "pathtracing_render_samples", text="Render Samples")

        col = layout.column(align=True)
        col.prop(props, "use_pathtracing_cycles_alignment", text="Cycles Alignment")

        col = layout.column()
        col.prop(props, "pathtracing_use_rr")
        sub = col.column()
        sub.active = not props.pathtracing_use_reference
        sub.prop(props, "pathtracing_realtime_1spp")


class RENDER_PT_eevee_pathtracing_gi(RenderButtonsPanel, Panel):
    bl_label = "Guiding & Caches"
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        eevee = context.scene.eevee
        return (context.engine in cls.COMPAT_ENGINES) and eevee.use_raytracing and eevee.ray_tracing_method == 'PATH_TRACING'

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee
        layout.active = not props.pathtracing_use_reference

        col = layout.column()
        col.prop(props, "pathtracing_use_sharc")
        sub = col.column(align=True)
        sub.active = props.pathtracing_use_sharc
        sub.prop(props, "pathtracing_sharc_scale", text="Voxel Scale")
        sub.prop(props, "pathtracing_sharc_roughness", text="Min Roughness")

        col.separator()
        col.prop(props, "pathtracing_use_neeat")
        sub = col.column(align=True)
        sub.active = props.pathtracing_use_neeat
        sub.prop(props, "pathtracing_light_sampling", text="Reservoir")
        sub.prop(props, "pathtracing_neeat_candidates", text="Candidates")
        sub.prop(props, "pathtracing_max_emissive_triangles")

        col.separator()
        col.prop(props, "pathtracing_use_caustics")
        sub = col.column(align=True)
        sub.active = props.pathtracing_use_caustics
        sub.prop(props, "pathtracing_caustic_grid", text="Photon Grid")

        col.separator()
        col.prop(props, "pathtracing_use_restir_gi")


class RENDER_PT_eevee_pathtracing_effects(RenderButtonsPanel, Panel):
    bl_label = "Ray-Traced Effects"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        eevee = context.scene.eevee
        return (context.engine in cls.COMPAT_ENGINES) and eevee.use_raytracing and eevee.ray_tracing_method == 'PATH_TRACING'

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee
        is_ref = props.pathtracing_use_reference

        col = layout.column()
        psr = col.row()
        psr.active = not is_ref
        psr.prop(props, "pathtracing_use_psr")
        col.prop(props, "pathtracing_use_sss")
        col.prop(props, "pathtracing_use_hair")
        col.prop(props, "pathtracing_use_volume")
        sub = col.column(align=True)
        sub.active = props.pathtracing_use_volume
        sub.prop(props, "pathtracing_volume_mode", text="Volume Mode")
        sub.prop(props, "pathtracing_volume_steps", text="Volume Steps")


class RENDER_PT_eevee_pathtracing_sequence(RenderButtonsPanel, Panel):
    bl_label = "Sequence Render System"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        eevee = context.scene.eevee
        return (context.engine in cls.COMPAT_ENGINES) and eevee.use_raytracing and eevee.ray_tracing_method == 'PATH_TRACING'

    def draw_header(self, context):
        props = context.scene.eevee
        self.layout.prop(props, "pathtracing_seq_enable", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee
        layout.active = props.pathtracing_seq_enable

        is_unbiased = (props.pathtracing_seq_mode == 'UNBIASED_FINAL')
        is_fast_1spp = (props.pathtracing_seq_mode == 'FAST_1SPP')
        col = layout.column()
        col.prop(props, "pathtracing_seq_mode")
        row_spp = col.row()
        row_spp.active = not is_fast_1spp
        row_spp.prop(props, "pathtracing_seq_samples")

        sub = col.column(align=True)
        sub.active = not is_unbiased
        sub.prop(props, "pathtracing_seq_discard_first")
        sub.prop(props, "pathtracing_seq_warmup")
        sub.prop(props, "pathtracing_seq_cut_distance")
        sub.prop(props, "pathtracing_seq_cut_angle")
        sub.prop(props, "pathtracing_seq_sharc_policy")
        sub.prop(props, "pathtracing_seq_lock_exposure")
        sub.prop(props, "pathtracing_seq_use_deform_mv")


class RENDER_PT_eevee_raytracing_sequence(RenderButtonsPanel, Panel):
    bl_label = "Sequence Render System"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        eevee = context.scene.eevee
        return (
            (context.engine in cls.COMPAT_ENGINES)
            and eevee.use_raytracing
            and eevee.ray_tracing_method in {'SCREEN', 'PROBE'}
        )

    def draw_header(self, context):
        props = context.scene.eevee
        self.layout.prop(props, "raytracing_seq_enable", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee
        layout.active = props.raytracing_seq_enable

        col = layout.column()
        col.prop(props, "raytracing_seq_samples")

        sub = col.column(align=True)
        sub.prop(props, "raytracing_seq_warmup")
        sub.prop(props, "raytracing_seq_discard_first")
        sub.prop(props, "raytracing_seq_cut_distance")
        sub.prop(props, "raytracing_seq_cut_angle")
        sub.prop(props, "raytracing_seq_use_deform_mv")
        sub.prop(props, "raytracing_seq_reuse_volume")


class RENDER_PT_eevee_pathtracing_debug(RenderButtonsPanel, Panel):
    bl_label = "Output & Diagnostics"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        eevee = context.scene.eevee
        return (context.engine in cls.COMPAT_ENGINES) and eevee.use_raytracing and eevee.ray_tracing_method == 'PATH_TRACING'

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee
        is_ref = props.pathtracing_use_reference

        col = layout.column()
        col.active = not is_ref
        col.prop(props, "pathtracing_use_denoise")
        sub = col.column()
        sub.active = (not is_ref) and (props.pathtracing_denoiser_backend == 'NRD_SH')
        sub.prop(props, "pathtracing_use_direct")
        sub.prop(props, "pathtracing_use_diffuse")
        sub.prop(props, "pathtracing_use_specular")
        sub.prop(props, "pathtracing_use_validation")

        col = layout.column()
        col.prop(props, "pathtracing_debug_view")

        if (not is_ref) and props.pathtracing_use_denoise and (
            props.pathtracing_denoiser_backend in {'AUTO', 'DLSS_RR'}
        ):
            col = layout.column(align=True)
            col.separator()
            col.prop(props, "pathtracing_dlss_preset", text="DLSS Preset")
            col.prop(props, "pathtracing_dlss_spec_reproj", text="Spec Reproj")
            col.prop(props, "pathtracing_dlss_jitter_sign", text="Jitter Sign")
            col.prop(props, "pathtracing_dlss_mv_sign", text="MV Sign")
            col.prop(props, "pathtracing_dlss_auto_exp", text="Auto Exposure")
            col.prop(props, "pathtracing_dlss_exp_boost", text="Pre-Exp Boost")
            col.prop(props, "pathtracing_dlss_rcas", text="DLSS RCAS")


class RENDER_PT_eevee_screen_trace(RenderButtonsPanel, Panel):
    bl_label = "Screen Tracing"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        scene = context.scene
        props = scene.eevee

        layout = self.layout
        layout.active = props.use_raytracing
        layout.use_property_split = True
        layout.use_property_decorate = False

        props = context.scene.eevee.ray_tracing_options

        use_screen_trace = (context.scene.eevee.ray_tracing_method == 'SCREEN')

        col = layout.column()
        sub = col.column(align=False)
        sub.active = use_screen_trace
        sub.prop(props, "screen_trace_quality", text="Precision")
        sub.prop(props, "screen_trace_thickness", text="Thickness")

        col = col.column(align=False, heading="Backface")
        row = col.row(align=True)
        sub = row.row(align=True)
        sub.active = use_screen_trace or context.scene.eevee.use_fast_gi
        sub.prop(props, "use_backface_hit", text="")
        sub = sub.row(align=True)
        sub.active = props.use_backface_hit
        sub.prop(props, "backface_radiance_scale", text="")


class RENDER_PT_eevee_gi_approximation(RenderButtonsPanel, Panel):
    bl_label = "Fast GI Approximation"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        self.layout.active = context.scene.eevee.use_raytracing
        props = context.scene.eevee
        self.layout.prop(props, "use_fast_gi", text="")

    def draw(self, context):
        scene = context.scene
        props = scene.eevee
        options = scene.eevee.ray_tracing_options

        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column()
        col.active = props.use_raytracing and props.use_fast_gi
        col.prop(options, "trace_max_roughness", text="Threshold")

        is_valid = props.use_raytracing and props.use_fast_gi and props.ray_tracing_options.trace_max_roughness < 1

        col = layout.column()
        col.active = is_valid
        col.prop(props, "fast_gi_method")
        col.prop(props, "fast_gi_resolution", text="Resolution")

        sub = col.column(align=True)
        sub.prop(props, "fast_gi_ray_count", text="Rays")
        sub.prop(props, "fast_gi_step_count", text="Steps")
        sub.prop(props, "fast_gi_quality", text="Precision")

        sub = col.column(align=True)
        sub.prop(props, "fast_gi_distance")
        sub.prop(props, "fast_gi_thickness_near")

        col.prop(props, "fast_gi_bias", text="Bias")


class RENDER_PT_eevee_denoise(RenderButtonsPanel, Panel):
    bl_label = "Denoising"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_raytracing"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        self.layout.active = context.scene.eevee.use_raytracing
        props = context.scene.eevee.ray_tracing_options
        self.layout.prop(props, "use_denoise", text="")

    def draw(self, context):
        scene = context.scene
        props = scene.eevee

        layout = self.layout
        layout.active = props.use_raytracing
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee.ray_tracing_options

        col = layout.column(align=True)

        row = col.row()
        row.active = props.use_denoise
        row.prop(props, "denoise_spatial")

        row = col.row()
        row.active = props.use_denoise and props.denoise_spatial
        row.prop(props, "denoise_temporal")

        row = col.row()
        row.active = props.use_denoise and props.denoise_spatial and props.denoise_temporal
        row.prop(props, "denoise_bilateral")


class RENDER_PT_eevee_light_paths(RenderButtonsPanel, Panel):
    bl_label = "Light Paths"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        self.layout.prop(context.scene.eevee, "npr_forward_refraction_mode")


class RENDER_PT_eevee_clamping(RenderButtonsPanel, Panel):
    bl_label = "Clamping"
    bl_parent_id = "RENDER_PT_eevee_light_paths"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        pass


class RENDER_PT_eevee_clamping_surface(RenderButtonsPanel, Panel):
    bl_label = "Surface"
    bl_parent_id = "RENDER_PT_eevee_clamping"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        scene = context.scene
        props = scene.eevee

        col = layout.column(align=True)
        col.prop(props, "clamp_surface_direct", text="Direct Light")
        col.prop(props, "clamp_surface_indirect", text="Indirect Light")


class RENDER_PT_eevee_clamping_volume(RenderButtonsPanel, Panel):
    bl_label = "Volume"
    bl_parent_id = "RENDER_PT_eevee_clamping"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        scene = context.scene
        props = scene.eevee

        col = layout.column(align=True)
        col.prop(props, "clamp_volume_direct", text="Direct Light")
        col.prop(props, "clamp_volume_indirect", text="Indirect Light")


class RENDER_PT_eevee_light_paths_intensity(RenderButtonsPanel, Panel):
    bl_label = "Intensity"
    bl_parent_id = "RENDER_PT_eevee_light_paths"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        scene = context.scene
        props = scene.eevee

        col = layout.column(align=True)
        col.prop(props, "direct_light_intensity", text="Direct Light")
        col.prop(props, "indirect_light_intensity", text="Indirect Light")


class RENDER_PT_eevee_sampling_shadows(RenderButtonsPanel, Panel):
    bl_label = "Shadows"
    bl_parent_id = "RENDER_PT_eevee_sampling"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        scene = context.scene
        props = scene.eevee
        self.layout.prop(props, "use_shadows", text="")

    def draw(self, context):
        scene = context.scene
        props = scene.eevee

        layout = self.layout
        layout.active = props.use_shadows
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(heading="Tracing", align=True)
        col.prop(props, "shadow_ray_count", text="Rays")
        col.prop(props, "shadow_step_count", text="Steps")

        col = layout.column(align=False, heading="Volume Shadows")
        row = col.row(align=True)
        sub = row.row(align=True)
        sub.prop(props, "use_volumetric_shadows", text="")
        sub = sub.row(align=True)
        sub.active = props.use_volumetric_shadows
        sub.prop(props, "volumetric_shadow_samples", text="Steps")

        col = layout.column()
        col.prop(props, "shadow_resolution_scale", text="Resolution")


class RENDER_PT_eevee_sampling(RenderButtonsPanel, Panel):
    bl_label = "Sampling"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        pass


class RENDER_PT_eevee_sampling_viewport(RenderButtonsPanel, Panel):
    bl_label = "Viewport"
    bl_parent_id = "RENDER_PT_eevee_sampling"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        props = scene.eevee

        col = layout.column()
        col.prop(props, "taa_samples", text="Samples")
        col.prop(props, "use_taa_reprojection", text="Temporal Reprojection")
        col.prop(props, "use_shadow_jitter_viewport", text="Jittered Shadows")

        # Add SSS sample count here.


class RENDER_PT_eevee_dlss5(RenderButtonsPanel, Panel):
    bl_label = "DLSS5"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        import gpu

        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        props = context.scene.eevee
        runtime_backend = gpu.platform.backend_type_get()
        pref_backend = context.preferences.system.gpu_backend
        is_vulkan = runtime_backend == 'VULKAN'

        row = layout.row()
        row.label(
            text="GPU Backend: %s" % runtime_backend,
            icon='INFO' if is_vulkan else 'ERROR',
        )

        if not is_vulkan:
            warn = layout.column(align=True)
            warn.label(text="DLSSNR 未运行，需要 Vulkan 并重启", icon='ERROR')
            if pref_backend != 'VULKAN':
                warn.label(text="偏好设置 → 系统 → GPU Backend 设为 Vulkan 后重启")
            else:
                warn.label(text="偏好已是 Vulkan，请完全退出后重启当前进程")

        sr = layout.column(align=True)
        sr.enabled = is_vulkan
        sr.prop(props, "dlss_sr_viewport_quality")
        if props.dlss_sr_viewport_quality == 'CUSTOM':
            sr.prop(props, "dlss_sr_viewport_percentage", slider=True)
        sr.prop(props, "dlss_sr_render_quality")
        if props.dlss_sr_render_quality == 'CUSTOM':
            sr.prop(props, "dlss_sr_render_percentage", slider=True)
        layout.label(text="Viewport SR: " + props.dlss_sr_viewport_status)
        layout.label(text="Render SR: " + props.dlss_sr_render_status)
        layout.separator()
        layout.prop(props, "dlss5_mode")
        layout.label(text="Viewport NR: " + props.dlss5_viewport_status)
        layout.label(text="Render NR: " + props.dlss5_render_status)

        enabled = (props.dlss5_mode == 'DLSSNR') and is_vulkan
        col = layout.column(align=True)
        col.active = enabled
        col.enabled = is_vulkan
        col.prop(props, "dlss5_intensity")
        col.prop(props, "dlss5_style")
        col.prop(props, "dlss5_local_tone_strength")
        col.prop(props, "dlss5_local_structure_strength")
        col.prop(props, "dlss5_skin_structure_strength")
        col.prop(props, "dlss5_use_auto_mask")
        col.prop(props, "dlss5_ui_correction")
        col = layout.column(align=True)
        col.active = is_vulkan
        col.prop(props, "dlss5_mask_aov")
        if props.dlss5_mask_aov:
            col.prop(props, "dlss5_mask_invert")
            col.prop(props, "dlss5_mask_aov_output")
            aov = context.view_layer.aovs.get(props.dlss5_mask_aov)
            if aov is None or aov.type != 'VALUE' or not aov.is_valid:
                col.label(text="遮罩 AOV 缺失或无效：NR 将旁路", icon='ERROR')
            elif not props.dlss5_mask_aov_output:
                col.label(text="SR 时遮罩重采样输出；启用精确输出将使用原生渲染")
        if enabled:
            layout.label(text="NR 在 SR／Film 之后增强；遮罩不关闭 SR")


class RENDER_PT_eevee_sampling_render(RenderButtonsPanel, Panel):
    bl_label = "Render"
    bl_parent_id = "RENDER_PT_eevee_sampling"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        props = scene.eevee

        col = layout.column(align=True)
        col.prop(props, "taa_render_samples", text="Samples")
        col.prop(props, "time_limit")

        # Add SSS sample count here.


class RENDER_PT_eevee_sampling_advanced(RenderButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "RENDER_PT_eevee_sampling"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        props = scene.eevee

        col = layout.column()
        col.prop(props, "light_threshold")


class RENDER_PT_eevee_geometry_lines(RenderButtonsPanel, Panel):
    bl_label = "Geometry Lines"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_geometry_lines", text="")

    def draw(self, context):
        layout = self.layout
        layout.template_ID(context.scene.eevee, "geometry_line_tree", new="scene.npr_line_tree_new")
        layout.label(text="Edit the scene in a Geometry Lines node editor.")


class RENDER_PT_eevee_outline(RenderButtonsPanel, Panel):
    bl_label = "Outline"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        props = context.scene.eevee
        self.layout.prop(props, "use_outline", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column()
        col.active = context.scene.eevee.use_outline
        col.prop(context.scene.eevee, "outline_viewport_resolution")
        col.prop(context.scene.eevee, "outline_surface_identity")
        col.label(text="Uses Outline Control nodes and the Outline render pass.")


class RENDER_PT_eevee_film(RenderButtonsPanel, Panel):
    bl_label = "Film"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        scene = context.scene
        rd = scene.render
        props = scene.eevee

        col = layout.column()
        col.prop(rd, "filter_size")
        col.prop(rd, "film_transparent", text="Transparent")

        col = layout.column(align=False, heading="Overscan")
        row = col.row(align=True)
        sub = row.row(align=True)
        sub.prop(props, "use_overscan", text="")
        sub = sub.row(align=True)
        sub.active = props.use_overscan
        sub.prop(props, "overscan_size", text="")


def draw_curves_settings(self, context):
    layout = self.layout
    scene = context.scene
    rd = scene.render

    layout.use_property_split = True
    layout.use_property_decorate = False  # No animation.

    layout.prop(rd, "hair_type", text="Shape", expand=True)
    layout.prop(rd, "hair_subdiv")


class RENDER_PT_eevee_hair(RenderButtonsPanel, Panel):
    bl_label = "Curves"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE', 'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        draw_curves_settings(self, context)


class RENDER_PT_eevee_performance(RenderButtonsPanel, Panel):
    bl_label = "Performance"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        scene = context.scene
        rd = scene.render

        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        layout.prop(rd, "use_high_quality_normals")
        layout.prop(rd, "anisotropic_filter")


class CompositorPerformanceButtonsPanel:
    bl_label = "Compositor"

    def draw(self, context):
        layout = self.layout
        scene = context.scene
        rd = scene.render

        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column()
        row = col.row()
        row.prop(rd, "compositor_device", text="Device", expand=True)
        if rd.compositor_device == 'GPU':
            col.prop(rd, "compositor_precision", text="Precision")


class CompositorDenoisePerformanceButtonsPanel:
    bl_label = "Denoise Nodes"

    def draw(self, context):
        layout = self.layout
        scene = context.scene
        rd = scene.render

        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column()
        row = col.row()
        row.prop(rd, "compositor_denoise_device", text="Denoising Device", expand=True)
        col.prop(rd, "compositor_denoise_preview_quality", text="Preview Quality")
        col.prop(rd, "compositor_denoise_final_quality", text="Final Quality")


class RENDER_PT_eevee_performance_compositor(RenderButtonsPanel, CompositorPerformanceButtonsPanel, Panel):
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_performance"
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }


class RENDER_PT_eevee_performance_compositor_denoise_settings(
        RenderButtonsPanel, CompositorDenoisePerformanceButtonsPanel, Panel,
):
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_eevee_performance_compositor"
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }


class RENDER_PT_eevee_performance_memory(RenderButtonsPanel, Panel):
    bl_label = "Memory"
    bl_parent_id = "RENDER_PT_eevee_performance"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        props = scene.eevee

        layout.prop(props, "shadow_pool_size", text="Shadow Pool")
        layout.prop(props, "gi_irradiance_pool_size", text="Light Probes Volume Pool")


class RENDER_PT_eevee_performance_profiler(RenderButtonsPanel, Panel):
    bl_label = "Performance Profiler"
    bl_parent_id = "RENDER_PT_eevee_performance"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_performance_profiler", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = False
        layout.use_property_decorate = False

        eevee = context.scene.eevee
        col = layout.column(align=True)
        col.active = eevee.use_performance_profiler
        col.prop(eevee, "use_performance_profiler_gpu", text="GPU Timings (Vulkan)")
        sub = col.column(align=True)
        sub.active = eevee.use_performance_profiler_gpu
        sub.prop(eevee, "use_performance_profiler_gpu_strict", text="Strict GPU Barriers")
        col.separator()
        col.prop(eevee, "use_performance_profiler_nav_hold", text="Hold Last Nav Snapshot")
        col.prop(eevee, "use_performance_profiler_pause", text="Pause Viewport")
        col.prop(eevee, "use_performance_profiler_time_sort", text="Sort by Time")
        col.prop(eevee, "use_performance_profiler_stage_list", text="HUD Top 5 Bottlenecks")
        col.prop(eevee, "use_performance_profiler_per_sample", text="Per-Sample (Final Render)")

        avg_row = layout.row(align=True)
        avg_row.active = eevee.use_performance_profiler
        avg_row.prop(eevee, "performance_profiler_average_window", text="Avg Window")

        if eevee.use_performance_profiler:
            summary = eevee.performance_profiler_viewport_summary
            if summary:
                box = layout.box()
                bcol = box.column(align=True)
                for idx, line in enumerate(summary.splitlines()):
                    if line.strip():
                        bcol.label(text=line.strip(), icon='TIME' if idx == 0 else 'NONE')


class RENDER_PT_eevee_performance_viewport(RenderButtonsPanel, Panel):
    bl_label = "Viewport"
    bl_parent_id = "RENDER_PT_eevee_performance"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        rd = scene.render

        col = layout.column()
        col.prop(rd, "preview_pixel_size", text="Pixel Size")


# TODO(falk): To rename for 5.0
class RENDER_PT_gpencil(RenderButtonsPanel, Panel):
    bl_label = "Grease Pencil"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 10
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        pass


class RENDER_PT_grease_pencil_viewport(RenderButtonsPanel, Panel):
    bl_label = "Viewport"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_gpencil"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        scene = context.scene
        props = scene.grease_pencil_settings

        col = layout.column()
        col.prop(props, "antialias_threshold", text="SMAA Threshold")


class RENDER_PT_grease_pencil_render(RenderButtonsPanel, Panel):
    bl_label = "Render"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "RENDER_PT_gpencil"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        scene = context.scene
        props = scene.grease_pencil_settings

        col = layout.column()
        col.prop(props, "antialias_threshold_render", text="SMAA Threshold")
        col.prop(props, "aa_samples", text="SSAA Samples")

        col = layout.column()
        col.active = scene.render.use_motion_blur
        col.prop(props, "motion_blur_steps")


class RENDER_PT_opengl_sampling(RenderButtonsPanel, Panel):
    bl_label = "Sampling"
    COMPAT_ENGINES = {'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        scene = context.scene
        props = scene.display

        col = layout.column()
        col.prop(props, "render_aa", text="Render")
        col.prop(props, "viewport_aa", text="Viewport")


class RENDER_PT_opengl_film(RenderButtonsPanel, Panel):
    bl_label = "Film"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_WORKBENCH'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False  # No animation.

        rd = context.scene.render
        layout.prop(rd, "film_transparent", text="Transparent")


class RENDER_PT_opengl_lighting(RenderButtonsPanel, Panel):
    bl_label = "Lighting"
    COMPAT_ENGINES = {'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        VIEW3D_PT_shading_lighting.draw(self, context)


class RENDER_PT_opengl_color(RenderButtonsPanel, Panel):
    bl_label = "Object Color"
    COMPAT_ENGINES = {'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        VIEW3D_PT_shading_color._draw_color_type(self, context)


class RENDER_PT_opengl_options(RenderButtonsPanel, Panel):
    bl_label = "Options"
    COMPAT_ENGINES = {'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        VIEW3D_PT_shading_options.draw(self, context)

        # Cavity properties.
        VIEW3D_PT_shading_cavity.draw_header(self, context)
        VIEW3D_PT_shading_cavity.draw(self, context)


class RENDER_PT_simplify(RenderButtonsPanel, Panel):
    bl_label = "Simplify"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw_header(self, context):
        rd = context.scene.render
        self.layout.prop(rd, "use_simplify", text="")

    def draw(self, context):
        pass


class RENDER_PT_simplify_viewport(RenderButtonsPanel, Panel):
    bl_label = "Viewport"
    bl_parent_id = "RENDER_PT_simplify"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        rd = context.scene.render

        layout.active = rd.use_simplify

        flow = layout.grid_flow(row_major=True, columns=0, even_columns=False, even_rows=False, align=True)

        col = flow.column()
        col.prop(rd, "simplify_subdivision", text="Max Subdivision")

        col = flow.column()
        col.prop(rd, "simplify_child_particles", text="Max Child Particles")

        col = flow.column()
        col.prop(rd, "simplify_volumes", text="Volume Resolution")

        col = flow.column()
        col.prop(rd, "use_simplify_normals", text="Normals")


class RENDER_PT_simplify_render(RenderButtonsPanel, Panel):
    bl_label = "Render"
    bl_parent_id = "RENDER_PT_simplify"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        rd = context.scene.render

        layout.active = rd.use_simplify

        flow = layout.grid_flow(row_major=True, columns=0, even_columns=False, even_rows=False, align=True)

        col = flow.column()
        col.prop(rd, "simplify_subdivision_render", text="Max Subdivision")

        col = flow.column()
        col.prop(rd, "simplify_child_particles_render", text="Max Child Particles")


class RENDER_PT_simplify_greasepencil(RenderButtonsPanel, Panel, GreasePencilSimplifyPanel):
    bl_label = "Grease Pencil"
    bl_parent_id = "RENDER_PT_simplify"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }
    bl_options = {'DEFAULT_CLOSED'}


class RENDER_PT_eevee_stencil_surface(RenderButtonsPanel, Panel):
    bl_label = "Stencil Writer Surface"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        self.layout.use_property_split = True
        self.layout.prop(context.scene.eevee, "stencil_surface_resolution", text="Resolution")


class RENDER_PT_hydra_debug(RenderButtonsPanel, Panel):
    bl_label = "Hydra Debug"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 200
    COMPAT_ENGINES = {'HYDRA_STORM'}

    @classmethod
    def poll(cls, context):
        prefs = context.preferences
        return (context.engine in cls.COMPAT_ENGINES) and prefs.view.show_developer_ui

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        hydra = context.scene.hydra
        layout.prop(hydra, "export_method")


classes = (
    RENDER_PT_context,
    RENDER_PT_eevee_sampling,
    RENDER_PT_eevee_sampling_viewport,
    RENDER_PT_eevee_dlss5,
    RENDER_PT_eevee_sampling_render,
    RENDER_PT_eevee_sampling_shadows,
    RENDER_PT_eevee_sampling_advanced,
    RENDER_PT_eevee_light_paths,
    RENDER_PT_eevee_clamping,
    RENDER_PT_eevee_clamping_surface,
    RENDER_PT_eevee_clamping_volume,
    RENDER_PT_eevee_light_paths_intensity,
    RENDER_PT_eevee_raytracing_presets,
    RENDER_PT_eevee_raytracing,
    RENDER_PT_eevee_pathtracing_sampling,
    RENDER_PT_eevee_pathtracing_gi,
    RENDER_PT_eevee_pathtracing_effects,
    RENDER_PT_eevee_pathtracing_sequence,
    RENDER_PT_eevee_raytracing_sequence,
    RENDER_PT_eevee_pathtracing_debug,
    RENDER_PT_eevee_screen_trace,
    RENDER_PT_eevee_denoise,
    RENDER_PT_eevee_gi_approximation,
    RENDER_PT_eevee_volumes,
    RENDER_PT_eevee_volumes_range,
    RENDER_PT_eevee_hair,
    RENDER_PT_eevee_stencil_surface,
    RENDER_PT_simplify,
    RENDER_PT_simplify_viewport,
    RENDER_PT_simplify_render,
    RENDER_PT_simplify_greasepencil,
    RENDER_PT_eevee_depth_of_field,
    RENDER_PT_eevee_motion_blur,
    RENDER_PT_eevee_motion_blur_curve,
    RENDER_PT_eevee_bake,
    RENDER_PT_eevee_geometry_lines,
    RENDER_PT_eevee_outline,
    RENDER_PT_eevee_film,
    RENDER_PT_eevee_performance,
    RENDER_PT_eevee_performance_profiler,
    RENDER_PT_eevee_performance_memory,
    RENDER_PT_eevee_performance_viewport,
    RENDER_PT_eevee_performance_compositor,
    RENDER_PT_eevee_performance_compositor_denoise_settings,


    RENDER_PT_gpencil,
    RENDER_PT_grease_pencil_viewport,
    RENDER_PT_grease_pencil_render,
    RENDER_PT_opengl_sampling,
    RENDER_PT_opengl_lighting,
    RENDER_PT_opengl_color,
    RENDER_PT_opengl_options,
    RENDER_PT_opengl_film,
    RENDER_PT_hydra_debug,
    RENDER_PT_color_management,
    RENDER_PT_color_management_curves,
    RENDER_PT_color_management_white_balance_presets,
    RENDER_PT_color_management_white_balance,
    RENDER_PT_color_management_working_space,
    RENDER_PT_color_management_advanced,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
