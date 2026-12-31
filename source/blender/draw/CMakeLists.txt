# SPDX-FileCopyrightText: 2016 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

set(INC
  PUBLIC .
  intern

  ../editors/include
  ../editors/space_view3d
  ../gpu/intern
  ../makesrna
  ../render/intern
  ../compositor
  ../compositor/algorithms
  ../compositor/cached_resources
  ../compositor/derived_resources

  ../../../intern/opensubdiv
)

set(INC_SYS
)

if(WITH_OPENVDB)
  set_source_files_properties(engines/eevee/eevee_pathtracing_volume.cc PROPERTIES
    COMPILE_DEFINITIONS WITH_OPENVDB
    INCLUDE_DIRECTORIES "${OPENVDB_INCLUDE_DIRS}")
endif()

set(SRC
  intern/attribute_convert.cc
  intern/draw_cache.cc
  intern/draw_cache_extract_mesh.cc
  intern/draw_cache_extract_mesh_render_data.cc
  intern/mesh_extractors/extract_mesh.cc
  intern/mesh_extractors/extract_mesh_corner_gpu.cc
  intern/mesh_extractors/extract_mesh_ibo_edituv.cc
  intern/mesh_extractors/extract_mesh_ibo_fdots.cc
  intern/mesh_extractors/extract_mesh_ibo_freestyle_lines.cc
  intern/mesh_extractors/extract_mesh_ibo_lines.cc
  intern/mesh_extractors/extract_mesh_ibo_lines_adjacency.cc
  intern/mesh_extractors/extract_mesh_ibo_lines_paint_mask.cc
  intern/mesh_extractors/extract_mesh_ibo_points.cc
  intern/mesh_extractors/extract_mesh_ibo_tris.cc
  intern/mesh_extractors/extract_mesh_vbo_attributes.cc
  intern/mesh_extractors/extract_mesh_vbo_edge_fac.cc
  intern/mesh_extractors/extract_mesh_vbo_edit_data.cc
  intern/mesh_extractors/extract_mesh_vbo_edituv_data.cc
  intern/mesh_extractors/extract_mesh_vbo_edituv_stretch_angle.cc
  intern/mesh_extractors/extract_mesh_vbo_edituv_stretch_area.cc
  intern/mesh_extractors/extract_mesh_vbo_fdots_edituv_data.cc
  intern/mesh_extractors/extract_mesh_vbo_fdots_nor.cc
  intern/mesh_extractors/extract_mesh_vbo_fdots_pos.cc
  intern/mesh_extractors/extract_mesh_vbo_fdots_uv.cc
  intern/mesh_extractors/extract_mesh_vbo_lnor.cc
  intern/mesh_extractors/extract_mesh_vbo_mesh_analysis.cc
  intern/mesh_extractors/extract_mesh_vbo_orco.cc
  intern/mesh_extractors/extract_mesh_vbo_paint_overlay_flag.cc
  intern/mesh_extractors/extract_mesh_vbo_pos.cc
  intern/mesh_extractors/extract_mesh_vbo_sculpt_data.cc
  intern/mesh_extractors/extract_mesh_vbo_select_idx.cc
  intern/mesh_extractors/extract_mesh_vbo_skin_roots.cc
  intern/mesh_extractors/extract_mesh_vbo_tan.cc
  intern/mesh_extractors/extract_mesh_vbo_uv.cc
  intern/mesh_extractors/extract_mesh_vbo_vnor.cc
  intern/mesh_extractors/extract_mesh_vbo_weights.cc
  intern/draw_attributes.cc
  intern/draw_cache_impl_curve.cc
  intern/draw_cache_impl_curves.cc
  intern/draw_cache_impl_grease_pencil.cc
  intern/draw_cache_impl_gsplat.cc
  intern/draw_cache_impl_lattice.cc
  intern/draw_cache_impl_mesh.cc
  intern/draw_cache_impl_particles.cc
  intern/draw_cache_impl_pointcloud.cc
  intern/draw_cache_impl_subdivision.cc
  intern/draw_cache_impl_volume.cc
  intern/draw_color_management.cc
  intern/draw_command.cc
  intern/draw_context.cc
  intern/draw_curves.cc
  intern/draw_debug.cc
  intern/draw_fluid.cc
  intern/draw_gpu_context.cc
  intern/draw_gsplat.cc
  intern/draw_hair.cc
  intern/draw_manager.cc
  intern/draw_manager_text.cc
  intern/draw_pbvh.cc
  intern/draw_pointcloud.cc
  intern/draw_resource.cc
  intern/draw_sculpt.cc
  intern/draw_select_buffer.cc
  intern/draw_shader.cc
  intern/draw_view.cc
  intern/draw_view_c.cc
  intern/draw_view_data.cc
  intern/draw_volume.cc
  engines/compositor/compositor_engine.cc
  engines/image/image_drawing_mode_image_space.cc
  engines/image/image_drawing_mode_screen_space.cc
  engines/image/image_engine.cc
  engines/image/image_shader.cc
  engines/eevee/eevee_ambient_occlusion.cc
  engines/eevee/eevee_bake.cc
  engines/eevee/eevee_camera.cc
  engines/eevee/eevee_cryptomatte.cc
  engines/eevee/eevee_decal.cc
  engines/eevee/eevee_depth_of_field.cc
  engines/eevee/eevee_dlss5.cc
  engines/eevee/eevee_dlss_sr.cc
  engines/eevee/dlss5_d3d12.cc
  engines/eevee/eevee_engine.cc
  engines/eevee/eevee_filter_graph.cc
  engines/eevee/eevee_filter_channels.cc
  engines/eevee/eevee_filter_textures.cc
  engines/eevee/eevee_filter_material.cc
  engines/eevee/eevee_npr_local_image.cc
  engines/eevee/eevee_filter_sdf.cc
  engines/eevee/eevee_film.cc
  engines/eevee/eevee_hizbuffer.cc
  engines/eevee/eevee_instance.cc
  engines/eevee/eevee_light.cc
  engines/eevee/eevee_lightcache.cc
  engines/eevee/eevee_lightprobe.cc
  engines/eevee/eevee_lightprobe_planar.cc
  engines/eevee/eevee_lightprobe_sphere.cc
  engines/eevee/eevee_lightprobe_volume.cc
  engines/eevee/eevee_lookdev.cc
  engines/eevee/eevee_lut.cc
  engines/eevee/eevee_material.cc
  engines/eevee/eevee_motion_blur.cc
  engines/eevee/eevee_pathtracing.cc
  engines/eevee/eevee_pathtracing_ray_flags.h
  engines/eevee/eevee_pathtracing_surface.cc
  engines/eevee/eevee_pathtracing_emission.cc
  engines/eevee/eevee_pathtracing_geometry.cc
  engines/eevee/eevee_pathtracing_raycast.cc
  engines/eevee/eevee_pathtracing_history.cc
  engines/eevee/eevee_sequence_render.cc
  engines/eevee/eevee_pathtracing_volume.cc
  engines/eevee/eevee_native_postfx_output.cc
  engines/eevee/eevee_outline.cc
  engines/eevee/eevee_screen_displace.cc
  engines/eevee/eevee_geometry_lines_geometry.cc
  engines/eevee/eevee_geometry_lines_connection.cc
  engines/eevee/eevee_geometry_lines_graph.cc
  engines/eevee/eevee_geometry_lines_mesh.cc
  engines/eevee/eevee_geometry_lines.cc
  engines/eevee/eevee_outline_shell.cc
  engines/eevee/eevee_pipeline.cc
  engines/eevee/eevee_precompute.cc
  engines/eevee/eevee_raytrace.cc
  engines/eevee/eevee_raytrace_hardware.cc
  engines/eevee/eevee_render_texture.cc
  engines/eevee/eevee_renderbuffers.cc
  engines/eevee/eevee_sampling.cc
  engines/eevee/eevee_shader.cc
  engines/eevee/eevee_shadow.cc
  engines/eevee/eevee_subsurface.cc
  engines/eevee/eevee_sync.cc
  engines/eevee/eevee_sync_hardware.cc
  engines/eevee/eevee_telemetry.cc
  engines/eevee/eevee_velocity.cc
  engines/eevee/eevee_view.cc
  engines/eevee/eevee_volume.cc
  engines/eevee/eevee_world.cc
  engines/workbench/workbench_effect_antialiasing.cc
  engines/workbench/workbench_effect_cavity.cc
  engines/workbench/workbench_effect_dof.cc
  engines/workbench/workbench_effect_outline.cc
  engines/workbench/workbench_engine.cc
  engines/workbench/workbench_materials.cc
  engines/workbench/workbench_mesh_passes.cc
  engines/workbench/workbench_resources.cc
  engines/workbench/workbench_shader_cache.cc
  engines/workbench/workbench_shadow.cc
  engines/workbench/workbench_state.cc
  engines/workbench/workbench_volume.cc
  engines/external/external_engine.cc
  engines/gpencil/gpencil_antialiasing.cc
  engines/gpencil/gpencil_cache_utils.cc
  engines/gpencil/gpencil_draw_data.cc
  engines/gpencil/gpencil_engine_c.cc
  engines/gpencil/gpencil_render.cc
  engines/gpencil/gpencil_shader_fx.cc
  engines/select/select_engine.cc
  engines/select/select_instance.cc
  engines/overlay/overlay_armature.cc
  engines/overlay/overlay_engine.cc
  engines/overlay/overlay_instance.cc
  engines/overlay/overlay_mode_transfer.cc
  engines/overlay/overlay_shader.cc
  engines/overlay/overlay_shape.cc

  DRW_engine.hh
  DRW_pbvh.hh
  DRW_select_buffer.hh
  intern/DRW_gpu_wrapper.hh
  intern/DRW_render.hh
  intern/attribute_convert.hh
  intern/draw_attributes.hh
  intern/draw_cache.hh
  intern/draw_cache_extract.hh
  intern/draw_cache_impl.hh
  intern/draw_cache_inline.hh
  intern/draw_color_management.hh
  intern/draw_command.hh
  intern/draw_common.hh
  intern/draw_common_c.hh
  intern/draw_context_private.hh
  intern/draw_curves_private.hh
  intern/draw_debug.hh
  intern/draw_debug_shared.hh
  intern/draw_gsplat_private.hh
  intern/draw_hair_private.hh
  intern/draw_handle.hh
  intern/draw_manager.hh
  intern/draw_manager_text.hh
  intern/draw_pass.hh
  intern/draw_pointcloud_private.hh
  intern/draw_resource.hh
  intern/draw_sculpt.hh
  intern/draw_shader.hh
  intern/draw_shader_shared.hh
  intern/draw_state.hh
  intern/draw_subdiv_defines.hh
  intern/draw_subdiv_shader_shared.hh
  intern/draw_subdivision.hh
  intern/draw_view.hh
  intern/draw_view_c.hh
  intern/draw_view_data.hh
  intern/mesh_extractors/extract_mesh.hh
  engines/compositor/compositor_engine.h
  engines/eevee/eevee_ambient_occlusion.hh
  engines/eevee/eevee_bake.hh
  engines/eevee/eevee_camera.hh
  engines/eevee/eevee_cryptomatte.hh
  engines/eevee/eevee_decal.hh
  engines/eevee/eevee_depth_of_field.hh
  engines/eevee/eevee_dlss5.hh
  engines/eevee/eevee_dlss_sr.hh
  engines/eevee/dlss5_d3d12.hh
  engines/eevee/eevee_engine.h
  engines/eevee/eevee_filter_material.hh
  engines/eevee/eevee_filter_graph.hh
  engines/eevee/eevee_filter_values.hh
  engines/eevee/eevee_film.hh
  engines/eevee/eevee_gbuffer.hh
  engines/eevee/eevee_hizbuffer.hh
  engines/eevee/eevee_instance.hh
  engines/eevee/eevee_light.hh
  engines/eevee/eevee_lightcache.hh
  engines/eevee/eevee_lightprobe.hh
  engines/eevee/eevee_lightprobe_planar.hh
  engines/eevee/eevee_lightprobe_sphere.hh
  engines/eevee/eevee_lightprobe_volume.hh
  engines/eevee/eevee_lookdev.hh
  engines/eevee/eevee_lut.hh
  engines/eevee/eevee_material.hh
  engines/eevee/eevee_material_shared.hh
  engines/eevee/eevee_motion_blur.hh
  engines/eevee/eevee_pathtracing.hh
  engines/eevee/eevee_pathtracing_volume.hh
  engines/eevee/eevee_native_postfx_output.hh
  engines/eevee/eevee_outline.hh
  engines/eevee/eevee_outline_shell.hh
  engines/eevee/eevee_pipeline.hh
  engines/eevee/eevee_precompute.hh
  engines/eevee/eevee_raytrace.hh
  engines/eevee/eevee_render_texture.hh
  engines/eevee/eevee_renderbuffers.hh
  engines/eevee/eevee_sampling.hh
  engines/eevee/eevee_shader.hh
  engines/eevee/eevee_shadow.hh
  engines/eevee/eevee_subsurface.hh
  engines/eevee/eevee_sync.hh
  engines/eevee/eevee_telemetry.hh
  engines/eevee/eevee_velocity.hh
  engines/eevee/eevee_view.hh
  engines/eevee/eevee_volume.hh
  engines/eevee/eevee_world.hh
  engines/external/external_engine.h
  engines/gpencil/gpencil_engine.hh
  engines/gpencil/gpencil_engine_private.hh
  engines/gpencil/gpencil_shader.hh
  engines/image/image_batches.hh
  engines/image/image_buffer_cache.hh
  engines/image/image_drawing_mode_image_space.hh
  engines/image/image_drawing_mode_screen_space.hh
  engines/image/image_engine.h
  engines/image/image_instance.hh
  engines/image/image_partial_updater.hh
  engines/image/image_private.hh
  engines/image/image_shader.hh
  engines/image/image_shader_params.hh
  engines/image/image_space.hh
  engines/image/image_space_image.hh
  engines/image/image_space_node.hh
  engines/image/image_state.hh
  engines/image/image_texture_info.hh
  engines/image/image_usage.hh
  engines/overlay/overlay_antialiasing.hh
  engines/overlay/overlay_armature.hh
  engines/overlay/overlay_attribute_text.hh
  engines/overlay/overlay_attribute_viewer.hh
  engines/overlay/overlay_axes.hh
  engines/overlay/overlay_background.hh
  engines/overlay/overlay_base.hh
  engines/overlay/overlay_bounds.hh
  engines/overlay/overlay_camera.hh
  engines/overlay/overlay_cursor.hh
  engines/overlay/overlay_curve.hh
  engines/overlay/overlay_empty.hh
  engines/overlay/overlay_engine.h
  engines/overlay/overlay_facing.hh
  engines/overlay/overlay_fade.hh
  engines/overlay/overlay_fluid.hh
  engines/overlay/overlay_force_field.hh
  engines/overlay/overlay_grease_pencil.hh
  engines/overlay/overlay_grid.hh
  engines/overlay/overlay_gsplat.hh
  engines/overlay/overlay_image.hh
  engines/overlay/overlay_instance.hh
  engines/overlay/overlay_lattice.hh
  engines/overlay/overlay_light.hh
  engines/overlay/overlay_lightprobe.hh
  engines/overlay/overlay_mesh.hh
  engines/overlay/overlay_metaball.hh
  engines/overlay/overlay_mode_transfer.hh
  engines/overlay/overlay_motion_path.hh
  engines/overlay/overlay_name.hh
  engines/overlay/overlay_origin.hh
  engines/overlay/overlay_outline.hh
  engines/overlay/overlay_paint.hh
  engines/overlay/overlay_particle.hh
  engines/overlay/overlay_pointcloud.hh
  engines/overlay/overlay_prepass.hh
  engines/overlay/overlay_private.hh
  engines/overlay/overlay_relation.hh
  engines/overlay/overlay_sculpt.hh
  engines/overlay/overlay_speaker.hh
  engines/overlay/overlay_text.hh
  engines/overlay/overlay_wireframe.hh
  engines/overlay/overlay_xray_fade.hh
  engines/select/select_defines.hh
  engines/select/select_engine.hh
  engines/select/select_instance.hh
  engines/workbench/workbench_defines.hh
  engines/workbench/workbench_engine.h
  engines/workbench/workbench_enums.hh
  engines/workbench/workbench_private.hh
  engines/workbench/workbench_shader_shared.hh
)

