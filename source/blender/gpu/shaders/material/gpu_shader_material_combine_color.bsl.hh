/* SPDX-FileCopyrightText: 2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_common_color_utils.bsl.hh"

[[node]]
void combine_color_rgb(float r, float g, float b, float a, float4 &col)
{
  col = float4(r, g, b, a);
}

[[node]]
void combine_color_hsv(float h, float s, float v, float a, float4 &col)
{
  hsv_to_rgb(float4(h, s, v, a), col);
}

[[node]]
void combine_color_hsl(float h, float s, float l, float a, float4 &col)
{
  hsl_to_rgb(float4(h, s, l, a), col);
}

[[node]]
void node_set_alpha(float4 color, float alpha, float4 &result)
{
  result = float4(color.rgb, alpha);
}
