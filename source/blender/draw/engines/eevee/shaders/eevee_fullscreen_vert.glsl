/* SPDX-FileCopyrightText: 2015-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_fullscreen_infos.hh"

VERTEX_SHADER_CREATE_INFO(eevee_fullscreen)

#include "draw_shader_shared.hh"
/* Types of resources declared by passes reusing this vertex shader. Metal declares every
 * resource in every stage, so they need to be defined here as well. */
#include "eevee_filter_material_shared.hh"
#include "eevee_uniform_shared.hh"
#include "gpu_shader_fullscreen.bsl.hh"

void main()
{
  fullscreen_vertex(gl_VertexID, gl_Position, screen_uv);
}
