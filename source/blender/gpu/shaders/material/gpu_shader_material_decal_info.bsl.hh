/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

[[node]]
void node_decal_info([[resource_table]] KernelGlobals &kg,
                     ShadingData &sd,
                     float4 mesh_uv,
                     float3 mesh_generated,
                     float4 mesh_tangent,
                     float3 &uv,
                     float3 &generated,
                     float3 &position,
                     float3 &surface_normal,
                     float3 &tangent,
                     float3 &bitangent,
                     float3 &direction,
                     float &facing,
                     float &edge_distance,
                     float &depth,
                     float &screen_size,
                     float &random,
                     float &surface_edge_distance,
                     float4 &scene_color)
{
  position = sd.P;
  surface_normal = sd.N;
  random = kg.object_infos_get(sd).random;
#ifdef MAT_DECAL
  generated = sd.decal_uvw;
  uv = float3(generated.xy, 0.0f);
  tangent = sd.decal_tangent.xyz;
  bitangent = cross(surface_normal, tangent) * sd.decal_tangent.w;
  direction = sd.decal_direction;
  facing = abs(dot(surface_normal, -direction));
  edge_distance = 1.0f - 2.0f * max(abs(generated.x - 0.5f), abs(generated.y - 0.5f));
  depth = 1.0f - generated.z;
  screen_size = sd.decal_screen_size;
  surface_edge_distance = sd.decal_surface_edge_distance;
  scene_color = float4(sd.decal_scene_color, 1.0f);
#elif defined(MAT_MESH_DECAL)
  generated = mesh_generated;
  uv = mesh_uv.xyz;
  position = sd.decal_receiver_P;
  surface_normal = sd.decal_receiver_N;
  tangent = mesh_tangent.xyz;
#  ifdef MAT_ORTHO_DECAL
  direction = sd.decal_direction;
  facing = abs(dot(surface_normal, direction));
  depth = sd.decal_projected_depth;
  tangent = safe_normalize(tangent - surface_normal * dot(surface_normal, tangent));
#  else
  direction = -sd.N;
  facing = dot(surface_normal, sd.N);
  depth = 0.0f;
#  endif
  float sign = (kg.object_infos_get(sd).flag & OBJECT_NEGATIVE_SCALE) != 0 ? -1.0f : 1.0f;
  bitangent = cross(sd.N, tangent) * mesh_tangent.w * sign;
  edge_distance = 1.0f - 2.0f * max(abs(uv.x - 0.5f), abs(uv.y - 0.5f));
  screen_size = 0.0f;
  surface_edge_distance = 0.0f;
  scene_color = float4(sd.decal_scene_color, 1.0f);
#else
  generated = float3(0.0f);
  uv = float3(0.0f);
  tangent = float3(0.0f);
  bitangent = float3(0.0f);
  direction = float3(0.0f);
  facing = 0.0f;
  edge_distance = 0.0f;
  depth = 0.0f;
  screen_size = 0.0f;
  surface_edge_distance = 0.0f;
  scene_color = float4(0.0f, 0.0f, 0.0f, 1.0f);
#endif
}
