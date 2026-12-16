/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_attributes_world_lib.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"

float4 margin_evaluate(KernelGlobals &kg, ShadingData &sd);

namespace eevee {

struct MarginTiles {
  [[storage(0, read)]] const uint (&material_tiles)[];
  [[push_constant]] int2 margin_extent;
};

struct MarginPass {
  [[legacy_info]] ShaderCreateInfo eevee_npr_margin;
};

struct MarginOutput {
  [[frag_color(0), index(0)]] float4 radiance;
  [[frag_color(0), index(1)]] float4 transmittance;
};

[[vertex]] [[clip_control]]
void margin_vert([[resource_table]] const MarginTiles &tiles,
                 [[vertex_id]] const int vert_id,
                 [[position]] float4 &out_position)
{
  int index = int(tiles.material_tiles[vert_id / 6]);
  int columns = (tiles.margin_extent.x + 15) / 16;
  int2 tile = int2(index % columns, index / columns);
  int v = vert_id % 6;
  int2 corner = int2((v == 1 || v == 4 || v == 5) ? 1 : 0,
                     (v == 2 || v == 3 || v == 5) ? 1 : 0);
  float2 uv = float2((tile + corner) * 16) / float2(tiles.margin_extent);
  out_position = float4(uv * 2.0f - 1.0f, 0.5f, 1.0f);
}

[[fragment]]
void margin_frag([[resource_table]] KernelGlobals &kg,
                 [[resource_table]] MarginPass & /*pass*/,
                 [[frag_coord]] const float4 frag_co,
                 [[out]] MarginOutput &frag_out)
{
  ShadingData sd = {};
  sd.frag_co = frag_co;
  float4 color = margin_evaluate(kg, sd);
  frag_out.radiance = float4(color.rgb * color.a, 0.0f);
  frag_out.transmittance = float4(1.0f - color.a);
}

}  // namespace eevee
