/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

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
