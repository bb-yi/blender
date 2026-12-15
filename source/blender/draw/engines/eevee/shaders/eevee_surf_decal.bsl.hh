/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_geom_decal.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"

namespace eevee {

struct DecalSurface {
  [[sampler(RAYCAST_DEPTH_TEX_SLOT)]] sampler2D decal_depth_tx;
  [[sampler(PREPASS_NORMAL_TEX_SLOT)]] sampler2D decal_surface_tx;
};

struct DecalOut {
  [[frag_color(0)]] float4 color;
  [[frag_color(1)]] float4 roughness;
  [[frag_color(2)]] float4 metallic;
  [[frag_color(3)]] float4 specular;
  [[frag_color(4)]] float4 normal;
};

[[fragment]] void surf_decal([[resource_table]] KernelGlobals &kg,
                             [[resource_table]] const DecalProjection &decal,
                             [[resource_table]] const DecalSurface &surface,
                             [[in]] const DecalInterp &interp,
                             [[frag_coord]] const float4 frag_co,
                             [[out]] DecalOut &frag_out)
{
  int2 texel = int2(frag_co.xy);
  float depth = reverse_z::read(texelFetch(surface.decal_depth_tx, texel, 0).r);
  float2 uv = frag_co.xy / float2(textureSize(surface.decal_depth_tx, 0));
  float3 P = kg.view.get(0).point_screen_to_world(float3(uv, depth));
  draw::ID id{interp.resource_id_raw};
  ObjectMatrices object = kg.model.get(id.resource_id<1>());
  float3 q = object.point_world_to_object(P) / decal.decal_size;
  float3 N = normalize(texelFetch(surface.decal_surface_tx, texel, 0).xyz * 2.0f - 1.0f);
  float facing = dot(N, normalize(object.model[2].xyz));
  if (depth >= 1.0f || any(greaterThan(abs(q), float3(0.5f))) || facing <= 0.0f) {
    gpu_discard_fragment();
    return;
  }
  float3 U = object.model[0].xyz;
  float3 T = normalize(U - dot(U, N) * N);
  float hand = dot(cross(N, T), object.model[1].xyz) < 0.0f ? -1.0f : 1.0f;
  ShadingData sd = {};
  sd.frag_co = frag_co;
  sd.resource_id_raw = interp.resource_id_raw;
  sd.front_facing = true;
  sd.P = P;
  sd.N = N;
  sd.Ni = N;
  sd.Ng = N;
  attrib_load(DecalPoint{q + 0.5f, float4(T, hand)});
  nodetree_surface(kg, sd, 0.0f);
  float4 fade = decal.decal_fade;
  float a = sd.decal_color.a * fade.x;
  if (fade.y > 0.0f) {
    float edge = max(abs(q.x), max(abs(q.y), abs(q.z)));
    a *= smoothstep(0.0f, fade.y, 1.0f - 2.0f * edge);
  }
  if (fade.z > 0.0f) {
    a *= smoothstep(0.0f, fade.z, facing);
  }
  if (fade.w > 0.0f) {
    a *= smoothstep(0.0f, fade.w, interp.screen_size);
  }
  int channels = decal.decal_channels;
  frag_out.color = float4(sd.decal_color.rgb, 1.0f) * ((channels & 1) != 0 ? a : 0.0f);
  frag_out.roughness = float4(sd.decal_parameters.x, 0, 0, 1) * ((channels & 2) != 0 ? a : 0.0f);
  frag_out.metallic = float4(sd.decal_parameters.y, 0, 0, 1) * ((channels & 4) != 0 ? a : 0.0f);
  frag_out.specular = float4(sd.decal_parameters.z, 0, 0, 1) * ((channels & 16) != 0 ? a : 0.0f);
  frag_out.normal = float4(sd.decal_normal - N, 1.0f) * ((channels & 8) != 0 ? a : 0.0f);
}

}  // namespace eevee
