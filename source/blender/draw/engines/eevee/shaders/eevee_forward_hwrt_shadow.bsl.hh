/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_light_lib.bsl.hh"
#include "eevee_pathtracing_shared.hh"
#include "eevee_raytrace_shared.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "gpu_shader_hwrt_light_sample.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

namespace eevee {

float3 forward_shadow_origin(float3 position, float3 normal)
{
  const float position_scale = max(max(abs(position.x), abs(position.y)), abs(position.z));
  const float bias = max(position_scale * 1.25e-6f, 1.0e-7f);
  return position + normal * bias;
}

#if defined(MAT_FORWARD_HWRT_SHADOW_REUSE) && defined(GPU_FRAGMENT_SHADER)
const uint forward_shadow_cache_size = 8u;
uint forward_shadow_cache_valid;
int forward_shadow_cache_layer[8];
float3 forward_shadow_cache_rgb[8];

void forward_shadow_cache_store(int layer, float3 visibility)
{
  const uint slot = uint(layer) % forward_shadow_cache_size;
  forward_shadow_cache_layer[slot] = layer;
  forward_shadow_cache_rgb[slot] = visibility;
  forward_shadow_cache_valid |= 1u << slot;
}

float3 forward_shadow_cache_lookup(int layer)
{
  const uint slot = uint(layer) % forward_shadow_cache_size;
  if ((forward_shadow_cache_valid & (1u << slot)) != 0u &&
      forward_shadow_cache_layer[slot] == layer)
  {
    return forward_shadow_cache_rgb[slot];
  }
  return float3(-1.0f);
}
#endif

struct HardwareTriangleScene {
  [[acceleration_structure(0)]] const accelerationStructure hardware_scene_as;
  [[storage(20, read)]] const InstanceRecord (&pt_instance_buf)[];
  [[storage(21, read)]] const PrimitiveRecord (&pt_primitive_buf)[];
  [[storage(22, read)]] const TriAuxRecord (&pt_tri_aux_buf)[];
  [[storage(23, read)]] const MaterialRecord (&pt_material_buf)[];
  [[storage(24, read)]] const uint (&pt_shadow_replay_map)[];
  [[storage(25, read)]] const uint (&pt_shadow_alpha_buf)[];

  bool has_alpha(uint mat_idx, bool for_raycast) const
  {
    const uint mat_count = this->pt_shadow_alpha_buf[0];
    if (mat_idx >= mat_count) {
      return false;
    }
    const uint base = 1u + mat_idx * 12u;
    const uint img_offset = this->pt_shadow_alpha_buf[base];
    if (img_offset == 0u) {
      return false;
    }
    const uint flags = this->pt_shadow_alpha_buf[base + 3u];
    return for_raycast || ((flags & 2u) == 0u);
  }

  float alpha_texel(uint offset, int2 size, int2 pixel, int extension_mode) const
  {
    if (extension_mode == 2 &&
        (any(lessThan(pixel, int2(0))) || any(greaterThanEqual(pixel, size))))
    {
      return 0.0f;
    }
    if (extension_mode == 1 || extension_mode == 2) {
      pixel = clamp(pixel, int2(0), size - 1);
    }
    else {
      const int2 period = size * (extension_mode == 3 ? 2 : 1);
      pixel = (pixel % period + period) % period;
      if (extension_mode == 3) {
        pixel = min(pixel, period - 1 - pixel);
      }
    }
    const uint index = uint(pixel.y * size.x + pixel.x);
    return unpackUnorm2x16(this->pt_shadow_alpha_buf[offset + 2u + index / 2u])[index & 1u];
  }

