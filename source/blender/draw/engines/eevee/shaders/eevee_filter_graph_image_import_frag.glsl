/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_filter_graph_image_import)

void main()
{
  out_color = texelFetch(image_tx, int2(gl_FragCoord.xy), 0);
}
