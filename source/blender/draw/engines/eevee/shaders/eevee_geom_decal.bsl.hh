/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_model.bsl.hh"
#include "draw_view.bsl.hh"

namespace eevee {

struct DecalProjection {
  [[push_constant]] float3 decal_size;
  [[push_constant]] float decal_max_distance;
  [[push_constant]] float4 decal_influence;
  [[push_constant]] float2 decal_opacity;
  [[push_constant]] int decal_modes;
  [[push_constant]] int decal_channels;
};

struct DecalInterp {
  [[flat]] float screen_size;
  [[flat]] uint resource_id_raw;
};

[[vertex]] void geom_decal([[resource_table]] const DecalProjection &decal,
                           [[resource_table]] const draw::View &views,
                           [[resource_table]] const draw::Model &models,
                           [[resource_table]] const draw::Resource &resources,
                           [[instance_index]] const int instance_index,
                           [[vertex_id]] const int vertex_id,
                           [[out]] DecalInterp &interp,
                           [[position]] float4 &out_position)
{
  draw::ID id = resources.get(instance_index);
  /* The draw supplies the first resource of a contiguous, already sorted run. */
  id.raw_id += uint(vertex_id / 6);
  interp.resource_id_raw = id.raw_id;
  ObjectMatrices object = models.get(id.resource_id<1>());
  ViewMatrices view = views.get(0);
  float2 lo = float2(1e20f);
  float2 hi = float2(-1e20f);
  int behind = 0;
  for (int i = 0; i < 8; i++) {
    float3 corner = float3((i & 1) != 0 ? 0.5f : -0.5f,
                           (i & 2) != 0 ? 0.5f : -0.5f,
                           (i & 4) != 0 ? 0.5f : -0.5f);
    float3 world = object.point_object_to_world(corner * decal.decal_size);
    float4 clip = view.point_world_to_homogenous(world);
    if (clip.w <= 0.0f) {
      behind++;
      continue;
    }
    lo = min(lo, clip.xy / clip.w);
    hi = max(hi, clip.xy / clip.w);
  }
  /* A volume crossing the eye plane has unbounded projected edges. */
  if (behind > 0) {
    lo = float2(-1.0f);
    hi = float2(behind == 8 ? -1.0f : 1.0f);
  }
  interp.screen_size = 0.5f * max(hi.x - lo.x, hi.y - lo.y);
  lo = clamp(lo, float2(-1.0f), float2(1.0f));
  hi = clamp(hi, float2(-1.0f), float2(1.0f));
  int vertex = vertex_id % 6;
  float2 point = float2(vertex == 0 || vertex == 2 || vertex == 3 ? lo.x : hi.x,
                        vertex == 0 || vertex == 1 || vertex == 4 ? lo.y : hi.y);
  out_position = float4(point, 0.0f, 1.0f);
}

}  // namespace eevee