set(LIB
  PRIVATE bf::blenfont
  PRIVATE bf::blenkernel
  PRIVATE bf::blenlib
  PRIVATE bf::blenloader
  PRIVATE bf::blentranslation
  PRIVATE bf::bmesh
  PRIVATE bf::depsgraph
  PRIVATE bf::dna
  PRIVATE bf::functions
  PRIVATE bf::gpu
  PRIVATE bf::imbuf
  PRIVATE bf::intern::clog
  PRIVATE bf::intern::guardedalloc
  bf_compositor
  PRIVATE bf::nodes
  PRIVATE bf::render
  PRIVATE bf::windowmanager
  PRIVATE bf::intern::atomic
  PRIVATE bf::dependencies::optional::opensubdiv
)

set(SHADER_SRC_DRAW
  intern/shaders/draw_curves_infos.hh
  intern/shaders/draw_object_infos_infos.hh
  intern/shaders/draw_view_infos.hh

  intern/shaders/osd_patch_defines.glsl
  intern/shaders/osd_patch_basis.glsl
  intern/shaders/subdiv_patch_evaluation.bsl.hh
  intern/shaders/subdiv_attrib_interp.bsl.hh
  intern/shaders/subdiv_common.bsl.hh
  intern/shaders/subdiv_ibo_generate.bsl.hh
  intern/shaders/subdiv_vbo_generate.bsl.hh
  intern/shaders/draw_aabb.bsl.hh
  intern/shaders/draw_colormanagement.bsl.hh
  intern/shaders/draw_debug_draw.bsl.hh
  intern/shaders/draw_debug_shape.bsl.hh
  intern/shaders/draw_fxaa_lib.glsl
  intern/shaders/draw_curves_interpolation.bsl.hh
  intern/shaders/draw_curves_length_intercept.bsl.hh
  intern/shaders/draw_curves.bsl.hh
  intern/shaders/draw_curves_lib.glsl
  intern/shaders/draw_curves_topology.bsl.hh
  intern/shaders/draw_shape.bsl.hh
  intern/shaders/draw_command_generate.bsl.hh
  intern/shaders/draw_debug_draw_display.bsl.hh
  intern/shaders/draw_grease_pencil_lib.glsl
  intern/shaders/draw_gsplat.bsl.hh
  intern/shaders/draw_gsplat_lib.bsl.hh
  intern/shaders/draw_intersect.bsl.hh
  intern/shaders/draw_math_geom.bsl.hh
  intern/shaders/draw_mesh_to_corner.bsl.hh
  intern/shaders/draw_model_lib.glsl
  intern/shaders/draw_model.bsl.hh
  intern/shaders/draw_object_infos_lib.glsl
  intern/shaders/draw_pointcloud_lib.glsl
  intern/shaders/draw_pointcloud.bsl.hh
  intern/shaders/draw_referenced_object_lib.glsl
  intern/shaders/draw_resource_finalize.bsl.hh
  intern/shaders/draw_view_clipping_lib.glsl
  intern/shaders/draw_view_finalize.bsl.hh
  intern/shaders/draw_view_lib.glsl
  intern/shaders/draw_view.bsl.hh
  intern/shaders/draw_viewlayer.bsl.hh
  intern/shaders/draw_visibility.bsl.hh
  intern/shaders/draw_volume.bsl.hh

  intern/draw_attribute_shader_shared.hh
  intern/draw_command_shared.hh
  intern/draw_curves_defines.hh
  intern/draw_debug_shared.hh
  intern/draw_defines.hh
  intern/draw_shader_shared.hh
  intern/draw_subdiv_defines.hh
  intern/draw_subdiv_shader_shared.hh

  # This test doesn't depend on gpu_shader_test, so it's always included.
  intern/shaders/draw_curves_test.bsl.hh
)

