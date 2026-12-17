/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"
#  include "draw_view_infos.hh"
#  include "eevee_common_infos.hh"
#  include "eevee_defines.hh"
#  include "eevee_fullscreen_infos.hh"
#  include "eevee_sampling_infos.hh"
#  include "eevee_filter_material_shared.hh"
#endif

#include "gpu_shader_create_info.hh"

GPU_SHADER_CREATE_INFO(eevee_filter_object_info_data)
TYPEDEF_SOURCE("eevee_filter_material_shared.hh")
UNIFORM_BUF(FILTER_OBJECT_INFO_BUF_SLOT, FilterObjectInfoData, filter_object_buf[FILTER_OBJECT_INFO_MAX])
UNIFORM_BUF(FILTER_GRAPH_INPUT_BUF_SLOT, FilterGraphInputHandleData, filter_graph_input_buf[FILTER_GRAPH_INPUT_MAX])
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_material)
DEFINE("MAT_FILTER")
SAMPLER(FILTER_SCENE_COLOR_TEX_SLOT, sampler2D, scene_color_tx)
SAMPLER(FILTER_AOV_COLOR_TEX_SLOT, sampler2DArray, rp_color_tx)
SAMPLER(FILTER_AOV_VALUE_TEX_SLOT, sampler2DArray, rp_value_tx)
SAMPLER(FILTER_DEPTH_TEX_SLOT, sampler2DDepth, depth_tx)
SAMPLER(FILTER_CRYPTOMATTE_TEX_SLOT, sampler2D, cryptomatte_tx)
SAMPLER(FILTER_GRAPH_INPUT_TEX_SLOT, sampler2DArray, filter_graph_input_tx)
/* Filter passes do not use the deferred radiance textures in this slot range. */
SAMPLER(20, sampler2DArray, filter_direct_0_tx)
SAMPLER(21, sampler2DArray, filter_direct_1_tx)
SAMPLER(22, sampler2DArray, filter_direct_2_tx)
SAMPLER(23, sampler2DArray, filter_direct_3_tx)
PUSH_CONSTANT(int2, filter_pass_size)
PUSH_CONSTANT(int, filter_output_index)
PUSH_CONSTANT(bool, filter_output_data)
FRAGMENT_OUT(0, float4, out_color)
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_render_pass_out)
ADDITIONAL_INFO(eevee_filter_object_info_data)
ADDITIONAL_INFO(eevee_render_texture_data)
ADDITIONAL_INFO(eevee_sampling_data)
ADDITIONAL_INFO(eevee_utility_texture)
ADDITIONAL_INFO(draw_view)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_object_mask)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16)
SAMPLER(0, sampler2D, cryptomatte_tx)
PUSH_CONSTANT(int, object_count)
IMAGE(0, SFLOAT_16, write, image2DArray, mask_img)
ADDITIONAL_INFO(eevee_filter_object_info_data)
COMPUTE_SOURCE("eevee_filter_object_mask_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_sdf_seed)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16)
SAMPLER(0, sampler2DArray, mask_tx)
PUSH_CONSTANT(int, mask_layer)
PUSH_CONSTANT(float, threshold)
IMAGE(0, SINT_16_16, write, iimage2D, seeds_img)
COMPUTE_SOURCE("eevee_filter_sdf_seed_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_sdf_distance)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16)
SAMPLER(0, sampler2DArray, mask_tx)
SAMPLER(1, isampler2D, nearest_tx)
PUSH_CONSTANT(int, mask_layer)
PUSH_CONSTANT(float, threshold)
IMAGE(0, SFLOAT_32, write, image2DArray, result_img)
COMPUTE_SOURCE("eevee_filter_sdf_resolve_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_extend)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16)
SAMPLER(0, sampler2DArray, mask_tx)
SAMPLER(1, isampler2D, nearest_tx)
SAMPLER(2, sampler2DArray, source_tx)
PUSH_CONSTANT(int, mask_layer)
PUSH_CONSTANT(int, source_layer)
PUSH_CONSTANT(float, threshold)
PUSH_CONSTANT(float, distance_limit)
IMAGE(0, SFLOAT_32_32_32_32, write, image2DArray, output_img)
COMPUTE_SOURCE("eevee_filter_extend_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_graph_image_import)
DO_STATIC_COMPILATION()
SAMPLER(0, sampler2D, image_tx)
FRAGMENT_OUT(0, float4, out_color)
FRAGMENT_SOURCE("eevee_filter_graph_image_import_frag.glsl")
ADDITIONAL_INFO(eevee_fullscreen)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_graph_input_copy)
DO_STATIC_COMPILATION()
SAMPLER(0, sampler2DArray, input_tx)
PUSH_CONSTANT(int, input_layer)
PUSH_CONSTANT(int2, target_extent)
PUSH_CONSTANT(int, resample_mode)
PUSH_CONSTANT(bool, invert_alpha)
FRAGMENT_OUT(0, float4, out_color)
FRAGMENT_SOURCE("eevee_filter_graph_input_copy_frag.glsl")
ADDITIONAL_INFO(eevee_fullscreen)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_filter_graph_resolve)
DO_STATIC_COMPILATION()
SAMPLER(0, sampler2D, scene_color_tx)
SAMPLER(1, sampler2DArray, rp_color_tx)
SAMPLER(2, sampler2DArray, rp_value_tx)
SAMPLER(3, sampler2DDepth, depth_tx)
SAMPLER(4, sampler2DArray, filter_graph_input_tx)
PUSH_CONSTANT(int2, target_extent)
PUSH_CONSTANT(int, resolve_mode)
FRAGMENT_OUT(0, float4, out_color)
FRAGMENT_SOURCE("eevee_filter_graph_resolve_frag.glsl")
ADDITIONAL_INFO(eevee_fullscreen)
ADDITIONAL_INFO(draw_view)
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_filter_object_info_data)
GPU_SHADER_CREATE_END()
