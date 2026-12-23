/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_geom_hit_eval.bsl.hh"

void hit_eval_shadow_tint(KernelGlobals &kg, ShadingData &sd, uint hit_index, float2 footprint);
void hit_eval_pt_surface(
    KernelGlobals &kg, ShadingData &sd, uint triangle, uint side, int2 local, uint pitch);

namespace eevee {

struct PTSurfaceResources {
  [[legacy_info]] ShaderCreateInfo eevee_surf_pt_surface;
};

[[fragment]] void surf_pt_surface([[resource_table]] KernelGlobals &kg,
                                  [[resource_table]] const PTSurfaceResources & /*srt*/,
                                  [[in]] const PTSurfaceInterp &interp,
                                  [[frag_coord]] const float4 frag_co)
{
  ShadingData sd = {};
  sd.frag_co = frag_co;
  const int2 local = int2(floor(frag_co.xy)) - interp.origin;
  hit_eval_pt_surface(kg, sd, interp.triangle, interp.side, local, interp.pitch);
}

struct ShadowTintResources {
  [[legacy_info]] ShaderCreateInfo eevee_surf_shadow_tint;
};

[[fragment]] void surf_shadow_tint([[resource_table]] KernelGlobals &kg,
                                   [[resource_table]] const ShadowTintResources & /*srt*/,
                                   [[in]] const ShadowTintInterp &interp,
                                   [[frag_coord]] const float4 frag_co)
{
  ShadingData sd = {};
  sd.frag_co = frag_co;
  hit_eval_shadow_tint(kg, sd, interp.hit_index, interp.footprint);
}

}  // namespace eevee