set(SHADER_SRC_EEVEE
  engines/eevee/shaders/infos/eevee_common_infos.hh
  engines/eevee/shaders/infos/eevee_filter_material_infos.hh
  engines/eevee/shaders/infos/eevee_npr_local_image_infos.hh
  engines/eevee/shaders/infos/eevee_fullscreen_infos.hh
  engines/eevee/shaders/infos/eevee_geom_infos.hh
  engines/eevee/shaders/infos/eevee_light_infos.hh
  engines/eevee/shaders/infos/eevee_lightprobe_infos.hh
  engines/eevee/shaders/infos/eevee_native_postfx_output_infos.hh
  engines/eevee/shaders/infos/eevee_stencil_infos.hh
  engines/eevee/shaders/infos/eevee_outline_infos.hh
  engines/eevee/shaders/infos/eevee_screen_displace_infos.hh
  engines/eevee/shaders/infos/eevee_geometry_lines_infos.hh
  engines/eevee/shaders/infos/eevee_render_texture_infos.hh
  engines/eevee/shaders/infos/eevee_sampling_infos.hh
  engines/eevee/shaders/infos/eevee_shadow_filter_infos.hh
  engines/eevee/shaders/infos/eevee_shadow_infos.hh
  engines/eevee/shaders/infos/eevee_surf_bake_infos.hh
  engines/eevee/shaders/infos/eevee_surf_hit_eval_infos.hh
  engines/eevee/shaders/infos/eevee_surf_deferred_infos.hh
  engines/eevee/shaders/infos/eevee_uniform_infos.hh
  engines/eevee/shaders/eevee_attributes_curves_lib.bsl.hh
  engines/eevee/shaders/eevee_attributes_mesh_lib.bsl.hh
  engines/eevee/shaders/eevee_attributes_pointcloud_lib.bsl.hh
  engines/eevee/shaders/eevee_attributes_volume_lib.bsl.hh
  engines/eevee/shaders/eevee_attributes_world_lib.bsl.hh
  engines/eevee/shaders/eevee_bxdf.bsl.hh
  engines/eevee/shaders/eevee_bxdf_diffuse.bsl.hh
  engines/eevee/shaders/eevee_bxdf_lut.bsl.hh
  engines/eevee/shaders/eevee_bxdf_lut_lib.bsl.hh
  engines/eevee/shaders/eevee_bxdf_microfacet.bsl.hh
  engines/eevee/shaders/eevee_bxdf_oren_nayar.bsl.hh
  engines/eevee/shaders/eevee_bxdf_types.bsl.hh
  engines/eevee/shaders/eevee_bake_light_shader_surface_frag.glsl
  engines/eevee/shaders/eevee_camera_lib.bsl.hh
  engines/eevee/shaders/eevee_closure.bsl.hh
  engines/eevee/shaders/eevee_colorspace_lib.bsl.hh
  engines/eevee/shaders/eevee_colorspace_lib.glsl
  engines/eevee/shaders/eevee_cryptomatte.bsl.hh
  engines/eevee/shaders/eevee_cryptomatte_sort.bsl.hh
  engines/eevee/shaders/eevee_debug.bsl.hh
  engines/eevee/shaders/eevee_dlss5.bsl.hh
  engines/eevee/shaders/eevee_deferred_combine.bsl.hh
  engines/eevee/shaders/eevee_deferred_combine_lib.glsl
  engines/eevee/shaders/eevee_deferred_eval.bsl.hh
  engines/eevee/shaders/eevee_deferred_thickness_amend.bsl.hh
  engines/eevee/shaders/eevee_deferred_tile_classify.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_accumulator.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_bokeh_lut.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_filter.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_gather.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_lib.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_resolve.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_scatter.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_setup.bsl.hh
  engines/eevee/shaders/eevee_depth_of_field_tiles.bsl.hh
  engines/eevee/shaders/eevee_fast_gi.bsl.hh
  engines/eevee/shaders/eevee_film.bsl.hh
  engines/eevee/shaders/eevee_filter.bsl.hh
  engines/eevee/shaders/eevee_filter_extend_comp.glsl
  engines/eevee/shaders/eevee_filter_object_mask_comp.glsl
  engines/eevee/shaders/eevee_filter_sdf_seed_comp.glsl
  engines/eevee/shaders/eevee_filter_sdf_resolve_comp.glsl
  engines/eevee/shaders/eevee_filter_graph_image_import_frag.glsl
  engines/eevee/shaders/eevee_filter_graph_input_copy_frag.glsl
  engines/eevee/shaders/eevee_npr_local_image_comp.glsl
  engines/eevee/shaders/eevee_npr_motion_lib.bsl.hh
  engines/eevee/shaders/eevee_npr_prepare_comp.glsl
  engines/eevee/shaders/eevee_npr_region_mask_comp.glsl
  engines/eevee/shaders/eevee_npr_tiles_comp.glsl
  engines/eevee/shaders/eevee_filter_graph_resolve_frag.glsl
  engines/eevee/shaders/eevee_filter_material_frag.glsl
  engines/eevee/shaders/eevee_filter_material.bsl.hh
  engines/eevee/shaders/eevee_forward_lib.bsl.hh
  engines/eevee/shaders/eevee_forward_hwrt_shadow.bsl.hh
  engines/eevee/shaders/eevee_forward_lib.glsl
  engines/eevee/shaders/eevee_forward_resolve.bsl.hh
  engines/eevee/shaders/eevee_gbuffer_read.bsl.hh
  engines/eevee/shaders/eevee_gbuffer_read_lib.glsl
  engines/eevee/shaders/eevee_gbuffer_types.bsl.hh
  engines/eevee/shaders/eevee_gbuffer_write.bsl.hh
  engines/eevee/shaders/eevee_fullscreen_vert.glsl
  engines/eevee/shaders/eevee_geom_curves.bsl.hh
  engines/eevee/shaders/eevee_geom_bake_mesh_basic_vert.glsl
  engines/eevee/shaders/eevee_geom_bake_mesh.bsl.hh
  engines/eevee/shaders/eevee_geom_gsplat.bsl.hh
  engines/eevee/shaders/eevee_hit_attr_lib.glsl
  engines/eevee/shaders/eevee_geom_mesh.bsl.hh
  engines/eevee/shaders/eevee_geom_mesh_tess.bsl.hh
  engines/eevee/shaders/eevee_geom_mesh_tess_lib.glsl
  engines/eevee/shaders/eevee_geom_pointcloud.bsl.hh
  engines/eevee/shaders/eevee_geom_types_lib.bsl.hh
  engines/eevee/shaders/eevee_geom_volume.bsl.hh
  engines/eevee/shaders/eevee_geom_world.bsl.hh
  engines/eevee/shaders/eevee_hiz.bsl.hh
  engines/eevee/shaders/eevee_hiz_update.bsl.hh
  engines/eevee/shaders/eevee_light_culling.bsl.hh
  engines/eevee/shaders/eevee_light_data.bsl.hh
  engines/eevee/shaders/eevee_light_eval.bsl.hh
  engines/eevee/shaders/eevee_light_iter.bsl.hh
  engines/eevee/shaders/eevee_light_lib.bsl.hh
  engines/eevee/shaders/eevee_light_lib.glsl
  engines/eevee/shaders/eevee_light_shader_bake_frag.glsl
  engines/eevee/shaders/eevee_light_shader_common_lib.glsl
  engines/eevee/shaders/eevee_light_shader_frag.glsl
  engines/eevee/shaders/eevee_light_shader_front_frag.glsl
  engines/eevee/shaders/eevee_light_shader_surfel_comp.glsl
  engines/eevee/shaders/eevee_light_shader_uniform_comp.glsl
  engines/eevee/shaders/eevee_light_shader_volume_comp.glsl
  engines/eevee/shaders/eevee_light_shadow_setup.bsl.hh
  engines/eevee/shaders/eevee_light_shape_display.bsl.hh
  engines/eevee/shaders/eevee_lightprobe.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_display.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_plane.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_sphere.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_sphere_bake.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_sphere_culling.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_volume.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_volume_bake.bsl.hh
  engines/eevee/shaders/eevee_lightprobe_volume_load.bsl.hh
  engines/eevee/shaders/eevee_lookdev_copy_world.bsl.hh
  engines/eevee/shaders/eevee_lookdev_display.bsl.hh
  engines/eevee/shaders/eevee_ltc_lib.bsl.hh
  engines/eevee/shaders/eevee_ltc_lut_lib.bsl.hh
  engines/eevee/shaders/eevee_material_variants.bsl.hh
  engines/eevee/shaders/eevee_motion_blur.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_caustics.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_common.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_composite.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_components.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_gbuf_unpack.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_light_lib.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_light_shaders.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_neeat_resolve.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_sharc_lib.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_sharc_resolve.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_taa.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_validation.bsl.hh
  engines/eevee/shaders/eevee_pathtracing_world.bsl.hh
  engines/eevee/shaders/eevee_native_postfx_output_extract_comp.glsl
  engines/eevee/shaders/eevee_native_postfx_output_pack_comp.glsl
  engines/eevee/shaders/eevee_nodetree.bsl.hh
  engines/eevee/shaders/eevee_nodetree_closures_lib.bsl.hh
  engines/eevee/shaders/eevee_nodetree_frag_lib.bsl.hh
  engines/eevee/shaders/eevee_bevel_lib.bsl.hh
  engines/eevee/shaders/eevee_nodetree_lib.bsl.hh
  engines/eevee/shaders/eevee_nodetree_type.bsl.hh
  engines/eevee/shaders/eevee_nodetree_vert_lib.bsl.hh
  engines/eevee/shaders/eevee_occupancy_convert.bsl.hh
  engines/eevee/shaders/eevee_occupancy_lib.bsl.hh
  engines/eevee/shaders/eevee_octahedron_lib.bsl.hh
  engines/eevee/shaders/eevee_outline_detect_frag.glsl
  engines/eevee/shaders/eevee_outline_classify_comp.glsl
  engines/eevee/shaders/eevee_outline_dispatch_comp.glsl
  engines/eevee/shaders/eevee_screen_displace_scatter_comp.glsl
  engines/eevee/shaders/eevee_screen_displace_resolve_comp.glsl
  engines/eevee/shaders/eevee_outline_factor_blur_frag.glsl
  engines/eevee/shaders/eevee_outline_freestyle.bsl.hh
  engines/eevee/shaders/eevee_outline_jfa_init_frag.glsl
  engines/eevee/shaders/eevee_outline_jfa_step_comp.glsl
  engines/eevee/shaders/eevee_outline_lib.glsl
  engines/eevee/shaders/eevee_geometry_lines_lib.glsl
  engines/eevee/shaders/eevee_geometry_lines_fields_lib.glsl
  engines/eevee/shaders/eevee_geometry_lines_expand_comp.glsl
  engines/eevee/shaders/eevee_geometry_lines_vert.glsl
  engines/eevee/shaders/eevee_geometry_lines_frag.glsl
  engines/eevee/shaders/eevee_geometry_lines_composite_comp.glsl
  engines/eevee/shaders/eevee_geometry_lines_accumulate_comp.glsl
  engines/eevee/shaders/eevee_geometry_lines_present_frag.glsl
  engines/eevee/shaders/eevee_geometry_lines_mask_resolve_frag.glsl
  engines/eevee/shaders/eevee_outline_shell_lib.bsl.hh
  engines/eevee/shaders/eevee_outline_resolve_frag.glsl
  engines/eevee/shaders/eevee_outline_upsample_frag.glsl
  engines/eevee/shaders/eevee_pipeline.bsl.hh
  engines/eevee/shaders/eevee_ray_denoise.bsl.hh
  engines/eevee/shaders/eevee_ray_generate.bsl.hh
  engines/eevee/shaders/eevee_ray_tile.bsl.hh
  engines/eevee/shaders/eevee_ray_hit_eval.bsl.hh
  engines/eevee/shaders/eevee_ray_trace.bsl.hh
  engines/eevee/shaders/eevee_ray_trace_screen_lib.bsl.hh
  engines/eevee/shaders/eevee_ray_types_lib.bsl.hh
  engines/eevee/shaders/eevee_reverse_z_lib.glsl
  engines/eevee/shaders/eevee_render_texture_extract_comp.glsl
  engines/eevee/shaders/eevee_render_texture_export_comp.glsl
  engines/eevee/shaders/eevee_render_texture_material.glsl
  engines/eevee/shaders/eevee_renderpass_clear.bsl.hh
  engines/eevee/shaders/eevee_stencil_snapshot_frag.glsl
  engines/eevee/shaders/eevee_renderpass.bsl.hh
  engines/eevee/shaders/eevee_renderpass_lib.glsl
  engines/eevee/shaders/eevee_reverse_z_lib.bsl.hh
  engines/eevee/shaders/eevee_sampling_lib.bsl.hh
  engines/eevee/shaders/eevee_sampling_lib.glsl
  engines/eevee/shaders/eevee_shadow.bsl.hh
  engines/eevee/shaders/eevee_shadow_filter_frag.glsl
  engines/eevee/shaders/eevee_shadow_tag_usage_bounds.bsl.hh
  engines/eevee/shaders/eevee_shadow_node_cache.bsl.hh
  engines/eevee/shaders/eevee_shadow_filter_methods.bsl.hh
  engines/eevee/shaders/eevee_shadow_moment_sat.bsl.hh
  engines/eevee/shaders/eevee_shadow_tracing.bsl.hh
  engines/eevee/shaders/eevee_shadow_page_allocate.bsl.hh
  engines/eevee/shaders/eevee_shadow_page_clear.bsl.hh
  engines/eevee/shaders/eevee_shadow_page_defrag.bsl.hh
  engines/eevee/shaders/eevee_shadow_page_free.bsl.hh
  engines/eevee/shaders/eevee_shadow_page_mask.bsl.hh
  engines/eevee/shaders/eevee_shadow_page_ops.bsl.hh
  engines/eevee/shaders/eevee_shadow_tag_update.bsl.hh
  engines/eevee/shaders/eevee_shadow_tag_usage.bsl.hh
  engines/eevee/shaders/eevee_shadow_tag_usage_transparent.bsl.hh
  engines/eevee/shaders/eevee_shadow_tilemap_amend.bsl.hh
  engines/eevee/shaders/eevee_shadow_tilemap_bounds.bsl.hh
  engines/eevee/shaders/eevee_shadow_tilemap_finalize.bsl.hh
  engines/eevee/shaders/eevee_shadow_tilemap_init.bsl.hh
  engines/eevee/shaders/eevee_shadow_tilemap_lib.bsl.hh
  engines/eevee/shaders/eevee_shadow_visibility.bsl.hh
  engines/eevee/shaders/eevee_stencil_value_visualize_frag.glsl
  engines/eevee/shaders/eevee_subsurface_lib.bsl.hh
  engines/eevee/shaders/eevee_subsurface.bsl.hh
  engines/eevee/shaders/eevee_surf_bake_color_frag.glsl
  engines/eevee/shaders/eevee_surf_bake_color.bsl.hh
  engines/eevee/shaders/eevee_geom_decal.bsl.hh
  engines/eevee/shaders/eevee_geom_ortho_decal.bsl.hh
  engines/eevee/shaders/eevee_mesh_fetch_lib.glsl
  engines/eevee/shaders/eevee_geom_hit_eval.bsl.hh
  engines/eevee/shaders/eevee_material_shadow.bsl.hh
  engines/eevee/shaders/eevee_surf_decal.bsl.hh
  engines/eevee/shaders/eevee_surf_hit_eval.bsl.hh
  engines/eevee/shaders/eevee_surf_hit_eval_frag.glsl
  engines/eevee/shaders/eevee_surf_lib.glsl
  engines/eevee/shaders/eevee_surf_capture.bsl.hh
  engines/eevee/shaders/eevee_surf_common.bsl.hh
  engines/eevee/shaders/eevee_surf_deferred.bsl.hh
  engines/eevee/shaders/eevee_surf_deferred_npr_frag.glsl
  engines/eevee/shaders/eevee_surf_npr.bsl.hh
  engines/eevee/shaders/eevee_surf_depth.bsl.hh
  engines/eevee/shaders/eevee_surf_forward.bsl.hh
  engines/eevee/shaders/eevee_surf_hybrid.bsl.hh
  engines/eevee/shaders/eevee_surf_occupancy.bsl.hh
  engines/eevee/shaders/eevee_surf_shadow.bsl.hh
  engines/eevee/shaders/eevee_surf_volume.bsl.hh
  engines/eevee/shaders/eevee_surf_world.bsl.hh
  engines/eevee/shaders/eevee_surfel.bsl.hh
  engines/eevee/shaders/eevee_surfel_cluster.bsl.hh
  engines/eevee/shaders/eevee_surfel_light.bsl.hh
  engines/eevee/shaders/eevee_surfel_list.bsl.hh
  engines/eevee/shaders/eevee_surfel_ray.bsl.hh
  engines/eevee/shaders/eevee_thickness_lib.bsl.hh
  engines/eevee/shaders/eevee_transparency.bsl.hh
  engines/eevee/shaders/eevee_uniform.bsl.hh
  engines/eevee/shaders/eevee_utility_tx.bsl.hh
  engines/eevee/shaders/eevee_utility_tx_lib.glsl
  engines/eevee/shaders/eevee_velocity.bsl.hh
  engines/eevee/shaders/eevee_volume.bsl.hh
  engines/eevee/shaders/eevee_volume_lib.bsl.hh
  engines/eevee/shaders/eevee_volume_lib.glsl

  engines/eevee/eevee_camera_shared.hh
  engines/eevee/eevee_debug_shared.hh
  engines/eevee/eevee_defines.hh
  engines/eevee/eevee_filter_material_shared.hh
  engines/eevee/eevee_geometry_lines_shared.hh
  engines/eevee/eevee_depth_of_field_shared.hh
  engines/eevee/eevee_film_shared.hh
  engines/eevee/eevee_hizbuffer_shared.hh
  engines/eevee/eevee_light_shared.hh
  engines/eevee/eevee_lightprobe_shared.hh
  engines/eevee/eevee_pathtracing_shared.hh
  # engines/eevee/eevee_material_shared.hh  # Excluded (shared).
  engines/eevee/eevee_motion_blur_shared.hh
  engines/eevee/eevee_precompute_shared.hh
  engines/eevee/eevee_raytrace_shared.hh
  engines/eevee/eevee_render_texture_shared.hh
  engines/eevee/eevee_renderbuffers_shared.hh
  engines/eevee/eevee_sampling_shared.hh
  engines/eevee/eevee_shadow_shared.hh
  engines/eevee/eevee_subsurface_shared.hh
  engines/eevee/eevee_transform.hh
  engines/eevee/eevee_uniform_shared.hh
  engines/eevee/eevee_velocity_shared.hh
  engines/eevee/eevee_volume_shared.hh
)

