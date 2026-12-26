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

struct HitEvalPrefix {
  [[shared]] uint partition_sums[64];
  [[push_constant]] int scene_entry_count;
  [[storage(0, read)]] uint (&hit_eval_count_buf)[];
  [[storage(1, write)]] uint (&hit_eval_offset_buf)[];
  [[storage(2, write)]] uint (&hit_eval_cursor_buf)[];
  [[storage(3, write)]] DrawCommandArray (&hit_eval_indirect_draw_buf)[];
};

[[compute, local_size(64)]]
void hit_eval_prefix([[resource_table]] HitEvalPrefix &srt,
                     [[local_invocation_index]] const uint lane)
{
  /* Each lane owns a contiguous range. Scan the range totals once, then emit draws
   * in the original entry order. All lanes participate in each shared-memory barrier. */
  uint size = uint(srt.scene_entry_count);
  uint per_lane = (size + 63u) / 64u;
  uint begin = lane * per_lane, end = min(begin + per_lane, size);
  uint sum = 0u;
  for (uint i = begin; i < end; i++) {
    sum += srt.hit_eval_count_buf[i];
  }
  srt.partition_sums[lane] = sum;
  barrier();
  for (uint stride = 1u; stride < min(size, 64u); stride <<= 1u) {
    uint previous = lane >= stride ? srt.partition_sums[lane - stride] : 0u;
    barrier();
    srt.partition_sums[lane] += previous;
    barrier();
  }
  uint prefix = srt.partition_sums[lane] - sum;
  for (uint i = begin; i < end; i++) {
    uint count = srt.hit_eval_count_buf[i];
    srt.hit_eval_offset_buf[i] = prefix;
    srt.hit_eval_cursor_buf[i] = 0u;
    DrawCommandArray command = {};
    command.vertex_len = count * 3u;
    command.instance_len = count > 0u ? 1u : 0u;
    command.vertex_first = prefix * 3u;
    srt.hit_eval_indirect_draw_buf[i] = command;
    prefix += count;
  }
}

struct ShadowTintBounds {
  [[push_constant]] int2 shadow_tint_full_extent;
  [[push_constant]] int shadow_tint_max_samples;
  [[push_constant]] int shadow_tint_ray_capacity;
  [[storage(0, read)]] const uint (&material_shadow_count)[];
  [[storage(1, write)]] int4 (&shadow_tint_bounds_buf)[];
  [[storage(2, write)]] DispatchCommand &shadow_tint_trace_dispatch;
  [[storage(3, write)]] uint (&shadow_tint_bounds_overflow)[];
};

[[compute, local_size(1)]]
void shadow_tint_bounds([[resource_table]] ShadowTintBounds &srt)
{
  const int2 begin = max(
      int2(int(srt.material_shadow_count[0]), int(srt.material_shadow_count[1])) - 1, int2(0));
  const int2 end = min(
      int2(int(srt.material_shadow_count[2]), int(srt.material_shadow_count[3])) + 2,
      srt.shadow_tint_full_extent);
  const int2 size = max(end - begin, int2(0));
  const uint max_pixels = uint(max(srt.shadow_tint_ray_capacity, 0)) /
                          max(uint(srt.shadow_tint_max_samples), 1u);
  const bool empty = (size.x <= 0 || size.y <= 0);
  const bool too_large = !empty && (uint(size.x) > max_pixels / max(uint(size.y), 1u));
  if (empty || too_large) {
    srt.shadow_tint_bounds_buf[0] = int4(0);
    srt.shadow_tint_trace_dispatch.num_groups_x = 0u;
    srt.shadow_tint_trace_dispatch.num_groups_y = 0u;
    srt.shadow_tint_trace_dispatch.num_groups_z = 0u;
    srt.shadow_tint_bounds_overflow[0] = too_large ? 1u : 0u;
    return;
  }
  srt.shadow_tint_bounds_buf[0] = int4(begin, size);
  srt.shadow_tint_trace_dispatch.num_groups_x = (uint(size.x) + 7u) / 8u;
  srt.shadow_tint_trace_dispatch.num_groups_y = (uint(size.y) + 7u) / 8u;
  srt.shadow_tint_trace_dispatch.num_groups_z = 1u;
  srt.shadow_tint_bounds_overflow[0] = 0u;
}