  float opacity(uint mat_idx, uint pid, uint primitive, float2 barycentric, bool for_raycast) const
  {
    const uint mat_count = this->pt_shadow_alpha_buf[0];
    if (mat_idx >= mat_count) {
      return 1.0f;
    }
    const uint base = 1u + mat_idx * 12u;
    const uint img_offset = this->pt_shadow_alpha_buf[base];
    if (img_offset == 0u) {
      return 1.0f;
    }
    const uint flags = this->pt_shadow_alpha_buf[base + 3u];
    if (!for_raycast && (flags & 2u) != 0u) {
      return 1.0f;
    }
    const uint uv_offset = this->pt_shadow_alpha_buf[base + 1u];
    float2 uv;
    if (uv_offset == 0u) {
      const TriAuxRecord ta = this->pt_tri_aux_buf[pid];
      uv = ta.uv0 * (1.0f - barycentric.x - barycentric.y) + ta.uv1 * barycentric.x +
           ta.uv2 * barycentric.y;
    }
    else {
      const uint c = uv_offset + primitive * 6u;
      const float2 uv0 = float2(uintBitsToFloat(this->pt_shadow_alpha_buf[c + 0u]),
                                uintBitsToFloat(this->pt_shadow_alpha_buf[c + 1u]));
      const float2 uv1 = float2(uintBitsToFloat(this->pt_shadow_alpha_buf[c + 2u]),
                                uintBitsToFloat(this->pt_shadow_alpha_buf[c + 3u]));
      const float2 uv2 = float2(uintBitsToFloat(this->pt_shadow_alpha_buf[c + 4u]),
                                uintBitsToFloat(this->pt_shadow_alpha_buf[c + 5u]));
      uv = uv0 * (1.0f - barycentric.x - barycentric.y) + uv1 * barycentric.x + uv2 * barycentric.y;
    }
    const float3 uv_x = float3(uintBitsToFloat(this->pt_shadow_alpha_buf[base + 4u]),
                               uintBitsToFloat(this->pt_shadow_alpha_buf[base + 5u]),
                               uintBitsToFloat(this->pt_shadow_alpha_buf[base + 6u]));
    const float3 uv_y = float3(uintBitsToFloat(this->pt_shadow_alpha_buf[base + 8u]),
                               uintBitsToFloat(this->pt_shadow_alpha_buf[base + 9u]),
                               uintBitsToFloat(this->pt_shadow_alpha_buf[base + 10u]));
    const float2 mapped = float2(dot(uv_x, float3(uv, 1.0f)), dot(uv_y, float3(uv, 1.0f)));
    const int2 size = int2(this->pt_shadow_alpha_buf[img_offset],
                           this->pt_shadow_alpha_buf[img_offset + 1u]);
    const int extension_mode = int(this->pt_shadow_alpha_buf[base + 2u]);
    const float2 texel = mapped * float2(size);
    if ((flags & 1u) != 0u) {
      return this->alpha_texel(img_offset, size, int2(floor(texel)), extension_mode);
    }
    const int2 tex_base = int2(floor(texel - 0.5f));
    const float2 weight = fract(texel - 0.5f);
    const float a = this->alpha_texel(img_offset, size, tex_base, extension_mode);
    const float b = this->alpha_texel(img_offset, size, tex_base + int2(1, 0), extension_mode);
    const float c = this->alpha_texel(img_offset, size, tex_base + int2(0, 1), extension_mode);
    const float d = this->alpha_texel(img_offset, size, tex_base + int2(1, 1), extension_mode);
    return mix(mix(a, b, weight.x), mix(c, d, weight.x), weight.y);
  }
};

#if defined(MAT_FORWARD_RECEIVER_REPLAY) && defined(GPU_FRAGMENT_SHADER)
uint forward_receiver_index;
#endif

struct HardwareShadowReplay {
  [[storage(29, read_write)]] HardwareShadowTintHit (&material_shadow_hits)[];
  [[storage(30, read)]] const uint (&material_shadow_heads)[];
  [[storage(31, read_write)]] uint (&material_shadow_count)[];
  [[push_constant]] int material_shadow_phase;

  float3 hit_transmission(uint entry,
                          uint primitive,
                          bool front,
                          float2 bary,
                          float3 origin,
                          float uncovered,
                          float tint,
                          float3 fallback) const
  {
    const uint flags = front ? 1u : 0u;
    uint hash = (entry * 19349663u) ^ (primitive * 83492791u) ^ floatBitsToUint(bary.x);
    hash = (hash ^ (hash >> 16u) ^ floatBitsToUint(bary.y)) * 2246822519u;
    hash ^= hash >> 13u;
    uint head = material_shadow_count[3] == 0u ?
                    0u :
                    material_shadow_heads[hash & material_shadow_count[2]];
    while (head != 0u) {
      const HardwareShadowTintHit cached = material_shadow_hits[head - 1u];
      if (all(equal(cached.identity.xyz, uint3(entry, primitive, flags))) &&
          all(equal(cached.barycentric, float4(bary, uncovered, tint))) &&
          all(equal(cached.origin.xyz, origin)))
      {
        return cached.transmission.xyz;
      }
      head = cached.identity.w;
    }
    const uint offset = atomicAdd(material_shadow_count[0], 1u);
    if (material_shadow_phase == 1 && offset < material_shadow_count[1]) {
      material_shadow_hits[offset].identity = uint4(entry, primitive, flags, hash);
      material_shadow_hits[offset].barycentric = float4(bary, uncovered, tint);
      material_shadow_hits[offset].origin = float4(origin, 0.0f);
      material_shadow_hits[offset].transmission = float4(fallback, 0.0f);
    }
    return fallback;
  }
};

struct HardwareShadowScene {
  [[resource_table]] HardwareTriangleScene scene;
  /* Ready, geometry flags (1: alpha texture, 2: transmission, 4: mask 0x03, 8: hidden casters),
   * strength, color intensity. */
  [[push_constant]] float4 forward_shadow_options;
  [[push_constant]] int forward_shadow_samples;
  [[push_constant]] uint forward_shadow_frame;