set(SHADER_SRC_OVERLAY
  engines/overlay/shaders/infos/overlay_armature_infos.hh
  engines/overlay/shaders/infos/overlay_background_infos.hh
  engines/overlay/shaders/infos/overlay_common_infos.hh
  engines/overlay/shaders/infos/overlay_edit_mode_infos.hh
  engines/overlay/shaders/infos/overlay_extra_infos.hh
  engines/overlay/shaders/infos/overlay_facing_infos.hh
  engines/overlay/shaders/infos/overlay_fullscreen_infos.hh
  engines/overlay/shaders/infos/overlay_grid_infos.hh
  engines/overlay/shaders/infos/overlay_outline_infos.hh
  engines/overlay/shaders/infos/overlay_paint_infos.hh
  engines/overlay/shaders/infos/overlay_sculpt_curves_infos.hh
  engines/overlay/shaders/infos/overlay_sculpt_infos.hh
  engines/overlay/shaders/infos/overlay_viewer_attribute_infos.hh
  engines/overlay/shaders/infos/overlay_volume_infos.hh
  engines/overlay/shaders/infos/overlay_wireframe_infos.hh

  engines/overlay/shaders/overlay_antialiasing.bsl.hh
  engines/overlay/shaders/overlay_armature.bsl.hh
  engines/overlay/shaders/overlay_background_frag.glsl
  engines/overlay/shaders/overlay_clipbound_vert.glsl
  engines/overlay/shaders/overlay_common_lib.glsl
  engines/overlay/shaders/overlay_common.bsl.hh
  engines/overlay/shaders/overlay_depth_only_curves_vert.glsl
  engines/overlay/shaders/overlay_depth_only_frag.glsl
  engines/overlay/shaders/overlay_depth_only_gpencil_frag.glsl
  engines/overlay/shaders/overlay_depth_only_gpencil_vert.glsl
  engines/overlay/shaders/overlay_depth_only_mesh_conservative_vert.glsl
  engines/overlay/shaders/overlay_depth_only_pointcloud_vert.glsl
  engines/overlay/shaders/overlay_depth_only_vert.glsl
  engines/overlay/shaders/overlay_edit_curve_handle_vert.glsl
  engines/overlay/shaders/overlay_edit_curve_normals_vert.glsl
  engines/overlay/shaders/overlay_edit_curve_point_vert.glsl
  engines/overlay/shaders/overlay_edit_curve_wire_vert.glsl
  engines/overlay/shaders/overlay_edit_curves_handle_vert.glsl
  engines/overlay/shaders/overlay_edit_gpencil_canvas_vert.glsl
  engines/overlay/shaders/overlay_edit_lattice_point_vert.glsl
  engines/overlay/shaders/overlay_edit_lattice_wire_vert.glsl
  engines/overlay/shaders/overlay_edit_mesh_analysis_frag.glsl
  engines/overlay/shaders/overlay_edit_mesh_analysis_vert.glsl
  engines/overlay/shaders/overlay_edit_mesh_common_lib.glsl
  engines/overlay/shaders/overlay_edit_mesh_depth_vert.glsl
  engines/overlay/shaders/overlay_edit_mesh_frag.glsl
  engines/overlay/shaders/overlay_edit_mesh_normal_vert.glsl
  engines/overlay/shaders/overlay_edit_mesh_skin_root_vert.glsl
  engines/overlay/shaders/overlay_edit_mesh_vert.glsl
  engines/overlay/shaders/overlay_edit_mesh_lib.glsl
  engines/overlay/shaders/overlay_edit_mesh_edge_vert.glsl
  engines/overlay/shaders/overlay_edit_mesh_facedot_vert.glsl
  engines/overlay/shaders/overlay_edit_particle_point_vert.glsl
  engines/overlay/shaders/overlay_edit_particle_strand_vert.glsl
  engines/overlay/shaders/overlay_edit_pointcloud_vert.glsl
  engines/overlay/shaders/overlay_edit_uv_edges_frag.glsl
  engines/overlay/shaders/overlay_edit_uv_edges_vert.glsl
  engines/overlay/shaders/overlay_edit_uv_face_dots_vert.glsl
  engines/overlay/shaders/overlay_edit_uv_faces_vert.glsl
  engines/overlay/shaders/overlay_edit_uv_image_mask_frag.glsl
  engines/overlay/shaders/overlay_edit_uv_image_vert.glsl
  engines/overlay/shaders/overlay_edit_uv_stretching_vert.glsl
  engines/overlay/shaders/overlay_edit_uv_tiled_image_borders_vert.glsl
  engines/overlay/shaders/overlay_edit_uv_verts_frag.glsl
  engines/overlay/shaders/overlay_edit_uv_verts_vert.glsl
  engines/overlay/shaders/overlay_extra_frag.glsl
  engines/overlay/shaders/overlay_extra_groundline_vert.glsl
  engines/overlay/shaders/overlay_extra_lightprobe_grid_vert.glsl
  engines/overlay/shaders/overlay_extra_loose_point_frag.glsl
  engines/overlay/shaders/overlay_extra_loose_point_vert.glsl
  engines/overlay/shaders/overlay_extra_point_vert.glsl
  engines/overlay/shaders/overlay_extra_vert.glsl
  engines/overlay/shaders/overlay_extra_wire_frag.glsl
  engines/overlay/shaders/overlay_extra_wire_vert.glsl
  engines/overlay/shaders/overlay_facing_frag.glsl
  engines/overlay/shaders/overlay_facing_vert.glsl
  engines/overlay/shaders/overlay_fullscreen_vert.glsl
  engines/overlay/shaders/overlay_grid_frag.glsl
  engines/overlay/shaders/overlay_grid_vert.glsl
  engines/overlay/shaders/overlay_grid_common_lib.glsl
  engines/overlay/shaders/overlay_gsplat.bsl.hh
  engines/overlay/shaders/overlay_image_frag.glsl
  engines/overlay/shaders/overlay_image_vert.glsl
  engines/overlay/shaders/overlay_line_packing.bsl.hh
  engines/overlay/shaders/overlay_motion_path_line_frag.glsl
  engines/overlay/shaders/overlay_motion_path_line_vert.glsl
  engines/overlay/shaders/overlay_motion_path_point_vert.glsl
  engines/overlay/shaders/overlay_outline_detect_frag.glsl
  engines/overlay/shaders/overlay_outline_prepass_curves_vert.glsl
  engines/overlay/shaders/overlay_outline_prepass_frag.glsl
  engines/overlay/shaders/overlay_outline_prepass_gpencil_frag.glsl
  engines/overlay/shaders/overlay_outline_prepass_gpencil_vert.glsl
  engines/overlay/shaders/overlay_outline_prepass_pointcloud_vert.glsl
  engines/overlay/shaders/overlay_outline_prepass_vert.glsl
  engines/overlay/shaders/overlay_outline_prepass_wire_vert.glsl
  engines/overlay/shaders/overlay_paint_face_vert.glsl
  engines/overlay/shaders/overlay_paint_point_vert.glsl
  engines/overlay/shaders/overlay_paint_texture_frag.glsl
  engines/overlay/shaders/overlay_paint_texture_vert.glsl
  engines/overlay/shaders/overlay_paint_weight_frag.glsl
  engines/overlay/shaders/overlay_paint_weight_vert.glsl
  engines/overlay/shaders/overlay_paint_wire_vert.glsl
  engines/overlay/shaders/overlay_particle_frag.glsl
  engines/overlay/shaders/overlay_particle_vert.glsl
  engines/overlay/shaders/overlay_particle_hair_vert.glsl
  engines/overlay/shaders/overlay_particle_shape_vert.glsl
  engines/overlay/shaders/overlay_particle_shape_frag.glsl
  engines/overlay/shaders/overlay_point_varying_color_frag.glsl
  engines/overlay/shaders/overlay_point_varying_color_varying_outline_aa_frag.glsl
  engines/overlay/shaders/overlay_sculpt_curves_cage_vert.glsl
  engines/overlay/shaders/overlay_sculpt_curves_selection_frag.glsl
  engines/overlay/shaders/overlay_sculpt_curves_selection_vert.glsl
  engines/overlay/shaders/overlay_sculpt_mask_frag.glsl
  engines/overlay/shaders/overlay_sculpt_mask_vert.glsl
  engines/overlay/shaders/overlay_uniform_color_frag.glsl
  engines/overlay/shaders/overlay_varying_color.glsl
  engines/overlay/shaders/overlay_viewer_attribute_curve_vert.glsl
  engines/overlay/shaders/overlay_viewer_attribute_curves_vert.glsl
  engines/overlay/shaders/overlay_viewer_attribute_frag.glsl
  engines/overlay/shaders/overlay_viewer_attribute_mesh_vert.glsl
  engines/overlay/shaders/overlay_viewer_attribute_pointcloud_vert.glsl
  engines/overlay/shaders/overlay_volume_gridlines_vert.glsl
  engines/overlay/shaders/overlay_volume_velocity_vert.glsl
  engines/overlay/shaders/overlay_wireframe_frag.glsl
  engines/overlay/shaders/overlay_wireframe_vert.glsl
  engines/overlay/shaders/overlay_xray_fade.bsl.hh

  engines/overlay/overlay_shader_shared.hh
)