struct ShadowTintDispatch {
  [[push_constant]] int shadow_tint_capacity;
  [[push_constant]] int shadow_tint_tile_index;
  [[push_constant]] int2 shadow_tint_tile_extent;
  [[push_constant]] int shadow_tint_use_bounds;
  [[storage(0, read_write)]] uint (&shadow_tint_count)[];
  [[storage(1, write)]] uint (&shadow_tint_tile_overflow)[];
  [[storage(2, write)]] DispatchCommand &shadow_tint_hit_dispatch;
  [[storage(3, write)]] DispatchCommand &shadow_tint_resolve_dispatch;
  [[storage(4, read)]] const int4 (&shadow_tint_bounds_buf)[];
  [[storage(5, read)]] const uint (&shadow_tint_bounds_overflow)[];
};

[[compute, local_size(1)]]
void shadow_tint_dispatch([[resource_table]] ShadowTintDispatch &srt)
{
  uint count = srt.shadow_tint_count[0];
  const bool use_bounds = srt.shadow_tint_use_bounds != 0;
  const bool bounds_overflow = use_bounds && srt.shadow_tint_bounds_overflow[0] != 0u;
  const int2 extent = use_bounds ? srt.shadow_tint_bounds_buf[0].zw : srt.shadow_tint_tile_extent;
  const bool overflow = bounds_overflow || count > uint(srt.shadow_tint_capacity);
  srt.shadow_tint_tile_overflow[srt.shadow_tint_tile_index] = overflow ? max(count, 1u) : 0u;
  /* Large tiles are retraced. Do not expose their partial hit lists to either path
   * through the material prefix scan or to the visibility resolve. */
  count = overflow ? 0u : count;
  srt.shadow_tint_count[0] = count;
  srt.shadow_tint_hit_dispatch.num_groups_x = (count + 63u) / 64u;
  srt.shadow_tint_hit_dispatch.num_groups_y = 1u;
  srt.shadow_tint_hit_dispatch.num_groups_z = 1u;
  srt.shadow_tint_resolve_dispatch.num_groups_x =
      (count == 0u || extent.x <= 0 || extent.y <= 0) ? 0u : (uint(extent.x) + 7u) / 8u;
  srt.shadow_tint_resolve_dispatch.num_groups_y =
      extent.y <= 0 ? 0u : (uint(extent.y) + 7u) / 8u;
  srt.shadow_tint_resolve_dispatch.num_groups_z = 1u;
}

struct ShadowTintInput {
  [[push_constant]] int shadow_tint_capacity;
  [[storage(0, read)]] const uint (&shadow_tint_count)[];
  [[storage(1, read)]] const HardwareShadowTintHit (&shadow_tint_hits)[];
  [[storage(2, read)]] const HardwareShadowTintRay (&shadow_tint_rays)[];
  [[storage(3, read)]] const uint2 (&shadow_tint_entries)[];

  bool hit_entry(uint index, uint &entry) const
  {
    if (index >= min(uint(shadow_tint_capacity), shadow_tint_count[0])) {
      return false;
    }
    uint4 identity = shadow_tint_hits[index].identity;
    if (shadow_tint_rays[identity.z >> 2u].range.x == 0u) {
      return false;
    }
    entry = shadow_tint_entries[identity.x].x;
    return true;
  }
};

struct ShadowTintCount {
  [[storage(4, read_write)]] uint (&hit_eval_count_buf)[];
};

[[compute, local_size(64)]]
void shadow_tint_count([[resource_table]] const ShadowTintInput &payload,
                       [[resource_table]] ShadowTintCount &srt,
                       [[global_invocation_id]] const uint3 id)
{
  uint entry;
  if (payload.hit_entry(id.x, entry)) {
    atomicAdd(srt.hit_eval_count_buf[entry], 1u);
  }
}

