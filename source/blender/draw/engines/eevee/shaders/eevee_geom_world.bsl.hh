/* SPDX-FileCopyrightText: 2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Custom full-screen triangle with placeholders varyings.
 */

#pragma once

#include "draw_model.bsl.hh"
#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "eevee_uniform.bsl.hh"
#include "eevee_velocity.bsl.hh"

namespace eevee {

[[vertex]] [[clip_control]] void geom_world([[resource_table]] const Uniform & /*uni*/,
                                            [[resource_table]] const PipelineConstants &pipe,
                                            [[resource_table]] const draw::View &views,
                                            [[resource_table]] const draw::Model & /*models*/,
                                            [[out]] VertOutCommon &interp,
                                            [[out, condition(use_velocity)]] VertOutVelocity &motion,
                                            [[vertex_id]] const int vert_id,
                                            [[position]] float4 &out_position)
{
  /* (W)Intel drivers require all varying iface to be written to inside the Vertex shader. */
  init_interface(interp, 0u);
  if (pipe.use_velocity) [[static_branch]] {
    motion.prev = float3(0.0f);
    motion.next = float3(0.0f);
  }

  /* Full-screen triangle. */
  int v = vert_id % 3;
  float x = float((v & 1) << 2) - 1.0f;
  float y = float((v & 2) << 1) - 1.0f;
  out_position = float4(x, y, 1.0f, 1.0f);

  const ViewMatrices view = views.get(0);
#if defined(MAT_GBUFFER_WORLD_SURFACE) || defined(MAT_GBUFFER_WORLD_SKY)
  /* Geometry and camera nodes use a common camera-domain sample. Finite World position is
   * reconstructed from Depth after coverage has been evaluated in this domain. */
  const float3 view_position = view.point_ndc_to_view(float3(x, y, 0.0f));
  interp.P = view_position;
#  ifdef MAT_GBUFFER_WORLD_SURFACE
  /* The fragment shader writes the real depth. Rasterize inside the depth clipping bounds. */
  out_position.z = 0.0f;
#  endif
#else
  /* Pass view position to keep accuracy. */
  interp.P = view.point_ndc_to_view(out_position.xyz);
  interp.N = float3(1.0f);
#endif

  out_position = reverse_z::transform(out_position);
}

struct NPRGraphVertexResources {
  [[storage(NPR_TILES_BUF_SLOT, read)]] const uint (&npr_tiles)[];
  [[push_constant]] int2 npr_target_size;
  [[push_constant]] int npr_resource_id;
};

/* A separate entry keeps the indirect triangle count and its rasterization domain together. */
[[vertex]] [[clip_control]] void geom_npr_tiles([[resource_table]] const NPRGraphVertexResources &srt,
                                                [[resource_table]] const draw::View &views,
                                                [[vertex_id]] const int vert_id,
                                                [[out]] VertOutCommon &interp,
                                                [[position]] float4 &out_position)
{
  init_interface(interp, uint(srt.npr_resource_id));
  uint tile = srt.npr_tiles[vert_id / 6];
  int2 origin = int2(int(tile & 65535u), int(tile >> 16u)) * 16;
  int corner_id = vert_id % 6;
  int2 corner = int2(int(corner_id == 1 || corner_id == 2 || corner_id == 4),
                     int(corner_id == 2 || corner_id == 4 || corner_id == 5));
  float2 ndc = 2.0f * float2(origin + corner * 16) / float2(srt.npr_target_size) - 1.0f;
  out_position = float4(ndc, 1.0f, 1.0f);
  interp.P = views.get(0).point_ndc_to_view(out_position.xyz);
  interp.N = float3(1.0f);
  out_position = reverse_z::transform(out_position);
}

}  // namespace eevee
