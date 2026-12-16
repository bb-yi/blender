/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_filter_field)

float scalar_at(int2 p)
{
  int2 size = textureSize(input_tx, 0);
  float3 rgb = texelFetch(input_tx, clamp(p, int2(0), size - int2(1)), 0).rgb;
  return use_luminance ? dot(rgb, float3(0.2126f, 0.7152f, 0.0722f)) : rgb.r;
}

float2 derivative(int2 p)
{
  int2 dx = int2(radius, 0);
  int2 dy = int2(0, radius);
  float2 center = float2(scalar_at(p + dx) - scalar_at(p - dx),
                         scalar_at(p + dy) - scalar_at(p - dy));
  if (!sobel) {
    return center / (2.0f * float(radius));
  }
  float tr = scalar_at(p + dx + dy);
  float tl = scalar_at(p - dx + dy);
  float br = scalar_at(p + dx - dy);
  float bl = scalar_at(p - dx - dy);
  return (2.0f * center + float2(tr + br - tl - bl, tr + tl - br - bl)) /
         (8.0f * float(radius));
}

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(p, textureSize(input_tx, 0)))) {
    return;
  }
  float2 field;
  float strength;
  if (tensor) {
    /* The compositor stores Jxx, Jxy, Jyx, Jyy. Choose the eigenvector for the
     * smaller eigenvalue, including the degenerate vertical-edge case. */
    float4 j = texelFetch(input_tx, p, 0);
    float2 axis = float2(j.x - j.w, 2.0f * j.y);
    float gap = length(axis);
    strength = clamp(gap / max(j.x + j.w, 1e-12f), 0.0f, 1.0f);
    field = float2(0.0f);
    if (gap > 1e-12f) {
      float angle = 0.5f * atan(axis.y, axis.x);
      field = float2(-sin(angle), cos(angle));
    }
  }
  else {
    field = derivative(p);
    strength = length(field);
  }
  float2 result = scalar_output ? float2(strength, 0.0f) : field;
  imageStore(output_img, int3(p, 0), float4(result, 0.0f, 1.0f));
}
