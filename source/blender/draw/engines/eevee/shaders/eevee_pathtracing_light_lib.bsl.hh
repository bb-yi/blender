/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* Light Falloff modifies the usual inverse-square law. Keep custom cutoff and node
 * fades independent so light sampling and photon tracing see the same attenuation. */
float pt_distance_attenuation(float dist,
                              float inv_sqr_influence,
                              float fade_inverse_range,
                              uint falloff_exponent,
                              float falloff_smooth)
{
  const float squared = dist * dist;
  const float factor = squared * inv_sqr_influence;
  const float fac = saturate(1.0f - factor * factor);
  float att = fac * fac;
  if (fade_inverse_range != 0.0f) {
    const float t = saturate(dist * abs(fade_inverse_range));
    const float fade = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
    att *= fade_inverse_range > 0.0f ? 1.0f - fade : fade;
  }
  if (falloff_exponent != 0u) {
    att *= falloff_exponent == 1u ? dist : squared;
  }
  if (falloff_smooth > 0.0f) {
    att *= squared / (squared + falloff_smooth);
  }
  return att;
}

/* Shared by the Slang path tracer and the ReGIR cell builder. The nearest point of a
 * bounding sphere can be at the receiver even when all emitters are far away. Use the
 * mean squared distance to the box corners to avoid starving adjacent branches. */
float pt_bvh_importance(float3 position, float4 bbox_min, float4 bbox_max)
{
  const float3 delta = 0.5f * (bbox_min.xyz + bbox_max.xyz) - position;
  const float3 extent = 0.5f * (bbox_max.xyz - bbox_min.xyz);
  return max(bbox_min.w, 0.0f) / max(dot(delta, delta) + dot(extent, extent), 1.0e-4f);
}

/* Bound the sampling probability itself. Bounding only the remap divisor would restrict
 * the random number to a subinterval while reporting the full subtree probability. */
float pt_bvh_left_probability(float left, float right)
{
  return clamp(left / (left + right), 1.0e-6f, 1.0f - 1.0e-6f);
}
