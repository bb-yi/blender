/* SPDX-FileCopyrightText: 2022-2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"

[[node]]
void node_bsdf_hair(float4 color,
                    float /*offset*/,
                    float /*roughness_u*/,
                    float /*roughness_v*/,
                    float3 /*T*/,
                    float weight,
                    KernelGlobals &kg,
                    ShadingData &sd,
                    Closure &result)
{
  color = max(color, float4(0.0f));

#if 0
  /* NOTE(fclem): This is the way it should be. But we don't have proper implementation of the hair
   * closure yet. For now fall back to a simpler diffuse surface so that we have at least a color
   * feedback. */
  ClosureHair hair_data;
  hair_data.color = color.rgb * weight;
  hair_data.offset = offset;
  hair_data.roughness = float2(roughness_u, roughness_v);
  hair_data.T = T;
#else
  ClosureDiffuse hair_data;
  hair_data.color = color.rgb * weight;
  hair_data.N = sd.N;
#endif
  result = closure_eval(kg, sd, hair_data);
}

[[node]]
void node_bsdf_hair_principled(float4 color,
                               float /*melanin*/,
                               float /*melanin_redness*/,
                               float4 /*tint*/,
                               float3 /*absorption_coefficient*/,
                               float /*aspect_ratio*/,
                               float roughness,
                               float radial_roughness,
                               float /*coat*/,
                               float ior,
                               float offset,
                               float /*random_color*/,
                               float /*random_roughness*/,
                               float /*random*/,
                               float weight,
                               float /*R*/,
                               float /*TT*/,
                               float /*TRT*/,
                               float chiang_reflectance,
                               KernelGlobals &kg,
                               ShadingData &sd,
                               Closure &result)
{
  if (chiang_reflectance != 0.0f && sd.is_strand) {
    ClosureHair hair;
    hair.color = color.rgb * weight;
    hair.offset = offset;
    hair.roughness = float2(roughness, radial_roughness);
    hair.T = sd.curve_T;
    hair.ior = ior;
    result = closure_eval(kg, sd, hair);
    return;
  }
  ClosureDiffuse hair_data;
  hair_data.color = color.rgb * weight;
  hair_data.N = sd.N;
  result = closure_eval(kg, sd, hair_data);
}
