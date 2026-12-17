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
  [[push_constant]] int decal_link_stride;
};

struct DecalInterp {
  [[flat]] float screen_size;
  [[flat]] uint resource_id_raw;
};

struct OrthoDecalProjection {
  [[push_constant]] int decal_axis;
  /* Forward depth, backward depth and cosine of the angle at which fading starts. */
  [[push_constant]] float3 decal_limits;

  float3 direction() const
  {
    float3 axis = float3(0.0f);
    axis[decal_axis % 3] = decal_axis < 3 ? 1.0f : -1.0f;
    return axis;
  }

  float2 plane(float3 point) const
  {
    int axis = decal_axis % 3;
    return axis == 0 ? point.yz : (axis == 1 ? point.zx : point.xy);
  }
};

struct OrthoDecalInterp {
  [[flat]] uint resource_id_raw;
  [[flat]] uint3 indices;
  [[flat]] float3 p0;
  [[flat]] float3 p1;
  [[flat]] float3 p2;
};

struct DecalBounds {
  float2 lo;
  float2 hi;
  int behind;

  void add(float4 clip)
  {
    if (clip.w <= 0.0f) {
      behind++;
      return;
    }
    lo = min(lo, clip.xy / clip.w);
    hi = max(hi, clip.xy / clip.w);
  }

  void finish(int corners)
  {
    /* A volume crossing the eye plane has unbounded projected edges. */
    if (behind > 0) {
      lo = float2(-1.0f);
      hi = float2(behind == corners ? -1.0f : 1.0f);
    }
  }

  float4 vertex(int vertex_id) const
  {
    int v = vertex_id % 6;
    float2 point = float2(v == 0 || v == 2 || v == 3 ? lo.x : hi.x,
                          v == 0 || v == 1 || v == 4 ? lo.y : hi.y);
    return float4(clamp(point, float2(-1.0f), float2(1.0f)), 0.0f, 1.0f);
  }
};

[[vertex]] void geom_decal([[resource_table]] const DecalProjection &decal,
                           [[resource_table]] const draw::View &views,
                           [[resource_table]] const draw::Model &models,
                           [[resource_table]] const draw::Resource &resources,
                           [[vertex_id]] const int vertex_id,
                           [[out]] DecalInterp &interp,
                           [[position]] float4 &out_position)
{
  draw::ID id = resources.get(vertex_id / 6);
  interp.resource_id_raw = id.raw_id;
  ObjectMatrices object = models.get(id.resource_id<1>());
  ViewMatrices view = views.get(0);
  DecalBounds bounds{float2(1e20f), float2(-1e20f), 0};
  for (int i = 0; i < 8; i++) {
    float3 corner = float3((i & 1) != 0 ? 0.5f : -0.5f,
                           (i & 2) != 0 ? 0.5f : -0.5f,
                           (i & 4) != 0 ? 0.5f : -0.5f);
    float3 world = object.point_object_to_world(corner * decal.decal_size);
    bounds.add(view.point_world_to_homogenous(world));
  }
  bounds.finish(8);
  interp.screen_size = 0.5f * max(bounds.hi.x - bounds.lo.x, bounds.hi.y - bounds.lo.y);
  out_position = bounds.vertex(vertex_id);
}

}  // namespace eevee