  /* RGB is visibility. Alpha is the occlusion attributed to the receiver's own instance. */
  float4 visibility_ray(float3 origin,
                        float3 L,
                        float tmax,
                        uint2 membership,
                        uint receiver_id) const
  {
    const bool linked = any(notEqual(membership, uint2(0xFFFFFFFFu)));
    const uint geometry_flags = uint(this->forward_shadow_options.y);
    const bool has_hidden = (geometry_flags & 8u) != 0u;
    const bool any_hit = (geometry_flags & 3u) == 0u && receiver_id == 0xFFFFFFFFu;
    const bool textured = (geometry_flags & 1u) != 0u;
    const float transparency = this->forward_shadow_options.z;
    const float3 luma_weights = float3(0.2126f, 0.7152f, 0.0722f);
    uint flags = (linked || has_hidden) ? gpu_RayFlagsNoOpaque :
                 textured               ? gpu_RayFlagsNone :
                                          gpu_RayFlagsOpaque;
    if (any_hit) {
      flags |= gpu_RayFlagsTerminateOnFirstHit;
    }
    float tmin = 0.0f;
    float3 visibility = float3(1.0f);
    float self_shadow = 0.0f;
    bool transmitted = false;
    const uint shadow_mask = (geometry_flags & 4u) != 0u ? 0x03u : 0x01u;
    while (tmin < tmax) {
      rayQuery query;
      rayQueryInitialize(query, this->scene.hardware_scene_as, flags, shadow_mask, origin, tmin, L, tmax);
      while (rayQueryProceed(query)) {
        const uint cid = rayQueryGetIntersectionInstanceCustomIndex(query, false);
        const InstanceRecord cinst = this->scene.pt_instance_buf[cid];
        if (cinst.flags == 0xFFFFFFFFu) {
          continue;
        }
        const uint blocker_set = cinst.blocker_shadow_set & 0xFFu;
        if (linked && (blocker_set >= 64u ||
                       (membership[blocker_set >> 5u] & (1u << (blocker_set & 31u))) == 0u))
        {
          continue;
        }
        if (textured && (cinst.visibility_mask & 0x01u) == 0u &&
            (cinst.visibility_mask & PT_INST_FLAG_SHADOW_SHELL) == 0u)
        {
          const uint cprim_idx = rayQueryGetIntersectionPrimitiveIndex(query, false);
          const uint cpid = cinst.primitive_offset + cprim_idx;
          const PrimitiveRecord cprim = this->scene.pt_primitive_buf[cpid];
          const uint cmat_idx = cinst.material_offset + cprim.material_id;
          if (this->scene.has_alpha(cmat_idx, false) &&
              this->scene.opacity(cmat_idx,
                                  cpid,
                                  cprim_idx,
                                  rayQueryGetIntersectionBarycentrics(query, false),
                                  false) <= 1.0e-5f)
          {
            continue;
          }
        }
        rayQueryConfirmIntersection(query);
      }
      if (rayQueryGetIntersectionType(query, true) != gpu_RayQueryCommittedIntersectionTriangle) {
        break;
      }
      if (any_hit) {
        return float4(0.0f);
      }
      const uint hit = rayQueryGetIntersectionInstanceCustomIndex(query, true);
      const uint primitive = rayQueryGetIntersectionPrimitiveIndex(query, true);
      const float2 bary = rayQueryGetIntersectionBarycentrics(query, true);
      const float distance = rayQueryGetIntersectionT(query, true);
      tmin = uintBitsToFloat(max(floatBitsToUint(abs(distance)) + 1u, 0x00800000u));
      const InstanceRecord inst = this->scene.pt_instance_buf[hit];
      float3 T = float3(0.0f);
      if ((inst.visibility_mask & 0x01u) != 0u) {
        transmitted = true;
      }
      else {
        const bool is_shell = (inst.visibility_mask & PT_INST_FLAG_SHADOW_SHELL) != 0u;
        const uint pid = is_shell ? 0u : (inst.primitive_offset + primitive);
        const uint mat_idx = is_shell ? inst.material_offset :
                                        (inst.material_offset +
                                         this->scene.pt_primitive_buf[pid].material_id);
        const MaterialRecord mat = this->scene.pt_material_buf[mat_idx];
        if ((mat.flags & PT_MAT_FLAG_TRANSPARENT_SHADOW) != 0u) {
          const bool textured_alpha = !is_shell && this->scene.has_alpha(mat_idx, false);
          const bool cutout = textured_alpha ||
                              ((mat.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u && mat.params.z <= 1.0e-4f);
          const uint proxy_flags = ((mat.flags & PT_MAT_FLAG_THIN_WALLED) != 0u ? 1u : 0u) |
                                   (cutout && !textured_alpha ? (1u << 10u) : 0u);
          const float alpha = textured_alpha ?
                                  this->scene.opacity(mat_idx, pid, primitive, bary, false) :
                                  saturate(mat.extra_params.w);
          const float2 weights = hwrt_shadow_weights(mat.params,
                                                     alpha,
                                                     proxy_flags,
                                                     cutout,
                                                     transmitted && !cutout ? 1.0f : transparency);
          T = float3(weights.x) + weights.y * saturate(mat.base_color.rgb);
          transmitted = transmitted || !cutout;
        }
      }
      const float3 next_visibility = visibility * T;
      if (receiver_id != 0xFFFFFFFFu && inst.flags == receiver_id) {
        self_shadow += dot(visibility - next_visibility, luma_weights);
      }
      visibility = next_visibility;
      if (hwrt_shadow_extinguished(visibility)) {
        break;
      }
    }
    const float luma = dot(visibility, luma_weights);
    return float4(mix(float3(luma), visibility, this->forward_shadow_options.w), self_shadow);
  }

  float4 visibility_ray_replay(float3 origin,
                               float3 L,
                               float tmax,
                               uint2 membership,
                               uint receiver_id,
                               const HardwareShadowReplay &replay) const
  {
    if (replay.material_shadow_phase == 0) {
      return this->visibility_ray(origin, L, tmax, membership, receiver_id);
    }
    const bool linked = any(notEqual(membership, uint2(0xFFFFFFFFu)));
    const uint geometry_flags = uint(this->forward_shadow_options.y);
    const bool has_hidden = (geometry_flags & 8u) != 0u;
    const bool any_hit = (geometry_flags & 3u) == 0u && receiver_id == 0xFFFFFFFFu;
    const bool textured = (geometry_flags & 1u) != 0u;
    const float transparency = this->forward_shadow_options.z;
    const float3 luma_weights = float3(0.2126f, 0.7152f, 0.0722f);
    uint flags = (linked || has_hidden) ? gpu_RayFlagsNoOpaque :
                 textured               ? gpu_RayFlagsNone :
                                          gpu_RayFlagsOpaque;
    if (any_hit) {
      flags |= gpu_RayFlagsTerminateOnFirstHit;
    }
    float tmin = 0.0f;
    float3 visibility = float3(1.0f);
    float self_shadow = 0.0f;
    bool transmitted = false;
    const uint shadow_mask = (geometry_flags & 4u) != 0u ? 0x03u : 0x01u;
    while (tmin < tmax) {
      rayQuery query;
      rayQueryInitialize(query, this->scene.hardware_scene_as, flags, shadow_mask, origin, tmin, L, tmax);
      while (rayQueryProceed(query)) {
        const uint cid = rayQueryGetIntersectionInstanceCustomIndex(query, false);
        const InstanceRecord cinst = this->scene.pt_instance_buf[cid];
        if (cinst.flags == 0xFFFFFFFFu) {
          continue;
        }
        const uint blocker_set = cinst.blocker_shadow_set & 0xFFu;
        if (linked && (blocker_set >= 64u ||
                       (membership[blocker_set >> 5u] & (1u << (blocker_set & 31u))) == 0u))
        {
          continue;
        }
        if (textured && (cinst.visibility_mask & 0x01u) == 0u &&
            (cinst.visibility_mask & PT_INST_FLAG_SHADOW_SHELL) == 0u)
        {
          const uint cprim_idx = rayQueryGetIntersectionPrimitiveIndex(query, false);
          const uint cpid = cinst.primitive_offset + cprim_idx;
          const PrimitiveRecord cprim = this->scene.pt_primitive_buf[cpid];
          const uint cmat_idx = cinst.material_offset + cprim.material_id;
          if (this->scene.has_alpha(cmat_idx, false) &&
              this->scene.opacity(cmat_idx,
                                  cpid,
                                  cprim_idx,
                                  rayQueryGetIntersectionBarycentrics(query, false),
                                  false) <= 1.0e-5f)
          {
            continue;
          }
        }
        rayQueryConfirmIntersection(query);
      }
      if (rayQueryGetIntersectionType(query, true) != gpu_RayQueryCommittedIntersectionTriangle) {
        break;
      }
      if (any_hit) {
        return float4(0.0f);
      }
      const uint hit = rayQueryGetIntersectionInstanceCustomIndex(query, true);
      const uint primitive = rayQueryGetIntersectionPrimitiveIndex(query, true);
      const float2 bary = rayQueryGetIntersectionBarycentrics(query, true);
      const float distance = rayQueryGetIntersectionT(query, true);
      tmin = uintBitsToFloat(max(floatBitsToUint(abs(distance)) + 1u, 0x00800000u));
      const InstanceRecord inst = this->scene.pt_instance_buf[hit];
      float3 T = float3(0.0f);
      if ((inst.visibility_mask & 0x01u) != 0u) {
        transmitted = true;
      }
      else {
        const bool is_shell = (inst.visibility_mask & PT_INST_FLAG_SHADOW_SHELL) != 0u;
        const uint pid = is_shell ? 0u : (inst.primitive_offset + primitive);
        uint mat_idx = inst.material_offset;
        uint replay_prim = primitive;
        if (!is_shell) {
          const PrimitiveRecord prim = this->scene.pt_primitive_buf[pid];
          mat_idx = inst.material_offset + prim.material_id;
          replay_prim = prim.material_triangle_and_sign & 0x7FFFFFFFu;
        }
        const MaterialRecord mat = this->scene.pt_material_buf[mat_idx];
        const bool material_alpha = (mat.flags & PT_MAT_FLAG_SHADOW_MATERIAL_ALPHA) != 0u;
        const bool replay_tint = (mat.flags & PT_MAT_FLAG_SHADOW_REPLAY_TINT) != 0u;
        const uint replay_entry = this->scene.pt_shadow_replay_map[mat_idx];
        const bool has_replay = (replay_entry != 0xFFFFFFFFu) && (material_alpha || replay_tint);
        if (material_alpha || (mat.flags & PT_MAT_FLAG_TRANSPARENT_SHADOW) != 0u) {
          const bool textured_alpha = !is_shell && !material_alpha &&
                                      this->scene.has_alpha(mat_idx, false);
          const bool cutout = textured_alpha ||
                              ((mat.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u && mat.params.z <= 1.0e-4f);
          const uint proxy_flags = ((mat.flags & PT_MAT_FLAG_THIN_WALLED) != 0u ? 1u : 0u) |
                                   (cutout && !textured_alpha ? (1u << 10u) : 0u);
          const float alpha = textured_alpha ?
                                  this->scene.opacity(mat_idx, pid, primitive, bary, false) :
                                  saturate(mat.extra_params.w);
          const float2 weights = hwrt_shadow_weights(mat.params,
                                                     alpha,
                                                     proxy_flags,
                                                     cutout,
                                                     transmitted && !cutout ? 1.0f : transparency);
          const float uncovered = material_alpha ? 0.0f : weights.x;
          const float tint = material_alpha ? -1.0f - transparency : weights.y;
          T = material_alpha ? float3(1.0f) :
                               float3(uncovered) + tint * saturate(mat.base_color.rgb);
          transmitted = transmitted || (!cutout && !material_alpha);
          if (has_replay && (material_alpha || (tint > 0.0f && replay_tint))) {
            const float3 fallback = replay.material_shadow_phase == 1 ? float3(1.0f) : T;
            T = replay.hit_transmission(replay_entry,
                                        replay_prim,
                                        rayQueryGetIntersectionFrontFace(query, true),
                                        bary,
                                        origin,
                                        uncovered,
                                        tint,
                                        fallback);
          }
        }
      }
      const float3 next_visibility = visibility * T;
      if (receiver_id != 0xFFFFFFFFu && inst.flags == receiver_id) {
        self_shadow += dot(visibility - next_visibility, luma_weights);
      }
      visibility = next_visibility;
      if (hwrt_shadow_extinguished(visibility)) {
        break;
      }
    }
    const float luma = dot(visibility, luma_weights);
    return float4(mix(float3(luma), visibility, this->forward_shadow_options.w), self_shadow);
  }

  float4 visibility_replay(LightData light,
                           LightVector lv,
                           bool is_directional,
                           float3 P,
                           float3 origin,
                           uint receiver_id,
                           uint2 texel,
                           int sample_count,
                           const HardwareShadowReplay &replay) const
  {
    if (replay.material_shadow_phase == 0) {
      return this->visibility(light, lv, is_directional, P, origin, receiver_id, texel, sample_count);
    }
    const float radius = max(light.hwrt_shadow_size, 0.0f);
    const bool area = !is_directional && is_area_light(light.type);
    const float2 half_size = area ? light.area.hwrt_shadow_half_size : float2(0.0f);
    const bool soft = (area ? max(half_size.x, half_size.y) : radius) > 1.0e-6f;
    const int samples = soft ? sample_count : 1;
    float4 visibility = float4(0.0f);
    for (int i = 0; i < samples; i++) {
      float2 u = soft ? hwrt_shadow_random(
                            texel, i, light.hwrt_shadow_layer, this->forward_shadow_frame, samples) :
                        float2(0.5f);
      if (is_directional) {
        float3 dir = soft ? hwrt_shadow_sun_direction(lv.L, tan(radius), u) : lv.L;
        visibility += this->visibility_ray_replay(
            origin, dir, 1.0e5f, light.shadow_set_membership, receiver_id, replay);
      }
      else {
        float3 center = light.position() + light.x_axis() * light.local.local.shadow_position.x +
                        light.y_axis() * light.local.local.shadow_position.y +
                        light.z_axis() * light.local.local.shadow_position.z;
        float3 target = hwrt_shadow_local_target(center, P, radius, area, light.type == LIGHT_RECT,
                                                light.x_axis(), light.y_axis(), half_size, u);
        const float3 delta = target - origin;
        const float distance = length(delta);
        visibility += this->visibility_ray_replay(origin, delta / max(distance, 1.0e-6f), distance,
                                                  light.shadow_set_membership, receiver_id, replay);
      }
    }
    return visibility / float(samples);
  }

  float4 visibility(LightData light,
                    LightVector lv,
                    bool is_directional,
                    float3 P,
                    float3 origin,
                    uint receiver_id,
                    uint2 texel,
                    int sample_count) const
  {
    const float radius = max(light.hwrt_shadow_size, 0.0f);
    const bool area = !is_directional && is_area_light(light.type);
    const float2 half_size = area ? light.area.hwrt_shadow_half_size : float2(0.0f);
    const bool soft = (area ? max(half_size.x, half_size.y) : radius) > 1.0e-6f;
    const int samples = soft ? sample_count : 1;
    float4 visibility = float4(0.0f);
    for (int i = 0; i < samples; i++) {
      float2 u = soft ? hwrt_shadow_random(
                            texel, i, light.hwrt_shadow_layer, this->forward_shadow_frame, samples) :
                        float2(0.5f);
      if (is_directional) {
        float3 dir = soft ? hwrt_shadow_sun_direction(lv.L, tan(radius), u) : lv.L;
        visibility += this->visibility_ray(origin, dir, 1.0e5f, light.shadow_set_membership, receiver_id);
      }
      else {
        float3 center = light.position() + light.x_axis() * light.local.local.shadow_position.x +
                        light.y_axis() * light.local.local.shadow_position.y +
                        light.z_axis() * light.local.local.shadow_position.z;
        float3 target = hwrt_shadow_local_target(center, P, radius, area, light.type == LIGHT_RECT,
                                                light.x_axis(), light.y_axis(), half_size, u);
        const float3 delta = target - origin;
        const float distance = length(delta);
        visibility += this->visibility_ray(origin, delta / max(distance, 1.0e-6f), distance,
                                            light.shadow_set_membership, receiver_id);
      }
    }
    return visibility / float(samples);
  }
};

/* Kernels store overlapping opaque casts as a hit count and a sample count in one UNORM8. */
float hardware_shadow_cast_overlap(float encoded)
{
  uint code = uint(round(encoded * 255.0f));
  return code == 1u ? 1.0f : float(code & 15u) / float((code >> 4u) + 1u);
}

struct ForwardHardwareShadow {
  [[resource_table]] HardwareShadowScene traced;
  [[storage(27, read_write)]] uint (&forward_receiver_words)[];
  [[storage(28, read_write)]] uint (&forward_receiver_header)[];
  [[sampler(21)]] sampler2DArray forward_receiver_visibility;
  [[sampler(22)]] sampler2DArray forward_receiver_overlap;

  float cast_overlap(int layer) const
  {
#if defined(MAT_FORWARD_RECEIVER_REPLAY) && defined(GPU_FRAGMENT_SHADER)
    if (traced.forward_shadow_options.x == 3.0f) {
      uint width = uint(textureSize(forward_receiver_visibility, 0).x);
      int3 pixel = int3(forward_receiver_index % width, forward_receiver_index / width, layer);
      if (all(lessThan(pixel, textureSize(forward_receiver_overlap, 0)))) {
        return hardware_shadow_cast_overlap(texelFetch(forward_receiver_overlap, pixel, 0).r);
      }
    }
#endif
    return 0.0f;
  }

  uint find_receiver(int2 pixel, float3 position, float3 normal, uint id, bool collect) const
  {
    const uint packed_pixel = packUvec2x16(uint2(pixel));
    pixel -= int2(forward_receiver_header[4], forward_receiver_header[5]);
    if (any(lessThan(pixel, int2(0))) || uint(pixel.x) >= forward_receiver_header[1] ||
        uint(pixel.y) >= forward_receiver_header[2] / max(1u, forward_receiver_header[1])) {
      return 0u;
    }
    uint head = uint(pixel.y) * forward_receiver_header[1] + uint(pixel.x);
    uint base = forward_receiver_header[2];
    if (collect) {
      uint index = atomicAdd(forward_receiver_header[0], 1u);
      if (index < forward_receiver_header[3]) {
        uint offset = base + index * 9u;
        forward_receiver_words[offset] = atomicExchange(forward_receiver_words[head], index + 1u);
        forward_receiver_words[offset + 1u] = id;
        forward_receiver_words[offset + 8u] = packed_pixel;
        for (uint axis = 0u; axis < 3u; axis++) {
          forward_receiver_words[offset + 2u + axis] = floatBitsToUint(position[axis]);
          forward_receiver_words[offset + 5u + axis] = floatBitsToUint(normal[axis]);
        }
      }
      return 0u;
    }
    uint next = forward_receiver_words[head];
    while (next != 0u) {
      uint offset = base + (next - 1u) * 9u;
      bool match = forward_receiver_words[offset + 1u] == id;
      for (uint axis = 0u; axis < 3u; axis++) {
        match = match && forward_receiver_words[offset + 2u + axis] == floatBitsToUint(position[axis]) &&
                forward_receiver_words[offset + 5u + axis] == floatBitsToUint(normal[axis]);
      }
      if (match) {
        return next - 1u;
      }
      next = forward_receiver_words[offset];
    }
    atomicOr(forward_receiver_header[0], 0x80000000u);
    return 0u;
  }

  float4 evaluate_classified(LightData light,
                             LightVector lv,
                             bool is_directional,
                             float3 P,
                             float3 Ng,
                             uint receiver_id, float2 texel) const
  {
#if defined(MAT_FORWARD_RECEIVER_REPLAY) && defined(GPU_FRAGMENT_SHADER)
    if (traced.forward_shadow_options.x == 3.0f) {
      uint base = forward_receiver_header[2] + forward_receiver_index * 9u;
      for (uint axis = 0u; axis < 3u; axis++) {
        if (uintBitsToFloat(forward_receiver_words[base + 2u + axis]) != P[axis] ||
            abs(uintBitsToFloat(forward_receiver_words[base + 5u + axis]) - Ng[axis]) > 1.e-4f)
        {
          atomicOr(forward_receiver_header[0], 0x40000000u);
        }
      }
      uint width = uint(textureSize(forward_receiver_visibility, 0).x);
      int2 pixel = int2(forward_receiver_index % width, forward_receiver_index / width);
      return texelFetch(forward_receiver_visibility, int3(pixel, light.hwrt_shadow_layer), 0);
    }
#endif
    return traced.visibility(light,
                             lv,
                             is_directional,
                             P,
                             forward_shadow_origin(P, Ng),
                             receiver_id,
                             uint2(texel),
                             traced.forward_shadow_samples);
  }

  float3 evaluate(LightData light, LightVector lv, bool is_directional, float3 P, float3 Ng, float2 texel) const
  {
    return this->evaluate_classified(light, lv, is_directional, P, Ng, 0xFFFFFFFFu, texel).rgb;
  }
};

float3 hwrt_unpack_oct_normal_snorm16x2(uint packed_normal)
{
  const float2 p = unpackSnorm2x16(packed_normal);
  float3 n = float3(p.x, p.y, 1.0f - abs(p.x) - abs(p.y));
  if (n.z < 0.0f) {
    n.xy = (1.0f - abs(n.yx)) * float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
  }
  return safe_normalize(n);
}

struct HardwareRaycast {
  [[resource_table]] HardwareTriangleScene scene;
#ifdef MAT_HARDWARE_RAYCAST_ATTRIBUTES
  [[storage(26, read)]] const uint (&hardware_raycast_attributes)[];
  [[push_constant]] int hardware_raycast_attributes_ready;
#endif
#ifdef MAT_HARDWARE_RAYCAST_SOURCE_TRIANGLE
  [[push_constant]] int hardware_raycast_source_batch;
#endif

  void trace(float3 origin,
             float3 direction,
             float max_distance,
             uint source_id,
             float3 shading_position,
             bool only_local,
             bool &is_hit,
             bool &self_hit,
             float &hit_distance,
             float3 &hit_position,
             float3 &hit_normal,
             float4 &hit_attributes) const
  {
    const float direction_scale = reduce_max(abs(direction));
    if (!(direction_scale > 0.0f) || any(isnan(direction)) || any(isinf(direction)) ||
        any(isnan(origin)) || any(isinf(origin)) || isinf(max_distance))
    {
      return;
    }
    direction = normalize(direction / direction_scale);
    uint source_batch = 0u;
    uint source_primitive = 0u;
#if defined(MAT_HARDWARE_RAYCAST_SOURCE_TRIANGLE) && defined(GPU_FRAGMENT_SHADER)
    source_batch = uint(this->hardware_raycast_source_batch);
    source_primitive = uint(gl_PrimitiveID);
#endif
    const bool surface_origin = all(equal(origin, shading_position));
    const bool skip_source = surface_origin && source_batch != 0u;
    const float tmin = source_batch == 0u ?
                           max(reduce_max(abs(origin)) * 4.7683716e-7f, 1.0e-7f) :
                           0.0f;
    if (!(max_distance > tmin)) {
      return;
    }

    const uint flags = only_local || skip_source ? gpu_RayFlagsNoOpaque : gpu_RayFlagsNone;
    rayQuery query;
    rayQueryInitialize(query, this->scene.hardware_scene_as, flags, PT_RAY_RAYCAST,
                       origin, tmin, direction, max_distance);
    while (rayQueryProceed(query)) {
      const uint candidate_id = rayQueryGetIntersectionInstanceCustomIndex(query, false);
      const InstanceRecord candidate = this->scene.pt_instance_buf[candidate_id];
      const bool same_instance = candidate._pad_emissive_link.x == source_id;
      if (only_local && !same_instance) {
        continue;
      }
      const uint candidate_primitive = rayQueryGetIntersectionPrimitiveIndex(query, false);
      const uint pid = candidate.primitive_offset + candidate_primitive;
      const PrimitiveRecord prim = this->scene.pt_primitive_buf[pid];
      if (skip_source && same_instance && (prim.material_id + 1u) == source_batch &&
          (prim.material_triangle_and_sign & 0x7FFFFFFFu) == source_primitive)
      {
        continue;
      }
      const uint mat_idx = candidate.material_offset + prim.material_id;
      if (this->scene.has_alpha(mat_idx, true) &&
          this->scene.opacity(mat_idx,
                              pid,
                              candidate_primitive,
                              rayQueryGetIntersectionBarycentrics(query, false),
                              true) <= 1.0e-5f)
      {
        continue;
      }
      rayQueryConfirmIntersection(query);
    }
    if (rayQueryGetIntersectionType(query, true) != gpu_RayQueryCommittedIntersectionTriangle) {
      return;
    }

    const uint hit_id = rayQueryGetIntersectionInstanceCustomIndex(query, true);
    const uint primitive = rayQueryGetIntersectionPrimitiveIndex(query, true);
    const InstanceRecord inst = this->scene.pt_instance_buf[hit_id];
    is_hit = true;
    self_hit = inst._pad_emissive_link.x == source_id;
    hit_distance = rayQueryGetIntersectionT(query, true);
    hit_position = origin + direction * hit_distance;

    const float2 barycentric = rayQueryGetIntersectionBarycentrics(query, true);
#ifdef MAT_HARDWARE_RAYCAST_ATTRIBUTES
    hit_attributes = float4(float(hit_id), uintBitsToFloat(primitive), barycentric);
#endif
    const PrimitiveRecord prim = this->scene.pt_primitive_buf[inst.primitive_offset + primitive];
    const float4x3 world_to_object = rayQueryGetIntersectionWorldToObject(query, true);
    const float3x3 inverse_basis = float3x3(
        world_to_object[0], world_to_object[1], world_to_object[2]);
    const float3 local_first = hwrt_unpack_oct_normal_snorm16x2(prim.normal0_packed);
    const float3 local_second = hwrt_unpack_oct_normal_snorm16x2(prim.normal1_packed);
    const float3 local_third = hwrt_unpack_oct_normal_snorm16x2(prim.normal2_packed);
    const float3 local_normal = local_first * (1.0f - barycentric.x - barycentric.y) +
                                local_second * barycentric.x + local_third * barycentric.y;
    hit_normal = safe_normalize(transpose(inverse_basis) * local_normal);
  }

#ifdef MAT_HARDWARE_RAYCAST_ATTRIBUTES
  float4 attribute(float4 hit, uint attribute_id, int &components) const
  {
    if (hit.x < 0.0f) {
      return float4(0.0f);
    }
    const float4 missing = float4(0.0f, 0.0f, 0.0f, 1.0f);
    const uint instance = uint(hit.x);
    if (this->hardware_raycast_attributes_ready == 0 ||
        instance >= hardware_raycast_attributes[0])
    {
      return missing;
    }
    const uint record = 1u + instance * 4u;
    const uint primitive = floatBitsToUint(hit.y);
    const uint triangles = hardware_raycast_attributes[record];
    const uint triangle_count = hardware_raycast_attributes[record + 1u];
    const uint mesh = hardware_raycast_attributes[record + 2u];
    if (mesh == 0u || primitive >= triangle_count) {
      return missing;
    }
    const uint corner_map = hardware_raycast_attributes[mesh];
    const uint attribute_count = hardware_raycast_attributes[mesh + 1u];
    for (uint index = 0u; index < attribute_count; index++) {
      const uint descriptor = mesh + 2u + index * 3u;
      if (hardware_raycast_attributes[descriptor] != attribute_id) {
        continue;
      }
      const uint format = hardware_raycast_attributes[descriptor + 1u];
      const uint domain = format >> 4u;
      const uint channels = format & 15u;
      const uint values = hardware_raycast_attributes[descriptor + 2u];
      float4 result = float4(0.0f);
      const float3 weights = domain == 2u ? float3(1.0f, 0.0f, 0.0f) :
                                            float3(1.0f - hit.z - hit.w, hit.z, hit.w);
      for (uint vert_i = 0u; vert_i < (domain == 2u ? 1u : 3u); vert_i++) {
        const uint corner = hardware_raycast_attributes[triangles + primitive * 3u + vert_i];
        const uint element = domain == 1u ? corner :
            hardware_raycast_attributes[corner_map + corner * 2u + (domain == 2u ? 1u : 0u)];
        for (uint channel = 0u; channel < channels; channel++) {
          result[channel] += weights[vert_i] *
              uintBitsToFloat(hardware_raycast_attributes[values + element * channels + channel]);
        }
      }
      if (channels == 1u) {
        result.yz = float2(result.x);
      }
      if (channels < 4u) {
        result.w = 1.0f;
      }
      components = int(channels);
      return result;
    }
    return missing;
  }
#endif
};

}  // namespace eevee
