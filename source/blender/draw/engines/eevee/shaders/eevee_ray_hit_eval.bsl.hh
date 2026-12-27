/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_command_shared.hh"
#include "gpu_shader_fullscreen.bsl.hh"
#include "gpu_shader_hwrt_light_sample.bsl.hh"
#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_uniform.bsl.hh"
#include "gpu_shader_codegen_lib.glsl"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::raytracing {

struct ForwardReceivers {
  [[storage(0, read)]] const uint (&receiver_words)[];
  [[storage(1, read)]] const uint (&receiver_header)[];
  [[image(0, write, SFLOAT_32_32_32_32)]] image2D receiver_position;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D receiver_normal;
  [[image(2, write, UINT_32_32_32_32)]] uimage2D receiver_identity;
};

[[compute, local_size(8, 8)]]
void forward_receivers([[resource_table]] ForwardReceivers &srt,
                       [[global_invocation_id]] const uint3 global_id)
{
  int2 pixel = int2(global_id.xy);
  if (!in_image_range(pixel, srt.receiver_position)) {
    return;
  }
  uint index = global_id.y * uint(imageSize(srt.receiver_position).x) + global_id.x;
  uint count = min(srt.receiver_header[0] & 0x3FFFFFFFu, srt.receiver_header[3]);
  if (index >= count) {
    imageStoreFast(srt.receiver_normal, pixel, float4(0.0f));
    return;
  }
  uint base = srt.receiver_header[2] + index * 9u;
  float3 position, normal;
  for (uint axis = 0u; axis < 3u; axis++) {
    position[axis] = uintBitsToFloat(srt.receiver_words[base + 2u + axis]);
    normal[axis] = uintBitsToFloat(srt.receiver_words[base + 5u + axis]);
  }
  imageStoreFast(srt.receiver_position, pixel, float4(position, 1.0f));
  imageStoreFast(srt.receiver_normal, pixel, float4(normal, 0.0f));
  imageStoreFast(srt.receiver_identity, pixel, uint4(srt.receiver_words[base + 1u], 0xffffffffu,
                                                    unpackUvec2x16(srt.receiver_words[base + 8u])));
}

struct MaterialHitCountCopy {
  [[storage(0, read)]] const uint (&src_count)[];
  [[storage(1, write)]] uint (&dst_count)[];
};

[[compute, local_size(1)]]
void material_shadow_copy([[resource_table]] MaterialHitCountCopy &srt,
                          [[global_invocation_id]] const uint3 id)
{
  srt.dst_count[0] = srt.src_count[0];
  srt.dst_count[1] = srt.src_count[1];
  srt.dst_count[2] = srt.src_count[2];
  srt.dst_count[3] = srt.src_count[3];
}

[[vertex]]
void receiver_mask_vert([[vertex_id]] const int vert_id,
                        [[position]] float4 &out_position)
{
  float2 uv;
  fullscreen_vertex(vert_id, out_position, uv);
  out_position = reverse_z::transform(out_position);
}

struct ReceiverMask {
  [[image(0, write, UNORM_8)]] image2D receiver_mask_img;
};

[[fragment, early_fragment_tests]]
void receiver_mask_frag([[resource_table]] ReceiverMask &srt,
                        [[frag_coord]] const float4 frag_co)
{
  imageStoreFast(srt.receiver_mask_img, int2(frag_co.xy), float4(1.0f, 0.0f, 0.0f, 0.0f));
}

}  // namespace eevee::raytracing

PipelineCompute eevee_ray_forward_receivers(eevee::raytracing::forward_receivers);
PipelineCompute eevee_ray_material_shadow_copy(eevee::raytracing::material_shadow_copy);
PipelineGraphic eevee_ray_receiver_mask(eevee::raytracing::receiver_mask_vert,
                                        eevee::raytracing::receiver_mask_frag);
