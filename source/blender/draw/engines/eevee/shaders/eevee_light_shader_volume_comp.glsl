/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Evaluate an Eevee light data-block node tree at volume froxel positions.
 */

#include "infos/eevee_light_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_light_shader_volume)

#include "draw_view_lib.glsl"
#include "eevee_attributes_world_lib.bsl.hh"
#include "eevee_light_lib.glsl"
#include "eevee_light_shader_common_lib.glsl"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_volume_lib.glsl"
#include "gpu_shader_codegen_lib.glsl"

/* Prototypes are not needed with the MSL wrapper class, where they are redeclarations. */
#ifndef GPU_METAL
float4 nodetree_light_shader(KernelGlobals kg, ShadingData &sd);
#endif

void main()
{
  int3 local_coord = int3(gl_GlobalInvocationID);
  int3 froxel = volume_batch_offset + local_coord;
  if (any(greaterThanEqual(local_coord, volume_batch_size)) ||
      any(greaterThanEqual(froxel, uniform_buf.volumes.tex_size))) {
    return;
  }

  [[resource_table]] KernelGlobals &kg = resource_table_get(KernelGlobals);
  ShadingData sd;
  light_shader_globals_init(sd);

  float offset = eevee_sampling_rng_1D_get(SAMPLING_VOLUME_W);
  float jitter = volume_froxel_jitter(froxel.xy, offset);
  float3 uvw = (float3(froxel) + float3(0.5f, 0.5f, 0.5f - jitter)) /
               float3(uniform_buf.volumes.tex_size);
  [[resource_table]] const eevee::Uniform &uni = resource_table_get(eevee::Uniform);
  float3 vP = volume_jitter_to_view(uni, drw_view(), uvw);
  float3 P = drw_point_view_to_world(vP);
  int3 texel = volume_light_shader_texel(
      light_index, local_coord, volume_batch_size, imageSize(out_light_shader_img));
  LightData light = light_buf[light_index];
  if (!volume_light_shader_influence(light, P)) {
    imageStoreFast(out_light_shader_img, texel, float4(0.0f));
    return;
  }

  sd.P = P;
  sd.N = sd.Ni = drw_world_incident_vector(P);
  sd.Ng = sd.N;
  sd.ray_length = distance(P, drw_view_position());

  attrib_load(WorldPoint{float3(0.0f)});

  imageStoreFast(out_light_shader_img,
                 texel,
                 light_shader_result_clamp(nodetree_light_shader(kg, sd)));
}
