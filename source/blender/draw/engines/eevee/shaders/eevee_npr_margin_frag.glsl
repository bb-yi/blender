/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_surf_deferred_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_npr_margin)

#include "draw_view_lib.glsl"
#include "eevee_attributes_world_lib.bsl.hh"
#include "eevee_nodetree_lib.bsl.hh"
#include "eevee_sampling_lib.glsl"
#include "eevee_surf_lib.glsl"

#define TEXTURE_HANDLE_EVAL_DEFINED

int2 npr_image_extent()
{
  return textureSize(radiance_tx, 0);
}

void npr_input_impl(out TextureHandle combined, out TextureHandle diffuse,
                    out TextureHandle diffuse_direct, out TextureHandle diffuse_indirect,
                    out TextureHandle specular, out TextureHandle specular_direct,
                    out TextureHandle specular_indirect, out TextureHandle emission,
                    out TextureHandle position, out TextureHandle normal)
{
  combined = TextureHandle_new(TEX_HANDLE_COMBINED_COLOR, 0);
  diffuse = diffuse_direct = diffuse_indirect = TEXTURE_HANDLE_DEFAULT;
  specular = specular_direct = specular_indirect = TEXTURE_HANDLE_DEFAULT;
  emission = position = normal = TEXTURE_HANDLE_DEFAULT;
}

bool TextureHandle_is_scene_depth(TextureHandle tex)
{
  return false;
}

/* Filter premultiplied scene radiance first. The exterior graph works in straight RGBA,
 * including Set Alpha, and the blend stage premultiplies exactly once. */
float4 margin_rgba(float4 raw)
{
  float alpha = saturate(1.0f - raw.a);
  return alpha > 0.0f ? float4(raw.rgb / alpha, alpha) : float4(0.0f);
}

bool npr_sample_linear(TextureHandle image, float2 uv, out float4 color)
{
  color = image.type == TEX_HANDLE_COMBINED_COLOR ? margin_rgba(textureLod(radiance_tx, uv, 0.0f)) :
                                                  float4(0.0f);
  return true;
}

float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex,
                          float2 offset, bool texel_offset)
{
  int2 p = clamp(int2(sd.frag_co.xy) + int2(offset), int2(0), npr_image_extent() - 1);
  return tex.type == TEX_HANDLE_COMBINED_COLOR ? margin_rgba(texelFetch(radiance_tx, p, 0)) :
                                               float4(0.0f);
}

float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex)
{
  return TextureHandle_eval(kg, sd, tex, float2(0.0f), true);
}

float4 TextureHandle_eval_uv(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 uv)
{
  int2 extent = npr_image_extent();
  int2 p = clamp(int2(saturate(uv) * float2(extent)), int2(0), extent - 1);
  return tex.type == TEX_HANDLE_COMBINED_COLOR ? margin_rgba(texelFetch(radiance_tx, p, 0)) :
                                               float4(0.0f);
}

float4 margin_evaluate(KernelGlobals kg, ShadingData &sd)
{
  int2 p = int2(sd.frag_co.xy);
  uint winner = texelFetch(margin_winner_tx, p, 0).x;
  if (winner == 0u) {
    gpu_discard_fragment();
    return float4(0.0f);
  }
  int width = npr_image_extent().x;
  int offset = int(winner - 1u);
  int2 seed = int2(offset % width, offset / width);
  if ((texelFetch(margin_source_tx, seed, 0).x >> 6u) != uint(margin_index)) {
    gpu_discard_fragment();
    return float4(0.0f);
  }
  g_exterior_distance = length(float2(p - seed));
  return nodetree_npr(kg, sd);
}
