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
 * mean squared distance to the box corners plus conservative orientation cones so
 * zero-flux/back-facing branches are downweighted without losing full support. */
float pt_bvh_importance_ex(float3 position,
                           float4 bbox_min,
                           float4 bbox_max,
                           float4 cone_axis,
                           float extra_radius)
{
  const float flux = max(bbox_min.w, 0.0f);
  if (flux <= 0.0f) {
    return 0.0f;
  }
  const float3 center = 0.5f * (bbox_min.xyz + bbox_max.xyz);
  const float3 extent = 0.5f * (bbox_max.xyz - bbox_min.xyz);
  const float3 d_vec = position - center; /* light -> shading point */
  const float d2 = dot(d_vec, d_vec);
  const float r2 = dot(extent, extent);
  const float dist_term = 1.0f / max(d2 + r2, 1.0e-4f);

  float orient = 1.0f;
  if (cone_axis.w > -0.999f && bbox_max.w > -0.999f) {
    const float d = sqrt(max(d2, 1.0e-8f));
    const float bound_r = sqrt(r2) + max(extra_radius, 0.0f);
    if (d > bound_r) {
      const float cos_theta = clamp(dot(d_vec / d, cone_axis.xyz), -1.0f, 1.0f);
      const float theta = acos(cos_theta);
      const float theta_o = acos(clamp(cone_axis.w, -1.0f, 1.0f));
      const float theta_u = asin(clamp(bound_r / d, 0.0f, 1.0f));
      const float theta_p = max(theta - theta_o - theta_u, 0.0f);
      const float theta_e = acos(clamp(bbox_max.w, -1.0f, 1.0f));
      /* Small conservative floor guarantees full support (zero bias). */
      orient = (theta_p < theta_e) ? max(cos(theta_p), 1.0e-3f) : 1.0e-4f;
    }
  }
  return flux * orient * dist_term;
}

float pt_bvh_importance(float3 position, float4 bbox_min, float4 bbox_max, float4 cone_axis)
{
  return pt_bvh_importance_ex(position, bbox_min, bbox_max, cone_axis, 0.0f);
}

/* Bound the sampling probability itself. Bounding only the remap divisor would restrict
 * the random number to a subinterval while reporting the full subtree probability. */
float pt_bvh_left_probability(float left, float right)
{
  return clamp(left / (left + right), 1.0e-6f, 1.0f - 1.0e-6f);
}
