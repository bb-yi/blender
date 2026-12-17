/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_geometry_lines_infos.hh"
FRAGMENT_SHADER_CREATE_INFO(eevee_geometry_lines_present)
#include "eevee_geometry_lines_lib.glsl"

void main()
{
  float2 line_uv = line_render_uv(screen_uv, textureSize(line_tx, 0), film_overscan);
  out_color = textureLod(line_tx, line_uv, 0.0f);
}
