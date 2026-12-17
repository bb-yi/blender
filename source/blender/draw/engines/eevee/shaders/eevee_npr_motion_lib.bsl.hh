/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_compat.hh"

namespace eevee::npr_motion {

/* Zero is uncovered. Store a relative source (10+10 bits), opacity (4 bits), and a
 * persistent instance fingerprint (7 bits). Long chains that exceed the relative
 * range use absolute 14-bit coordinates and three opacity bits. Their history
 * is conservative since they have no owner fingerprint. */
uint encode(int2 target, int2 source, float opacity, uint owner)
{
  int2 d = source - target + 512;
  if (all(greaterThanEqual(d, int2(0))) && all(lessThan(d, int2(1024)))) {
    uint weight = uint(round(clamp(opacity, 0.0f, 1.0f) * 15.0f));
    return weight == 0u ? 0u : uint(d.x) | (uint(d.y) << 10u) | (weight << 20u) | (owner << 24u);
  }
  uint weight = uint(round(clamp(opacity, 0.0f, 1.0f) * 7.0f));
  return weight == 0u ? 0u :
                        0x80000000u | uint(source.x) | (uint(source.y) << 14u) | (weight << 28u);
}

bool contains_texel(usampler2D map_tx, int2 origin, int2 texel)
{
  int2 p = texel - origin;
  return origin.x >= 0 && all(greaterThanEqual(p, int2(0))) &&
         all(lessThan(p, textureSize(map_tx, 0)));
}

uint load(usampler2D map_tx, int2 origin, int2 texel)
{
  if (!contains_texel(map_tx, origin, texel)) {
    return 0u;
  }
  return texelFetch(map_tx, texel - origin, 0).r;
}

int2 source_texel(uint key, int2 target)
{
  if ((key & 0x80000000u) != 0u) {
    return int2(int(key & 16383u), int((key >> 14u) & 16383u));
  }
  return target + int2(int(key & 1023u), int((key >> 10u) & 1023u)) - 512;
}

float opacity(uint key)
{
  return (key & 0x80000000u) != 0u ? float((key >> 28u) & 7u) / 7.0f :
                                     float((key >> 20u) & 15u) / 15.0f;
}

}  // namespace eevee::npr_motion
