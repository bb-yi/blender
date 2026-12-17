/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "infos/eevee_geom_infos.hh"

SHADER_LIBRARY_CREATE_INFO(eevee_geom_mesh_fetch_data)

#include "gpu_shader_attribute_fetch_lib.glsl"
#include "gpu_shader_index_load_lib.glsl"

uint3 mesh_triangle_indices(uint triangle)
{
  uint start = triangle * 3u;
  return uint3(gpu_index_load(start), gpu_index_load(start + 1u), gpu_index_load(start + 2u));
}

float3 mesh_position_load(uint vertex_index)
{
  return gpu_attr_fetch_float4(vbo_pos, gpu_attr_17, gpu_attr_17_meta, vertex_index).xyz;
}
