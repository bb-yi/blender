/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_filter_vector_blur)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  int2 size = textureSize(input_tx, 0);
  if (any(greaterThanEqual(p, size))) {
    return;
  }
  float2 axis = texelFetch(field_tx, p, 0).xy;
  float2 unit = axis / max(length(axis), 1e-8f);
  float4 result = float4(0.0f);
  for (int i = 0; i < samples; i++) {
    float t = samples == 1 ? 0.0f : float(i) / float(samples - 1) - 0.5f;
    float2 uv = (float2(p) + 0.5f + t * span_pixels * unit) / float2(size);
    result += textureLod(input_tx, uv, 0.0f);
  }
  imageStore(output_img, p, result / float(samples));
}
