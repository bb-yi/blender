/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_raytrace_shared.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee {

struct PTSurfaceInterp {
  [[flat]] uint triangle;
  [[flat]] uint side;
  [[flat]] int2 origin;
  [[flat]] uint pitch;
};

struct PTSurfaceVertexResources {
  [[push_constant]] uint pt_surface_side;
  [[push_constant]] uint pt_surface_columns;
  [[push_constant]] uint pt_surface_pitch;
  [[push_constant]] float2 pt_surface_pixel_size;
};

/* Rasterize just the triangular domain. The half-pixel margin puts the last row
 * of sample centers strictly inside the hypotenuse on every backend. */
[[vertex]] void geom_pt_surface([[resource_table]] const PTSurfaceVertexResources &srt,
                                [[vertex_id]] const int vertex_id,
                                [[out]] PTSurfaceInterp &interp,
                                [[position]] float4 &out_position)
{
  const uint index = uint(vertex_id) / 3u;
  const uint corner = uint(vertex_id) % 3u;
  const uint2 cell = uint2(index % srt.pt_surface_columns, index / srt.pt_surface_columns);
  const uint width = srt.pt_surface_side * srt.pt_surface_pitch;
  const float edge = float(width) + 0.5f;
  const float2 offset = float2(corner == 1u ? edge : 0.0f, corner == 2u ? edge : 0.0f);
  interp.triangle = index;
  interp.side = srt.pt_surface_side;
  interp.origin = int2(cell * width);
  interp.pitch = srt.pt_surface_pitch;
  out_position = float4((float2(interp.origin) + offset) * srt.pt_surface_pixel_size - 1.0f,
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
