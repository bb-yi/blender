/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"
#  include "eevee_defines.hh"
#endif

#include "gpu_shader_create_info.hh"

GPU_SHADER_CREATE_INFO(eevee_npr_prepare_common)
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, usampler2D, region_tx)
STORAGE_BUF(0, write, uint, draw_args[])
PUSH_CONSTANT(float4, capture_grid)
PUSH_CONSTANT(bool, reset_command)
COMPUTE_SOURCE("eevee_npr_prepare_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_prepare)
DO_STATIC_COMPILATION()
ADDITIONAL_INFO(eevee_npr_prepare_common)
IMAGE(0, SFLOAT_16_16_16_16, write, image2DArray, target_img)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_prepare_value)
DO_STATIC_COMPILATION()
ADDITIONAL_INFO(eevee_npr_prepare_common)
IMAGE(0, SFLOAT_16, write, image2DArray, target_img)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_prepare_vector)
DO_STATIC_COMPILATION()
ADDITIONAL_INFO(eevee_npr_prepare_common)
IMAGE(0, SFLOAT_16_16, write, image2DArray, target_img)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_tiles)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, usampler2D, region_tx)
STORAGE_BUF(0, write, uint, npr_tiles[])
STORAGE_BUF(1, read_write, uint, draw_args[])
PUSH_CONSTANT(float4, capture_grid)
PUSH_CONSTANT(int2, target_size)
COMPUTE_SOURCE("eevee_npr_tiles_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_region_mask)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(32, 8, 1)
SAMPLER(0, usampler2D, region_tx)
IMAGE(0, UINT_32, write, uimage2D, row_mask_img)
COMPUTE_SOURCE("eevee_npr_region_mask_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_local_image)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8, 1)
SAMPLER(0, usampler2D, instance_tx)
SAMPLER(1, usampler2D, owner_tx)
SAMPLER(2, sampler2DArray, source_tx)
SAMPLER(3, sampler2D, snapshot_tx)
SAMPLER(4, sampler2DDepth, depth_tx)
SAMPLER(5, usampler2D, coverage_tx)
SAMPLER(6, isampler2D, offset_tx)
SAMPLER(7, usampler2D, row_mask_tx)
SAMPLER(8, isampler2D, other_offset_tx)
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2D, combined_img)
IMAGE(1, SFLOAT_16_16_16_16, write, image2DArray, result_img)
IMAGE(2, UINT_8, read_write, uimage2D, coverage_img)
IMAGE(3, SINT_16_16, write, iimage2D, offset_img)
IMAGE(4, UINT_32, read_write, uimage2D, winner_img)
IMAGE(5, SFLOAT_16_16_16_16, read_write, image2D, overlay_img)
IMAGE(6, UINT_32, write, uimage2D, extension_img)
PUSH_CONSTANT(int2, extension_origin)
PUSH_CONSTANT(int, extension_owner)
PUSH_CONSTANT(int2, overlap_origin)
PUSH_CONSTANT(int2, overlap_size)
PUSH_CONSTANT(int, radius)
PUSH_CONSTANT(int2, origin)
PUSH_CONSTANT(int2, roi_size)
PUSH_CONSTANT(int, instance_id)
PUSH_CONSTANT(int, tree_id)
PUSH_CONSTANT(int, source_layer)
COMPUTE_SOURCE("eevee_npr_local_image_comp.glsl")
GPU_SHADER_CREATE_END()
