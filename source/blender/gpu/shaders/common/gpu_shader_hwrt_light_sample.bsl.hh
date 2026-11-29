/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* Pure sampling functions shared by material shaders and raw Vulkan ray-query kernels. */
float2 hwrt_shadow_random(uint2 pixel, int sample_index, int light, float4 film_sample)
{
  uint4 v = uint4(pixel, uint(sample_index), uint(light)) ^ floatBitsToUint(film_sample);
  v = v * 1664525u + 1013904223u;
  v.x += v.y * v.w;
  v.y += v.z * v.x;
  v.z += v.x * v.y;
  v.w += v.y * v.z;
  v ^= v >> 16u;
  v.x += v.y * v.w;
  v.y += v.z * v.x;
  return float2(v.xy >> 8u) * (1.0f / 16777216.0f);
}

float3 hwrt_shadow_disk_offset(float3 direction, float2 disk)
{
  float3 helper = abs(direction.z) < 0.999f ? float3(0, 0, 1) : float3(0, 1, 0);
  float3 right = normalize(cross(helper, direction));
  return right * disk.x + normalize(cross(direction, right)) * disk.y;
}

float3 hwrt_shadow_sun_direction(float3 direction, float angle, float2 random_sample,
                                 int sample_index, int sample_count)
{
  if (angle <= 1.0e-6f) {
    return direction;
  }
  float radius = sqrt((float(sample_index) + random_sample.x) / float(sample_count));
  float phi = 6.28318530718f * fract(random_sample.y + 0.61803398875f * float(sample_index));
  float2 disk = float2(cos(phi), sin(phi)) * (radius * tan(angle));
  return normalize(direction + hwrt_shadow_disk_offset(direction, disk));
}

float3 hwrt_shadow_local_target(float3 center, float3 receiver, float radius,
                                bool area, bool rectangle, bool sphere,
                                float3 axis_x, float3 axis_y, float2 half_size, float2 random_sample)
{
  float phi = (random_sample.y - 0.5f) * 6.28318530718f;
  float2 disk = float2(cos(phi), sin(phi)) * sqrt(random_sample.x);
  if (area) {
    float2 offset = (rectangle ? random_sample * 2.0f - 1.0f : disk) * half_size;
    return center + axis_x * offset.x + axis_y * offset.y;
  }
  float3 delta = center - receiver;
  float distance_to_light = length(delta);
  if (distance_to_light <= 1.0e-5f || radius <= 1.0e-6f) {
    return center;
  }
  if (sphere) {
    radius *= inversesqrt(max(1.0e-8f, 1.0f - (radius * radius) /
                                           max(distance_to_light * distance_to_light, 1.0e-8f)));
  }
  return center + hwrt_shadow_disk_offset(delta / distance_to_light, disk * radius);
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
