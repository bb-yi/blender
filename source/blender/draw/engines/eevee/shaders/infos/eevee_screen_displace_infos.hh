/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"
#endif

#include "gpu_shader_create_info.hh"

GPU_SHADER_CREATE_INFO(eevee_npr_margin_classify)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, usampler2D, source_tx)
SAMPLER(1, usampler2D, instance_tx)
STORAGE_BUF(0, read_write, uint, tile_flags[])
STORAGE_BUF(1, write, uint, edge_bits[])
COMPUTE_SOURCE("eevee_npr_margin_classify_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_margin_resolve)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, usampler2D, source_tx)
SAMPLER(1, usampler2D, instance_tx)
SAMPLER(2, sampler2D, depth_tx)
STORAGE_BUF(0, read, uint, tile_flags[])
STORAGE_BUF(1, read, uint, edge_bits[])
STORAGE_BUF(2, read, uint, active_tiles[])
STORAGE_BUF(3, read, uint, dispatch_args[])
STORAGE_BUF(4, read_write, uint, material_bits[])
IMAGE(0, UINT_32, write, uimage2D, winner_img)
PUSH_CONSTANT(int, tile_stride)
COMPUTE_SOURCE("eevee_npr_margin_resolve_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_npr_margin_batch)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64, 1, 1)
STORAGE_BUF(0, read, uint, material_bits[])
STORAGE_BUF(1, write, uint, material_tiles[])
STORAGE_BUF(2, read_write, uint, draw_args[])
PUSH_CONSTANT(int, tile_stride)
PUSH_CONSTANT(int, material_index)
PUSH_CONSTANT(int, tile_len)
COMPUTE_SOURCE("eevee_npr_margin_batch_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_screen_displace_classify)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, sampler2D, displacement_tx)
SAMPLER(1, usampler2D, instance_tx)
STORAGE_BUF(0, read_write, uint, tile_flags[])
STORAGE_BUF(1, write, uint, edge_bits[])
COMPUTE_SOURCE("eevee_screen_displace_classify_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_screen_displace_compact)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8, 1)
PUSH_CONSTANT(int2, tile_count)
STORAGE_BUF(0, read, uint, tile_flags[])
STORAGE_BUF(1, write, uint, active_tiles[])
STORAGE_BUF(2, read_write, uint, dispatch_args[])
COMPUTE_SOURCE("eevee_screen_displace_compact_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_screen_displace_resolve)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, sampler2D, displacement_tx)
SAMPLER(1, usampler2D, instance_tx)
SAMPLER(2, sampler2D, color_tx)
SAMPLER(3, sampler2D, depth_tx)
STORAGE_BUF(0, read, uint, tile_flags[])
STORAGE_BUF(1, read, uint, edge_bits[])
STORAGE_BUF(2, read, uint, active_tiles[])
STORAGE_BUF(3, read, uint, dispatch_args[])
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, combined_img)
COMPUTE_SOURCE("eevee_screen_displace_resolve_comp.glsl")
GPU_SHADER_CREATE_END()
