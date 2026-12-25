/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"
#endif

#include "gpu_shader_create_info.hh"

GPU_SHADER_CREATE_INFO(eevee_screen_displace_scatter)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, sampler2D, displacement_tx)
SAMPLER(1, usampler2D, instance_tx)
SAMPLER(2, sampler2D, depth_tx)
IMAGE(0, UINT_32, read_write, uimage2D, warped_img)
COMPUTE_SOURCE("eevee_screen_displace_scatter_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_screen_displace_resolve)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16, 1)
SAMPLER(0, sampler2D, displacement_tx)
SAMPLER(1, usampler2D, instance_tx)
SAMPLER(2, sampler2D, color_tx)
SAMPLER(3, sampler2D, depth_tx)
IMAGE(0, UINT_32, read, uimage2D, warped_img)
IMAGE(1, SFLOAT_16_16_16_16, write, image2D, combined_img)
COMPUTE_SOURCE("eevee_screen_displace_resolve_comp.glsl")
GPU_SHADER_CREATE_END()
