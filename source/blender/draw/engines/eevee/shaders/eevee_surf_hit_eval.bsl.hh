/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_geom_hit_eval.bsl.hh"

void hit_eval_material(KernelGlobals &kg, ShadingData &sd, int2 texel, ThicknessMode mode);
void hit_eval_shadow_tint(KernelGlobals &kg, ShadingData &sd, uint hit_index, float2 footprint);
void hit_eval_pt_surface(KernelGlobals &kg, ShadingData &sd, uint triangle, uint side);

namespace eevee {

struct HitEvalResources {
  [[legacy_info]] ShaderCreateInfo eevee_surf_hit_eval;
};

[[fragment]] void surf_hit_eval([[resource_table]] KernelGlobals &kg,
                                [[resource_table]] const HitEvalResources & /*srt*/,
                                [[in]] const HitEvalInterp &hit_interp,
                                [[frag_coord]] const float4 frag_co)
{
  ShadingData sd = {};
  sd.frag_co = frag_co;
  sd.resource_id_raw = hit_interp.resource_id_raw;
  sd.front_facing = hit_interp.front_facing != 0;
  sd.hit_view_origin = hit_interp.view_origin;
  hit_eval_material(kg,
                    sd,
                    int2(unpackUvec2x16(hit_interp.packed_texel)),
                    ThicknessMode(kg.nt.node_tree.thickness_mode));
}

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
  hit_eval_pt_surface(kg, sd, interp.triangle, interp.side);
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
