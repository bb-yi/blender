/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_light_lib.bsl.hh"
#include "eevee_raytrace_shared.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "gpu_shader_hwrt_light_sample.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

namespace eevee {

struct ForwardShadowCaster {
  uint4 identity;
  float4 uv_x;
  float4 uv_y;
  uint4 raycast_batch;
};

struct ForwardShadowProxy {
  float4 color_alpha;
  float4 params;
  float4 flags_cutoff;
};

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
  [[storage(20, read)]] const ForwardShadowCaster (&hardware_scene_instances)[];
  [[storage(21, read)]] const float2 (&hardware_scene_uvs)[];
  [[storage(22, read)]] const uint (&hardware_scene_alpha)[];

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
    return unpackUnorm2x16(this->hardware_scene_alpha[offset + 2u + index / 2u])[index & 1u];
  }

  float opacity(ForwardShadowCaster caster, uint primitive, float2 barycentric) const
  {
    const uint corner = caster.identity.z + primitive * 3u;
    const float2 uv0 = this->hardware_scene_uvs[corner];
    if (uv0.x > 1.0e29f) {
      return 1.0f;
    }
    const float2 uv = uv0 * (1.0f - barycentric.x - barycentric.y) +
                      this->hardware_scene_uvs[corner + 1u] * barycentric.x +
                      this->hardware_scene_uvs[corner + 2u] * barycentric.y;
    const float2 mapped = float2(dot(caster.uv_x.xyz, float3(uv, 1.0f)),
                                  dot(caster.uv_y.xyz, float3(uv, 1.0f)));
    const uint offset = caster.identity.w;
    const int2 size = int2(this->hardware_scene_alpha[offset],
                           this->hardware_scene_alpha[offset + 1u]);
    const int extension_mode = int(caster.uv_x.w);
    const float2 texel = mapped * float2(size);
    if ((uint(caster.uv_y.w) & 1u) != 0u) {
      return this->alpha_texel(offset, size, int2(floor(texel)), extension_mode);
    }
    const int2 base = int2(floor(texel - 0.5f));
    const float2 weight = fract(texel - 0.5f);
    const float a = this->alpha_texel(offset, size, base, extension_mode);
    const float b = this->alpha_texel(offset, size, base + int2(1, 0), extension_mode);
    const float c = this->alpha_texel(offset, size, base + int2(0, 1), extension_mode);
    const float d = this->alpha_texel(offset, size, base + int2(1, 1), extension_mode);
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
  [[storage(23, read)]] const ForwardShadowProxy (&forward_shadow_proxies)[];
  /* Ready, geometry flags (1: alpha texture, 2: transmission), strength, color intensity. */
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
    /* With no receiver classification or transparency, any blocker answers the query. */
    const bool any_hit = (geometry_flags & 3u) == 0u && receiver_id == 0xFFFFFFFFu;
    const bool textured = (geometry_flags & 1u) != 0u;
    const float transparency = this->forward_shadow_options.z;
    const float3 luma_weights = float3(0.2126f, 0.7152f, 0.0722f);
    uint flags = linked ? gpu_RayFlagsNoOpaque : textured ? gpu_RayFlagsNone : gpu_RayFlagsOpaque;
    if (any_hit) {
      flags |= gpu_RayFlagsTerminateOnFirstHit;
    }
    float tmin = 0.0f;
    float3 visibility = float3(1.0f);
    float self_shadow = 0.0f;
    bool transmitted = false;
    while (tmin < tmax) {
      rayQuery query;
      const uint shadow_mask = (uint(this->forward_shadow_options.y) & 4u) != 0u ? 0x03u : 0x01u;
      rayQueryInitialize(query, this->scene.hardware_scene_as, flags, shadow_mask, origin, tmin, L, tmax);
      while (rayQueryProceed(query)) {
        const uint candidate = rayQueryGetIntersectionInstanceCustomIndex(query, false);
        const ForwardShadowCaster caster = this->scene.hardware_scene_instances[candidate];
        const uint blocker_set = caster.identity.y;
        if (linked && (blocker_set >= 64u ||
                       (membership[blocker_set >> 5u] & (1u << (blocker_set & 31u))) == 0u))
        {
          continue;
        }
        if (caster.identity.z != 0u && caster.uv_y.w < 2.0f &&
            this->scene.opacity(caster,
                                rayQueryGetIntersectionPrimitiveIndex(query, false),
                                rayQueryGetIntersectionBarycentrics(query, false)) <= 1.0e-5f)
        {
          continue;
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
      const float distance = rayQueryGetIntersectionT(query, true);
      tmin = uintBitsToFloat(max(floatBitsToUint(abs(distance)) + 1u, 0x00800000u));
      const ForwardShadowCaster caster = this->scene.hardware_scene_instances[hit];
      const ForwardShadowProxy proxy = this->forward_shadow_proxies[hit];
      const uint proxy_flags = uint(proxy.flags_cutoff.x);
      const bool textured_alpha = caster.identity.z != 0u && caster.uv_y.w < 2.0f;
      const bool cutout = textured_alpha || (proxy_flags & (1u << 10u)) != 0u;
      const float alpha = textured_alpha ?
                              this->scene.opacity(caster,
                                                   rayQueryGetIntersectionPrimitiveIndex(query, true),
                                                   rayQueryGetIntersectionBarycentrics(query, true)) :
                              proxy.color_alpha.a;
      const float2 weights = hwrt_shadow_weights(proxy.params, alpha, proxy_flags, cutout,
                                                  transmitted && !cutout ? 1.0f : transparency);
      const float3 T = float3(weights.x) + weights.y * saturate(proxy.color_alpha.rgb);
      transmitted = transmitted || !cutout;
      const float3 next_visibility = visibility * T;
      if (receiver_id != 0xFFFFFFFFu && caster.identity.x == receiver_id) {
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
    const bool any_hit = (geometry_flags & 3u) == 0u && receiver_id == 0xFFFFFFFFu;
    const bool textured = (geometry_flags & 1u) != 0u;
    const float transparency = this->forward_shadow_options.z;
    const float3 luma_weights = float3(0.2126f, 0.7152f, 0.0722f);
    uint flags = linked ? gpu_RayFlagsNoOpaque : textured ? gpu_RayFlagsNone : gpu_RayFlagsOpaque;
    if (any_hit) {
      flags |= gpu_RayFlagsTerminateOnFirstHit;
    }
    float tmin = 0.0f;
    float3 visibility = float3(1.0f);
    float self_shadow = 0.0f;
    bool transmitted = false;
    while (tmin < tmax) {
      rayQuery query;
      const uint shadow_mask = (uint(this->forward_shadow_options.y) & 4u) != 0u ? 0x03u : 0x01u;
      rayQueryInitialize(query, this->scene.hardware_scene_as, flags, shadow_mask, origin, tmin, L, tmax);
      while (rayQueryProceed(query)) {
        const uint candidate = rayQueryGetIntersectionInstanceCustomIndex(query, false);
        const ForwardShadowCaster caster = this->scene.hardware_scene_instances[candidate];
        const uint blocker_set = caster.identity.y;
        if (linked && (blocker_set >= 64u ||
                       (membership[blocker_set >> 5u] & (1u << (blocker_set & 31u))) == 0u))
        {
          continue;
        }
        if (caster.identity.z != 0u && caster.uv_y.w < 2.0f &&
            this->scene.opacity(caster,
                                rayQueryGetIntersectionPrimitiveIndex(query, false),
                                rayQueryGetIntersectionBarycentrics(query, false)) <= 1.0e-5f)
        {
          continue;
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
      const ForwardShadowCaster caster = this->scene.hardware_scene_instances[hit];
      const ForwardShadowProxy proxy = this->forward_shadow_proxies[hit];
      const uint proxy_flags = uint(proxy.flags_cutoff.x);
      const bool material_alpha = (proxy_flags & (1u << 9u)) != 0u;
      const bool textured_alpha = caster.identity.z != 0u && caster.uv_y.w < 2.0f;
      const bool cutout = textured_alpha || (proxy_flags & (1u << 10u)) != 0u;
      const float alpha = textured_alpha ? this->scene.opacity(caster, primitive, bary) :
                                           proxy.color_alpha.a;
      const float2 weights = hwrt_shadow_weights(proxy.params, alpha, proxy_flags, cutout,
                                                  transmitted && !cutout ? 1.0f : transparency);
      const float uncovered = material_alpha ? 0.0f : weights.x;
      const float tint = material_alpha ? -1.0f - transparency : weights.y;
      float3 T = material_alpha ? float3(1.0f) :
                                  float3(uncovered) + tint * saturate(proxy.color_alpha.rgb);
      transmitted = transmitted || (!cutout && !material_alpha);
      if (material_alpha || (tint > 0.0f && (proxy_flags & (1u << 8u)) != 0u)) {
        const float3 fallback = replay.material_shadow_phase == 1 ? float3(1.0f) : T;
        T = replay.hit_transmission(hit,
                                    primitive,
                                    rayQueryGetIntersectionFrontFace(query, true),
                                    bary,
                                    origin,
                                    uncovered,
                                    tint,
                                    fallback);
      }
      const float3 next_visibility = visibility * T;
      if (receiver_id != 0xFFFFFFFFu && caster.identity.x == receiver_id) {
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
  [[storage(24, read)]] const uint2 (&hardware_raycast_normal_ranges)[];
  [[storage(25, read)]] const uint (&hardware_raycast_smooth_normals)[];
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
    rayQueryInitialize(query, this->scene.hardware_scene_as, flags, 0x02u,
                       origin, tmin, direction, max_distance);
    while (rayQueryProceed(query)) {
      const uint candidate_id = rayQueryGetIntersectionInstanceCustomIndex(query, false);
      const ForwardShadowCaster candidate = this->scene.hardware_scene_instances[candidate_id];
      const bool same_instance = candidate.identity.x == source_id;
      if (only_local && !same_instance) {
        continue;
      }
      const uint candidate_primitive = rayQueryGetIntersectionPrimitiveIndex(query, false);
      if (skip_source && same_instance && candidate.raycast_batch.x == source_batch &&
          candidate_primitive == source_primitive)
      {
        continue;
      }
      if (candidate.identity.z != 0u &&
          this->scene.opacity(candidate,
                              candidate_primitive,
                              rayQueryGetIntersectionBarycentrics(query, false)) <= 1.0e-5f)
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
    is_hit = true;
    self_hit = this->scene.hardware_scene_instances[hit_id].identity.x == source_id;
    hit_distance = rayQueryGetIntersectionT(query, true);
    hit_position = origin + direction * hit_distance;

    const float2 barycentric = rayQueryGetIntersectionBarycentrics(query, true);
#ifdef MAT_HARDWARE_RAYCAST_ATTRIBUTES
    hit_attributes = float4(float(hit_id), uintBitsToFloat(primitive), barycentric);
#endif
    const uint2 range = this->hardware_raycast_normal_ranges[hit_id];
    if (primitive >= range.y) {
      return;
    }
    const uint base = (range.x + primitive) * 3u;
    const float4x3 world_to_object = rayQueryGetIntersectionWorldToObject(query, true);
    const float3x3 inverse_basis = float3x3(
        world_to_object[0], world_to_object[1], world_to_object[2]);
    const float3 local_first = safe_normalize(
        inverse_basis * hwrt_unpack_oct_normal_snorm16x2(this->hardware_raycast_smooth_normals[base]));
    const float3 local_second = safe_normalize(
        inverse_basis * hwrt_unpack_oct_normal_snorm16x2(this->hardware_raycast_smooth_normals[base + 1u]));
    const float3 local_third = safe_normalize(
        inverse_basis * hwrt_unpack_oct_normal_snorm16x2(this->hardware_raycast_smooth_normals[base + 2u]));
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