struct ShadowTintCompact {
  [[storage(4, read)]] const uint (&hit_eval_offset_buf)[];
  [[storage(5, read_write)]] uint (&hit_eval_cursor_buf)[];
  [[storage(6, write)]] uint (&shadow_tint_order)[];
};

[[compute, local_size(64)]]
void shadow_tint_compact([[resource_table]] const ShadowTintInput &payload,
                         [[resource_table]] ShadowTintCompact &srt,
                         [[global_invocation_id]] const uint3 id)
{
  uint entry;
  if (payload.hit_entry(id.x, entry)) {
    uint slot = srt.hit_eval_offset_buf[entry] + atomicAdd(srt.hit_eval_cursor_buf[entry], 1u);
    srt.shadow_tint_order[slot] = id.x;
  }
}

struct ShadowTintResolve {
  [[push_constant]] int4 shadow_tint_rect;
  [[push_constant]] int shadow_tint_samples;
  [[push_constant]] int shadow_tint_layer;
  [[push_constant]] float shadow_tint_saturation;
  [[push_constant]] int shadow_tint_use_bounds;
  [[storage(0, read)]] const HardwareShadowTintHit (&shadow_tint_hits)[];
  [[storage(1, read)]] const HardwareShadowTintRay (&shadow_tint_rays)[];
  [[storage(2, read)]] const int4 (&shadow_tint_bounds_buf)[];
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2DArray shadow_tint_visibility;
  [[image(1, read_write, UNORM_8)]] image2DArray shadow_tint_overlap;
};

