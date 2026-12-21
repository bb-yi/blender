/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* The Slang path tracer, raster material shaders and Vulkan shadow kernels share
 * one sample sequence and emitter geometry. Only the caller owns the ray query. */
float3 pt_safe_normalize(float3 v, float3 fb)
{
  float l2 = dot(v, v);
  return (l2 > 1e-12f) ? (v * inversesqrt(l2)) : fb;
}

uint pt_hash_u32(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

uint pt_owen_scramble(uint v, uint seed)
{
  v = bitfieldReverse(v);
  v ^= v * 0x3d20adeau;
  v += seed;
  v *= (seed >> 16u) | 1u;
  v ^= v * 0x05526c56u;
  v ^= v * 0x53a22864u;
  return bitfieldReverse(v);
}

uint pt_sobol_dim1(uint index)
{
  uint result = 0u;
  uint v = 1u << 31u;
  for (; index != 0u; index >>= 1u) {
    if ((index & 1u) != 0u) {
      result ^= v;
    }
    v ^= v >> 1u;
  }
  return result;
}

float2 pt_stbn_2d(uint2 px, uint frame, uint salt)
{
  uint seed = pt_hash_u32((px.x * 1973u + px.y * 9277u) ^ (salt * 0x9e3779b9u));
  uint idx = frame;
  float u0 = float(pt_owen_scramble(bitfieldReverse(idx), seed)) * (1.0f / 4294967296.0f);
  float u1 = float(pt_owen_scramble(pt_sobol_dim1(idx), pt_hash_u32(seed ^ 0x85ebca6bu))) *
             (1.0f / 4294967296.0f);
  return float2(u0, u1);
}

float2 hwrt_shadow_random(uint2 pixel, int sample_index, int light, uint frame, int samples)
{
  return pt_stbn_2d(pixel, frame * uint(samples) + uint(sample_index), 10u + uint(light));
}

float3 hwrt_disk_position(float3 center, float3 dir, float radius, float2 uv)
{
  float3 up = abs(dir.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
  float3 t = pt_safe_normalize(cross(up, dir), float3(1.0f, 0.0f, 0.0f));
  float3 b = cross(dir, t);
  float r = sqrt(uv.x) * radius;
  float phi = 2.0f * 3.14159265358979323846f * uv.y;
  return center + t * (r * cos(phi)) + b * (r * sin(phi));
}

float3 hwrt_shadow_sun_direction(float3 direction, float disk_radius, float2 uv)
{
  return pt_safe_normalize(hwrt_disk_position(direction, direction, disk_radius, uv), direction);
}

float2 hwrt_shadow_area_offset(uint shape, float2 hs, float2 uv)
{
  if (shape == 4u) {
    float rad = sqrt(uv.x) * hs.x;
    float phi = 2.0f * 3.14159265358979323846f * uv.y;
    return float2(cos(phi), sin(phi)) * rad;
  }
  if (shape == 5u) {
    float rad = sqrt(uv.x);
    float phi = 2.0f * 3.14159265358979323846f * uv.y;
    return float2(cos(phi) * hs.x, sin(phi) * hs.y) * rad;
  }
  return (uv * 2.0f - 1.0f) * hs;
}

float3 hwrt_shadow_local_target(float3 center, float3 receiver, float radius,
                                bool area, bool rectangle, float3 axis_x, float3 axis_y,
                                float2 half_size, float2 uv)
{
  if (area) {
    float2 offset = hwrt_shadow_area_offset(rectangle ? 0u : 5u, half_size, uv);
    return center + axis_x * offset.x + axis_y * offset.y;
  }
  float3 delta = center - receiver;
  float distance_to_light = length(delta);
  if (distance_to_light <= radius || radius <= 1.0e-4f) {
    return center;
  }
  return hwrt_disk_position(center, delta / distance_to_light, radius, uv);
}

/* Return the PT coverage fraction and the optical loss of a solid dielectric. */
float2 hwrt_shadow_factors(float transmission, float alpha, float metallic,
                           float ior, float roughness, bool thin_walled)
{
  float fraction = max(transmission * (1.0f - clamp(metallic, 0.0f, 1.0f)), 1.0f - alpha);
  if (transmission > 0.25f && !thin_walled) {
    float bend = clamp((max(ior, 1.0f) - 1.0f) * 3.0f, 0.0f, 1.0f) *
                 (1.0f - smoothstep(0.05f, 0.35f, clamp(roughness, 0.0f, 1.0f)));
    return float2(fraction, mix(1.0f, 0.55f, bend));
  }
  return float2(fraction, 1.0f);
}

float3 hwrt_shadow_transmission(float3 color, float transmission, float alpha, float metallic,
                                float ior, float roughness, bool thin_walled)
{
  float2 f = hwrt_shadow_factors(transmission, alpha, metallic, ior, roughness, thin_walled);
  float3 tint = mix(float3(1.0f, 1.0f, 1.0f), clamp(color, 0.0f, 1.0f), f.x);
  return tint * f.x * f.y;
}

/* Factor the same transfer into an uncolored term and a weight for the hit color.
 * Raster alpha cutouts have a separate uncovered area. The color can be evaluated
 * after the query by the material shader without tracing the ray again. */
float2 hwrt_shadow_weights(float4 params, float alpha, uint flags, bool cutout, float strength)
{
  float2 f = hwrt_shadow_factors(clamp(params.z, 0.0f, 1.0f), cutout ? 1.0f : alpha,
                                 params.y, params.w, params.x, (flags & 1u) != 0u);
  float weight = f.x * f.y * strength * (cutout ? alpha : 1.0f);
  return float2((cutout ? 1.0f - alpha : 0.0f) + weight * (1.0f - f.x), weight * f.x);
}

bool hwrt_shadow_extinguished(float3 transmission)
{
  return max(transmission.x, max(transmission.y, transmission.z)) < 0.005f;
}

/* Ordered summary of part of one shadow ray. Bits 0..1 describe the first attenuating
 * hit (1 = opaque self, 2 = other); bit 2 records any opaque external blocker. */
uint hwrt_shadow_event(float3 transmission, bool self_hit, bool opaque_eligible)
{
  if (min(transmission.x, min(transmission.y, transmission.z)) >= 1.0f - 1.0e-5f) {
    return 0u;
  }
  bool opaque = opaque_eligible && max(transmission.x, max(transmission.y, transmission.z)) == 0.0f;
  return (opaque && self_hit ? 1u : 2u) | (opaque && !self_hit ? 4u : 0u);
}

uint hwrt_shadow_append(uint first, uint next)
{
  return ((first & 3u) != 0u ? (first & 3u) : (next & 3u)) | ((first | next) & 4u);
}