set(SHADER_SRC_IMAGE
  engines/image/shaders/infos/engine_image_infos.hh

  engines/image/shaders/image_engine_color_frag.glsl
  engines/image/shaders/image_engine_color_vert.glsl
  engines/image/shaders/image_engine_depth_frag.glsl
  engines/image/shaders/image_engine_depth_vert.glsl
  engines/image/shaders/image_engine_image_frag.glsl
  engines/image/shaders/image_engine_image_tiled_frag.glsl
  engines/image/shaders/image_engine_lib.glsl

  engines/image/image_shader_shared.hh
)

set(SHADER_SRC_GPENCIL
  engines/gpencil/shaders/infos/gpencil_infos.hh

  engines/gpencil/shaders/gpencil_frag.glsl
  engines/gpencil/shaders/gpencil_vert.glsl
  engines/gpencil/shaders/gpencil_antialiasing_accumulation_frag.glsl
  engines/gpencil/shaders/gpencil_antialiasing_frag.glsl
  engines/gpencil/shaders/gpencil_antialiasing_vert.glsl
  engines/gpencil/shaders/gpencil_common_lib.glsl
  engines/gpencil/shaders/gpencil_fullscreen_vert.glsl
  engines/gpencil/shaders/gpencil_layer_blend_frag.glsl
  engines/gpencil/shaders/gpencil_mask_invert_frag.glsl
  engines/gpencil/shaders/gpencil_depth_merge_frag.glsl
  engines/gpencil/shaders/gpencil_depth_merge_vert.glsl
  engines/gpencil/shaders/gpencil_depth_pass_merge_frag.glsl
  engines/gpencil/shaders/gpencil_vfx.bsl.hh

  engines/gpencil/gpencil_defines.hh
  engines/gpencil/gpencil_shader_shared.hh
)

