/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"

#  include "draw_view_infos.hh"

#  include "eevee_common_infos.hh"
#  include "eevee_fullscreen_infos.hh"
#  include "eevee_light_infos.hh"
#  include "eevee_sampling_infos.hh"
#  include "eevee_shadow_infos.hh"
#endif

#include "eevee_defines.hh"
#include "gpu_shader_create_info.hh"

GPU_SHADER_CREATE_INFO(eevee_stencil_value_visualize)
DO_STATIC_COMPILATION()
ADDITIONAL_INFO(eevee_fullscreen)
PUSH_CONSTANT(int, stencil_value)
PUSH_CONSTANT(bool, is_background)
FRAGMENT_OUT(0, float4, out_color)
DEPTH_WRITE(DepthWrite::ANY)
FRAGMENT_SOURCE("eevee_stencil_value_visualize_frag.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_stencil_snapshot_visualize)
DO_STATIC_COMPILATION()
DEFINE("STENCIL_SNAPSHOT_PREVIEW")
ADDITIONAL_INFO(eevee_fullscreen)
SAMPLER(0, usampler2D, stencil_value_tx)
SAMPLER(1, sampler2D, depth_tx)
PUSH_CONSTANT(float, background_depth)
FRAGMENT_OUT(0, float4, out_color)
FRAGMENT_SOURCE("eevee_stencil_value_visualize_frag.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_surf_npr)
DEFINE("NPR_SHADER")
DEFINE("MAT_DEFERRED_NPR")
DEFINE("CREATE_INFO_eevee_RenderPassOutput")
DEFINE("MAT_SURFACE_CULL")
TYPEDEF_SOURCE("eevee_render_texture_shared.hh")
PUSH_CONSTANT(int, surface_cull_mode)
FRAGMENT_OUT(0, float4, out_radiance)
FRAGMENT_OUT(1, uint, npr_layer_coverage)
FRAGMENT_OUT(2, float4, npr_displacement)
SAMPLER(NPR_RADIANCE_TEX_SLOT, sampler2D, radiance_tx)
SAMPLER(LIGHT_SHADER_NPR_TEX_SLOT, sampler2DArray, light_shader_tx)
SAMPLER(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 0, sampler2D, indirect_radiance_1_tx)
SAMPLER(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 1, sampler2D, indirect_radiance_2_tx)
SAMPLER(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 2, sampler2D, indirect_radiance_3_tx)
SAMPLER(PT_NPR_DIFFUSE_DIRECT_TEX_SLOT, sampler2D, pt_npr_diffuse_direct_tx)
SAMPLER(PT_NPR_SPECULAR_DIRECT_TEX_SLOT, sampler2D, pt_npr_specular_direct_tx)
SAMPLER(PT_NPR_DIFFUSE_INDIRECT_TEX_SLOT, sampler2D, pt_npr_diffuse_indirect_tx)
SAMPLER(PT_NPR_SPECULAR_INDIRECT_TEX_SLOT, sampler2D, pt_npr_specular_indirect_tx)
STORAGE_BUF(LIGHT_SHADER_INDEX_BUF_SLOT, read, int, light_shader_index_buf[])
STORAGE_BUF(LIGHT_SHADER_UNIFORM_BUF_SLOT, read, float4, light_shader_uniform_buf[])
PUSH_CONSTANT(bool, use_split_radiance)
PUSH_CONSTANT(bool, use_radiance_input_for_combined)
PUSH_CONSTANT(bool, use_pt_npr_channels)
ADDITIONAL_INFO(eevee_gbuffer_data)
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_utility_texture)
ADDITIONAL_INFO(eevee_sampling_data)
ADDITIONAL_INFO(eevee_light_data)
ADDITIONAL_INFO(eevee_shadow_data)
ADDITIONAL_INFO(eevee_hiz_data)
ADDITIONAL_INFO(draw_view)
ADDITIONAL_INFO(draw_view_culling)
ADDITIONAL_INFO(eevee_render_pass_inout)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_surf_npr_depth_offset)
DEFINE("NPR_SHADER")
DEFINE("MAT_DEFERRED_NPR")
DEFINE("CREATE_INFO_eevee_RenderPassOutput")
DEFINE("MAT_SURFACE_CULL")
TYPEDEF_SOURCE("eevee_render_texture_shared.hh")
DEPTH_WRITE(DepthWrite::ANY)
PUSH_CONSTANT(int, surface_cull_mode)
FRAGMENT_OUT(0, float4, out_radiance)
FRAGMENT_OUT(1, uint, npr_layer_coverage)
FRAGMENT_OUT(2, float4, npr_displacement)
SAMPLER(NPR_RADIANCE_TEX_SLOT, sampler2D, radiance_tx)
SAMPLER(LIGHT_SHADER_NPR_TEX_SLOT, sampler2DArray, light_shader_tx)
SAMPLER(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 0, sampler2D, indirect_radiance_1_tx)
SAMPLER(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 1, sampler2D, indirect_radiance_2_tx)
SAMPLER(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 2, sampler2D, indirect_radiance_3_tx)
SAMPLER(PT_NPR_DIFFUSE_DIRECT_TEX_SLOT, sampler2D, pt_npr_diffuse_direct_tx)
SAMPLER(PT_NPR_SPECULAR_DIRECT_TEX_SLOT, sampler2D, pt_npr_specular_direct_tx)
SAMPLER(PT_NPR_DIFFUSE_INDIRECT_TEX_SLOT, sampler2D, pt_npr_diffuse_indirect_tx)
SAMPLER(PT_NPR_SPECULAR_INDIRECT_TEX_SLOT, sampler2D, pt_npr_specular_indirect_tx)
STORAGE_BUF(LIGHT_SHADER_INDEX_BUF_SLOT, read, int, light_shader_index_buf[])
STORAGE_BUF(LIGHT_SHADER_UNIFORM_BUF_SLOT, read, float4, light_shader_uniform_buf[])
PUSH_CONSTANT(bool, use_split_radiance)
PUSH_CONSTANT(bool, use_radiance_input_for_combined)
PUSH_CONSTANT(bool, use_pt_npr_channels)
ADDITIONAL_INFO(eevee_gbuffer_data)
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_utility_texture)
ADDITIONAL_INFO(eevee_sampling_data)
ADDITIONAL_INFO(eevee_light_data)
ADDITIONAL_INFO(eevee_shadow_data)
ADDITIONAL_INFO(eevee_hiz_data)
ADDITIONAL_INFO(draw_view)
ADDITIONAL_INFO(draw_view_culling)
ADDITIONAL_INFO(eevee_render_pass_inout)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_surf_npr_direct_radiance)
SAMPLER(DIRECT_RADIANCE_NPR_TX_SLOT_1, usampler2DArray, direct_radiance_txs)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_surf_npr_probe_direct_radiance)
SAMPLER(DIRECT_RADIANCE_NPR_TX_SLOT_1 + 0, usampler2D, direct_radiance_1_tx)
SAMPLER(DIRECT_RADIANCE_NPR_TX_SLOT_1 + 1, usampler2D, direct_radiance_2_tx)
SAMPLER(DIRECT_RADIANCE_NPR_TX_SLOT_1 + 2, usampler2D, direct_radiance_3_tx)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_surf_npr_refraction_data)
PUSH_CONSTANT(bool, npr_background_resolved)
SAMPLER(BACK_HIZ_TX_SLOT, sampler2D, hiz_back_tx)
SAMPLER(BACK_RADIANCE_TX_SLOT, sampler2D, radiance_back_tx)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_surf_npr_refraction_volume_data)
SAMPLER(VOLUME_SCATTERING_TEX_SLOT, sampler3D, volume_scattering_tx)
SAMPLER(VOLUME_TRANSMITTANCE_TEX_SLOT, sampler3D, volume_transmittance_tx)
GPU_SHADER_CREATE_END()