[[compute, local_size(8, 8)]]
void shadow_tint_resolve([[resource_table]] ShadowTintResolve &srt,
                         [[global_invocation_id]] const uint3 id)
{
  const int4 rect = (srt.shadow_tint_use_bounds != 0) ? srt.shadow_tint_bounds_buf[0] :
                                                        srt.shadow_tint_rect;
  int2 local = int2(id.xy);
  if (any(greaterThanEqual(local, rect.zw))) {
    return;
  }
  uint first_ray = uint((local.y * rect.z + local.x) * srt.shadow_tint_samples);
  float4 correction = float4(0.0f);
  int overlap_delta = 0;
  const float3 luma = float3(0.2126f, 0.7152f, 0.0722f);
  for (int i = 0; i < srt.shadow_tint_samples; i++) {
    HardwareShadowTintRay ray = srt.shadow_tint_rays[first_ray + uint(i)];
    uint next = ray.range.x;
    if (next == 0u) {
      continue;
    }
    float3 visibility = float3(1.0f);
    float3 self_shadow = float3(0.0f);
    uint events = 0u;
    while (next != 0u) {
      HardwareShadowTintHit hit = srt.shadow_tint_hits[next - 1u];
      if ((ray.range.w & 8u) != 0u) {
        events = hwrt_shadow_append(events, uint(hit.before_visibility.w));
        events = hwrt_shadow_append(events, hwrt_shadow_event(hit.transmission.xyz,
                                      (hit.identity.z & SHADOW_TINT_HIT_SELF) != 0u, hit.before_self.w != 0.0f));
      }
      self_shadow += visibility * hit.before_self.xyz;
      visibility *= hit.before_visibility.xyz;
      if ((hit.identity.z & SHADOW_TINT_HIT_SELF) != 0u) {
        self_shadow += visibility * (1.0f - hit.transmission.xyz);
      }
      visibility *= hit.transmission.xyz;
      next = hit.identity.w;
    }
    if ((ray.range.w & 8u) != 0u) {
      events = hwrt_shadow_append(events, ray.range.w & 7u);
      overlap_delta += int(events == 5u) - int(ray.range.z);
    }
    self_shadow += visibility * ray.tail_self.xyz;
    visibility *= ray.tail_visibility.xyz;
    float3 tint = mix(float3(dot(visibility, luma)), visibility, srt.shadow_tint_saturation);
    correction += (float4(tint, dot(self_shadow, luma)) - ray.fallback) / float(ray.range.y);
  }
  if (overlap_delta != 0) {
    int3 pixel = int3(local + rect.xy, srt.shadow_tint_layer);
    uint code = uint(round(imageLoadFast(srt.shadow_tint_overlap, pixel).r * 255.0f));
    int samples = srt.shadow_tint_samples;
    int hits = clamp((code == 1u ? samples : int(code & 15u)) + overlap_delta, 0, samples);
    int encoded = hits == samples ? 1 : hits == 0 ? 0 : ((samples - 1) << 4) | hits;
    imageStoreFast(srt.shadow_tint_overlap, pixel, float4(float(encoded) / 255.0f));
  }
  if (any(notEqual(correction, float4(0.0f)))) {
    int3 texel = int3(local + rect.xy, srt.shadow_tint_layer);
    float4 visibility = imageLoadFast(srt.shadow_tint_visibility, texel);
    imageStoreFast(srt.shadow_tint_visibility, texel, saturate(visibility + correction));
  }
}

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
  if (index >= srt.receiver_header[0]) {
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

struct MaterialHitIndex {
  [[storage(0, read_write)]] HardwareShadowTintHit (&material_shadow_hits)[];
  [[storage(1, read_write)]] uint (&material_shadow_heads)[];
  [[push_constant]] int3 index_range;
};

[[compute, local_size(64)]]
void material_shadow_index([[resource_table]] MaterialHitIndex &srt,
                           [[global_invocation_id]] const uint3 id)
{
  uint index = uint(srt.index_range.x) + id.x;
  if (index < uint(srt.index_range.y)) {
    uint bucket = srt.material_shadow_hits[index].identity.w & uint(srt.index_range.z);
    srt.material_shadow_hits[index].identity.w = atomicExchange(srt.material_shadow_heads[bucket], index + 1u);
  }
}

struct MaterialHitIndexIndirect {
  [[storage(0, read_write)]] HardwareShadowTintHit (&material_shadow_hits)[];
  [[storage(1, read_write)]] uint (&material_shadow_heads)[];
  [[storage(2, read_write)]] uint (&material_shadow_count)[];
};

[[compute, local_size(64)]]
void material_shadow_index_indirect([[resource_table]] MaterialHitIndexIndirect &srt,
                                    [[global_invocation_id]] const uint3 id)
{
  uint count = srt.material_shadow_count[0];
  if (id.x == 0u) {
    srt.material_shadow_count[3] = count;
  }
  if (id.x < count) {
    uint bucket = srt.material_shadow_hits[id.x].identity.w & srt.material_shadow_count[2];
    srt.material_shadow_hits[id.x].identity.w = atomicExchange(
        srt.material_shadow_heads[bucket], id.x + 1u);
  }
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

PipelineCompute eevee_ray_hit_eval_prefix(eevee::raytracing::hit_eval_prefix);
PipelineCompute eevee_ray_shadow_tint_bounds(eevee::raytracing::shadow_tint_bounds);
PipelineCompute eevee_ray_shadow_tint_dispatch(eevee::raytracing::shadow_tint_dispatch);
PipelineCompute eevee_ray_shadow_tint_count(eevee::raytracing::shadow_tint_count);
PipelineCompute eevee_ray_shadow_tint_compact(eevee::raytracing::shadow_tint_compact);
PipelineCompute eevee_ray_shadow_tint_resolve(eevee::raytracing::shadow_tint_resolve);
PipelineCompute eevee_ray_forward_receivers(eevee::raytracing::forward_receivers);
PipelineCompute eevee_ray_material_shadow_index(eevee::raytracing::material_shadow_index);
PipelineCompute eevee_ray_material_shadow_index_indirect(
    eevee::raytracing::material_shadow_index_indirect);
PipelineCompute eevee_ray_material_shadow_copy(eevee::raytracing::material_shadow_copy);
PipelineGraphic eevee_ray_receiver_mask(eevee::raytracing::receiver_mask_vert,
                                        eevee::raytracing::receiver_mask_frag);