set(SHADER_SRC_SELECT_ID
  engines/select/shaders/infos/select_id_infos.hh

  engines/select/shaders/select_id_vert.glsl
  engines/select/shaders/select_id_frag.glsl
  engines/select/shaders/select_lib.glsl
  engines/select/shaders/select_lib.bsl.hh
  engines/select/shaders/select_debug_frag.glsl

  engines/select/select_defines.hh
  engines/select/select_shader_shared.hh
)

set(SHADER_SRC_WORKBENCH
  engines/workbench/shaders/infos/workbench_effect_antialiasing_infos.hh

  engines/workbench/shaders/workbench_cavity.bsl.hh
  engines/workbench/shaders/workbench_common.bsl.hh
  engines/workbench/shaders/workbench_composite.bsl.hh
  engines/workbench/shaders/workbench_curvature.bsl.hh
  engines/workbench/shaders/workbench_fx_dof.bsl.hh
  engines/workbench/shaders/workbench_fx_outline.bsl.hh
  engines/workbench/shaders/workbench_effect_smaa_frag.glsl
  engines/workbench/shaders/workbench_effect_smaa_vert.glsl
  engines/workbench/shaders/workbench_fx_taa.bsl.hh
  engines/workbench/shaders/workbench_image.bsl.hh
  engines/workbench/shaders/workbench_matcap.bsl.hh
  engines/workbench/shaders/workbench_material.bsl.hh
  engines/workbench/shaders/workbench_depth.bsl.hh
  engines/workbench/shaders/workbench_prepass.bsl.hh
  engines/workbench/shaders/workbench_shadow.bsl.hh
  engines/workbench/shaders/workbench_shadow_raytrace.bsl.hh
  engines/workbench/shaders/workbench_shadow_visibility.bsl.hh
  engines/workbench/shaders/workbench_transparent_resolve.bsl.hh
  engines/workbench/shaders/workbench_volume.bsl.hh
  engines/workbench/shaders/workbench_world_light.bsl.hh

  engines/workbench/workbench_defines.hh
  engines/workbench/workbench_shader_shared.hh
)

