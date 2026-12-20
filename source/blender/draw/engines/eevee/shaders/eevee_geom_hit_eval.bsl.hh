/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_raytrace_shared.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee {

struct HitEvalInterp {
  [[flat]] uint packed_texel;
  [[flat]] uint resource_id_raw;
  [[flat]] int front_facing;
  [[flat]] float3 view_origin;
};

struct HitEvalVertexResources {
  [[storage(12, read)]] const HardwareHitEvalRecord (&hit_eval_list_buf)[];
  [[sampler(4)]] sampler2D ray_data_tx;
};

[[vertex]] void geom_hit_mesh([[resource_table]] const HitEvalVertexResources &srt,
                              [[vertex_id]] const int vertex_id,
                              [[out]] HitEvalInterp &hit_interp,
                              [[position]] float4 &out_position)
{
  const HardwareHitEvalRecord record = srt.hit_eval_list_buf[uint(vertex_id) / 3u];
  const bool front_facing = (record.flags & HIT_EVAL_FLAG_FRONT_FACING) != 0u;
  uint corner = uint(vertex_id) % 3u;
  if (!front_facing && corner != 0u) {
    corner = 3u - corner;
  }
  hit_interp.packed_texel = record.packed_texel;
  hit_interp.resource_id_raw = record.resource_id_raw;
  hit_interp.front_facing = front_facing ? 1 : 0;
  hit_interp.view_origin = record.view_origin;

  const float2 texel = float2(unpackUvec2x16(record.packed_texel));
  const float2 extent = float2(textureSize(srt.ray_data_tx, 0));
  const float2 corner_offset = float2(corner == 1u ? 2.0f : 0.0f, corner == 2u ? 2.0f : 0.0f);
  out_position = float4((texel + corner_offset) * (2.0f / extent) - 1.0f, 0.0f, 1.0f);
}

struct PTSurfaceInterp {
  [[flat]] uint triangle;
  [[flat]] uint side;
};

struct PTSurfaceVertexResources {
  [[push_constant]] uint pt_surface_side;
  [[push_constant]] uint pt_surface_columns;
  [[push_constant]] float2 pt_surface_pixel_size;
};

/* Two triangles cover a tile in barycentric space. No mesh UV unwrap is required. */
[[vertex]] void geom_pt_surface([[resource_table]] const PTSurfaceVertexResources &srt,
                                [[vertex_id]] const int vertex_id,
                                [[out]] PTSurfaceInterp &interp,
                                [[position]] float4 &out_position)
{
  const uint index = uint(vertex_id) / 6u;
  const uint corner = uint(vertex_id) % 6u;
  const uint2 cell = uint2(index % srt.pt_surface_columns, index / srt.pt_surface_columns);
  const uint2 offset = uint2(corner == 1u || corner == 3u || corner == 4u ? 1u : 0u,
                             corner == 2u || corner == 4u || corner == 5u ? 1u : 0u);
  interp.triangle = index;
  interp.side = srt.pt_surface_side;
  out_position = float4(float2((cell + offset) * interp.side) * srt.pt_surface_pixel_size - 1.0f,
                        0.0f, 1.0f);
}

struct ShadowTintInterp {
  [[flat]] uint hit_index;
  [[smooth]] float2 footprint;
};

struct ShadowTintVertexResources {
  [[storage(12, read)]] const uint (&shadow_tint_order)[];
  [[push_constant]] int2 shadow_tint_grid;
  [[push_constant]] bool shadow_tint_direct_order;
};

[[vertex]] void geom_shadow_tint([[resource_table]] const ShadowTintVertexResources &srt,
                                 [[vertex_id]] const int vertex_id,
                                 [[out]] ShadowTintInterp &interp,
                                 [[position]] float4 &out_position)
{
  uint index = uint(vertex_id) / 3u;
  uint corner = uint(vertex_id) % 3u;
  interp.hit_index = srt.shadow_tint_direct_order ? index : srt.shadow_tint_order[index];
  const uint2 grid = uint2(srt.shadow_tint_grid);
  float2 texel = float2(index % grid.x, (index / grid.x) % grid.y);
  /* The proxy covers one pixel center, even where the grid is reused for later records. */
  const float2 corner_offset = float2(corner == 1u ? 1.5f : 0.0f, corner == 2u ? 1.5f : 0.0f);
  interp.footprint = corner_offset - 0.5f;
  out_position = float4((texel + corner_offset) * (2.0f / float2(grid)) - 1.0f, 0.0f, 1.0f);
}

}  // namespace eevee