find_program(SLANGC_EXECUTABLE NAMES slangc
  HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin"
        "D:/packman-repo/chk/slang/2024.1.34/bin"
        "D:/下载/ReSTIR-PT-Enhanced-master/external/packman/slang/bin"
)
if(WITH_VULKAN_BACKEND)
  set_property(SOURCE
    engines/eevee/eevee_pathtracing.cc
    engines/eevee/eevee_pathtracing_history.cc
    engines/eevee/eevee_sequence_render.cc
    APPEND PROPERTY COMPILE_DEFINITIONS WITH_VULKAN_BACKEND)
endif()
if(WITH_VULKAN_BACKEND AND SLANGC_EXECUTABLE)
  add_definitions(-DWITH_EEVEE_PT_SER)
  set(PT_SLANG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/engines/eevee/shaders")
  set(PT_SPV_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/pt_spv")
  file(MAKE_DIRECTORY "${PT_SPV_OUT_DIR}")

  # Full medium integration makes Slang's -O2 pass expensive. The much smaller surface
  # kernel can still use -O2 for interactive tracing in fast builds.
  option(EEVEE_PT_FAST_SHADERS "Use -O1 for general Slang PT shaders with volume support" ON)
  if(EEVEE_PT_FAST_SHADERS)
    set(_pt_general_opt -O1)
  else()
    set(_pt_general_opt -O2)
  endif()

  macro(compile_pt_slang OUT_SPV SRC_FILE STAGE OPT_LEVEL EXTRA_ARGS)
    add_custom_command(
      OUTPUT "${PT_SPV_OUT_DIR}/${OUT_SPV}"
      COMMAND "${SLANGC_EXECUTABLE}" "${PT_SLANG_DIR}/${SRC_FILE}"
              -I "${PT_SLANG_DIR}" -I "${CMAKE_CURRENT_SOURCE_DIR}/engines/eevee"
              -target spirv -profile spirv_1_5 -stage ${STAGE}
              ${EXTRA_ARGS} "$<IF:$<CONFIG:Debug>,-O0,${OPT_LEVEL}>"
              -o "${PT_SPV_OUT_DIR}/${OUT_SPV}"
      DEPENDS "${PT_SLANG_DIR}/${SRC_FILE}" ${ARGN}
      COMMENT "Compiling Slang PT shader: ${OUT_SPV}"
    )
  endmacro()

  set(_pt_ray_flags "${PT_SLANG_DIR}/../eevee_pathtracing_ray_flags.h")
  set(_pt_trace_deps
    ${_pt_ray_flags}
    "${PT_SLANG_DIR}/pt_ray_backend.slangh"
    "${PT_SLANG_DIR}/pt_trace_core.slangh"
    "${PT_SLANG_DIR}/pt_rpte_common.slangh"
    "${PT_SLANG_DIR}/pt_subsurface.slangh"
    "${PT_SLANG_DIR}/pt_light_sampling.slangh"
    "${PT_SLANG_DIR}/eevee_pathtracing_light_lib.bsl.hh"
    "${CMAKE_CURRENT_SOURCE_DIR}/../gpu/shaders/common/gpu_shader_hwrt_light_sample.bsl.hh"
  )
  set(_pt_volume_deps ${_pt_trace_deps} "${PT_SLANG_DIR}/pt_volume.slangh")

  compile_pt_slang(pt_miss.spv          pt_miss.slang          miss          ${_pt_general_opt} "")
  compile_pt_slang(pt_closesthit.spv    pt_closesthit.slang    closesthit    ${_pt_general_opt} "")
  compile_pt_slang(pt_raygen_ser.spv    pt_trace_raygen.slang  raygeneration ${_pt_general_opt}
    "-DPT_USE_SER=1;-capability;spvShaderInvocationReorderNV;-capability;spvRayQueryKHR;-capability;spvShaderNonUniformEXT"
    ${_pt_volume_deps})
  compile_pt_slang(pt_raygen_ser_surface.spv pt_trace_raygen.slang raygeneration -O2
    "-DPT_USE_SER=1;-DPT_SURFACE_ONLY=1;-capability;spvShaderInvocationReorderNV;-capability;spvRayQueryKHR;-capability;spvShaderNonUniformEXT"
    ${_pt_trace_deps})
  compile_pt_slang(pt_raygen_ser_simple_vol.spv pt_trace_raygen.slang raygeneration -O2
    "-DPT_USE_SER=1;-DPT_NO_VDB=1;-capability;spvShaderInvocationReorderNV;-capability;spvRayQueryKHR;-capability;spvShaderNonUniformEXT"
    ${_pt_trace_deps})
  set(_pt_compute_args "-DPT_USE_SER=0;-capability;spvRayQueryKHR;-capability;spvShaderNonUniformEXT")
  compile_pt_slang(pt_trace_compute.spv pt_trace_compute.slang compute ${_pt_general_opt}
    "${_pt_compute_args}" ${_pt_volume_deps})
  compile_pt_slang(pt_trace_compute_surface.spv pt_trace_compute.slang compute -O2
    "${_pt_compute_args};-DPT_SURFACE_ONLY=1" ${_pt_trace_deps})
  compile_pt_slang(pt_trace_compute_simple_vol.spv pt_trace_compute.slang compute -O2
    "${_pt_compute_args};-DPT_NO_VDB=1" ${_pt_trace_deps})
  compile_pt_slang(pt_sharc_train.spv   pt_sharc_train.slang   compute -O2
    "${_pt_compute_args};-DPT_SURFACE_ONLY=1;-DPT_SHARC_TRAIN_PASS=1" ${_pt_trace_deps})
  compile_pt_slang(pt_hardware_shadows.spv pt_hardware_shadows.slang compute -O2
    "-DPT_HW_SHADOW_POS_FETCH=1;-capability;spvRayQueryKHR;-capability;spvShaderNonUniformEXT;-capability;spvRayTracingPositionFetchKHR" ${_pt_ray_flags})
  compile_pt_slang(pt_hardware_shadows_noposfetch.spv pt_hardware_shadows.slang compute -O2
    "-DPT_HW_SHADOW_POS_FETCH=0;-capability;spvRayQueryKHR;-capability;spvShaderNonUniformEXT" ${_pt_ray_flags})
  set(_pt_rpte_deps ${_pt_trace_deps} "${PT_SLANG_DIR}/pt_rpte_passes.slangh")
  compile_pt_slang(pt_rpte_dupmap.spv   pt_rpte_dupmap.slang   compute -O2
    "${_pt_compute_args};-DPT_SURFACE_ONLY=1;-DPT_RPTE_PASS=1;-DPT_RPTE_DUPMAP_PASS=1" ${_pt_rpte_deps})
  compile_pt_slang(pt_rpte_temporal.spv pt_rpte_temporal.slang compute -O2
    "${_pt_compute_args};-DPT_SURFACE_ONLY=1;-DPT_RPTE_PASS=1;-DPT_RPTE_TEMPORAL_PASS=1" ${_pt_rpte_deps})
  compile_pt_slang(pt_rpte_spatial.spv  pt_rpte_spatial.slang  compute -O2
    "${_pt_compute_args};-DPT_SURFACE_ONLY=1;-DPT_RPTE_PASS=1;-DPT_RPTE_SPATIAL_PASS=1" ${_pt_rpte_deps})
  compile_pt_slang(pt_rpte_resolve.spv  pt_rpte_resolve.slang  compute -O2
    "${_pt_compute_args};-DPT_SURFACE_ONLY=1;-DPT_RPTE_PASS=1;-DPT_RPTE_RESOLVE_PASS=1" ${_pt_rpte_deps})

  set(PT_SPV_C "")
  foreach(SPV_NAME pt_miss.spv pt_closesthit.spv pt_raygen_ser.spv
                   pt_raygen_ser_surface.spv pt_raygen_ser_simple_vol.spv
                   pt_trace_compute.spv
                   pt_trace_compute_surface.spv pt_trace_compute_simple_vol.spv pt_sharc_train.spv
                   pt_hardware_shadows.spv pt_hardware_shadows_noposfetch.spv
                   pt_rpte_dupmap.spv pt_rpte_temporal.spv pt_rpte_spatial.spv pt_rpte_resolve.spv)
    set(_spv_in "${PT_SPV_OUT_DIR}/${SPV_NAME}")
    set(_spv_c "${PT_SPV_OUT_DIR}/${SPV_NAME}.c")
    add_custom_command(
      OUTPUT "${_spv_c}"
      COMMAND "$<TARGET_FILE:datatoc>" "${_spv_in}" "${_spv_c}"
      DEPENDS "${_spv_in}" datatoc
      COMMENT "datatoc: ${SPV_NAME}")
    set_source_files_properties("${_spv_c}" PROPERTIES GENERATED TRUE)
    list(APPEND PT_SPV_C "${_spv_c}")
  endforeach()
  list(APPEND SRC ${PT_SPV_C})
endif()

# These tests depend on gpu_shader_test, so they're only included when
# WITH_GPU_BACKEND_TESTS is enabled.
set(GLSL_TEST_SRC
  engines/eevee/shaders/eevee_test_fast_gi.bsl.hh
  engines/eevee/shaders/eevee_test_gbuffer_closure.bsl.hh
  engines/eevee/shaders/eevee_test_gbuffer_normal.bsl.hh
  engines/eevee/shaders/eevee_test_occupancy.bsl.hh
  engines/eevee/shaders/eevee_test_shadow.bsl.hh
)

if(WITH_GTESTS)
  if(WITH_GPU_BACKEND_TESTS)
    list(APPEND SHADER_SRC_EEVEE ${GLSL_TEST_SRC})
  endif()
endif()

set(GLSL_INC
  ../gpu
  ../gpu/intern
  ../gpu/shaders
  ../gpu/shaders/common
  ../gpu/shaders/compat
  ../gpu/shaders/infos
  ../gpu/shaders/material
  ../gpu/shaders/nodes

  engines/gpencil
  engines/gpencil/shaders
  engines/gpencil/shaders/infos
  engines/workbench
  engines/workbench/shaders
  engines/workbench/shaders/infos
  engines/eevee
  engines/eevee/shaders
  engines/eevee/shaders/infos
  engines/overlay
  engines/overlay/shaders
  engines/overlay/shaders/infos
  engines/select
  engines/select/shaders
  engines/select/shaders/infos
  engines/image
  engines/image/shaders
  engines/image/shaders/infos

  intern
  intern/shaders
)

set(GLSL_C "")
foreach(GLSL_FILE ${SHADER_SRC_DRAW})
  glsl_to_c(${GLSL_FILE} GLSL_C GLSL_INC)
endforeach()
foreach(GLSL_FILE ${SHADER_SRC_EEVEE})
  glsl_to_c(${GLSL_FILE} GLSL_C GLSL_INC)
endforeach()
foreach(GLSL_FILE ${SHADER_SRC_OVERLAY})
  glsl_to_c(${GLSL_FILE} GLSL_C GLSL_INC)
endforeach()
foreach(GLSL_FILE ${SHADER_SRC_IMAGE})
  glsl_to_c(${GLSL_FILE} GLSL_C GLSL_INC)
endforeach()
foreach(GLSL_FILE ${SHADER_SRC_GPENCIL})
  glsl_to_c(${GLSL_FILE} GLSL_C GLSL_INC)
endforeach()
foreach(GLSL_FILE ${SHADER_SRC_SELECT_ID})
  glsl_to_c(${GLSL_FILE} GLSL_C GLSL_INC)
endforeach()
foreach(GLSL_FILE ${SHADER_SRC_WORKBENCH})
  glsl_to_c(${GLSL_FILE} GLSL_C GLSL_INC)
endforeach()

blender_add_lib(bf_draw_shaders "${GLSL_C}" "" "" "")
blender_set_target_unity_build(bf_draw_shaders 10)

list(APPEND LIB
  PRIVATE bf::animrig
  bf_draw_shaders
)

if(WIN32)
  list(APPEND LIB
    PRIVATE d3d12
    PRIVATE dxgi
  )
endif()

macro(generate_glsl_headers GLSL_SRC_VAR NAME)
  set(GLSL_SOURCE_CONTENT "")
  set(GLSL_METADATA_CONTENT "")
  set(GLSL_INFOS_CONTENT "")

  foreach(GLSL_FILE ${GLSL_SRC_VAR})
    cmake_path(GET GLSL_FILE FILENAME GLSL_FILE_NAME)
    string(REPLACE "." "_" GLSL_FILE_NAME_UNDERSCORES ${GLSL_FILE_NAME})
    string(APPEND GLSL_FILE_NAME_UNDERSCORES "_tmp")
    string(APPEND GLSL_SOURCE_CONTENT "SHADER_SOURCE\(${GLSL_FILE_NAME_UNDERSCORES}, \"${GLSL_FILE_NAME}\", \"${GLSL_FILE}\"\)\n")
    string(APPEND GLSL_METADATA_CONTENT "#include \"${GLSL_FILE}.hh\"\n")
    string(APPEND GLSL_INFOS_CONTENT "#include \"${GLSL_FILE}.info\"\n")
  endforeach()

  set(glsl_source_list_file "${CMAKE_CURRENT_BINARY_DIR}/glsl_${NAME}_source_list.h")
  set(glsl_metadata_list_file "${CMAKE_CURRENT_BINARY_DIR}/glsl_${NAME}_metadata_list.hh")
  set(glsl_infos_list_file "${CMAKE_CURRENT_BINARY_DIR}/glsl_${NAME}_infos_list.hh")

  file(GENERATE OUTPUT ${glsl_source_list_file} CONTENT "${GLSL_SOURCE_CONTENT}")
  file(GENERATE OUTPUT ${glsl_metadata_list_file} CONTENT "${GLSL_METADATA_CONTENT}")
  file(GENERATE OUTPUT ${glsl_infos_list_file} CONTENT "${GLSL_INFOS_CONTENT}")

  list(APPEND SRC ${glsl_source_list_file})
  list(APPEND SRC ${glsl_metadata_list_file})
  list(APPEND SRC ${glsl_infos_list_file})
endmacro()

generate_glsl_headers("${SHADER_SRC_DRAW}" "draw")
generate_glsl_headers("${SHADER_SRC_EEVEE}" "eevee")
generate_glsl_headers("${SHADER_SRC_OVERLAY}" "overlay")
generate_glsl_headers("${SHADER_SRC_IMAGE}" "image")
generate_glsl_headers("${SHADER_SRC_GPENCIL}" "gpencil")
generate_glsl_headers("${SHADER_SRC_SELECT_ID}" "select_id")
generate_glsl_headers("${SHADER_SRC_WORKBENCH}" "workbench")

list(APPEND INC ${CMAKE_CURRENT_BINARY_DIR})

target_include_directories(bf_draw_shaders PUBLIC ${CMAKE_CURRENT_BINARY_DIR})

if(WITH_DRAW_DEBUG)
  list(APPEND SRC
    engines/select/select_debug_engine.cc
  )
  add_definitions(-DWITH_DRAW_DEBUG)
endif()

if(WITH_MOD_FLUID)
  list(APPEND INC
    ../../../intern/mantaflow/extern
  )
  add_definitions(-DWITH_FLUID)
endif()

if(WITH_FREESTYLE)
  add_definitions(-DWITH_FREESTYLE)
endif()

if(WITH_XR_OPENXR)
  add_definitions(-DWITH_XR_OPENXR)
endif()

if(WITH_GTESTS)
  if(WITH_GPU_DRAW_TESTS)
    add_definitions(-DWITH_GPU_DRAW_TESTS)
    if(WITH_OPENGL_BACKEND)
      add_definitions(-DWITH_OPENGL_BACKEND)
    endif()
    if(WITH_METAL_BACKEND)
      add_definitions(-DWITH_METAL_BACKEND)
    endif()
    if(WITH_VULKAN_BACKEND)
      add_definitions(-DWITH_VULKAN_BACKEND)
      list(APPEND LIB
        PRIVATE bf::dependencies::optional::vulkan
      )
    endif()
  endif()
endif()

blender_add_lib(bf_draw "${SRC}" "${INC}" "${INC_SYS}" "${LIB}")
add_library(bf::draw ALIAS bf_draw)


if(WITH_GTESTS)
  if(WITH_GPU_DRAW_TESTS)
    set(TEST_SRC
      tests/draw_curves_test.cc
      tests/draw_pass_test.cc
      tests/eevee_test.cc

      tests/draw_testing.hh
    )
    set(TEST_INC
      ${INC}
      ../../../intern/ghost
      ../gpu/tests
    )
    set(TEST_LIB
      ${LIB}
    )
    set(TEST_COMMON_SRC
      tests/draw_testing.cc
    )
    if(NOT WITH_TESTS_SINGLE_BINARY)
      list(APPEND TEST_COMMON_SRC
        ../gpu/tests/gpu_testing.cc
        ../gpu/tests/gpu_testing.hh
      )
    else()
      list(APPEND TEST_LIB gpu_tests)
    endif()
    blender_add_test_suite_lib(draw "${TEST_SRC}" "${TEST_INC}" "${INC_SYS}" "${TEST_LIB}" "${TEST_COMMON_SRC}")
  endif()
endif()
