/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "gpu_shader_material_principled_shared.glsl"

[[node]]
void node_custom_npr_surface(float4 direct_shading,
                             float4 diffuse_color,
                             float indirect_diffuse,
                             float4 specular_color,
                             float roughness,
                             float indirect_reflection,
                             float transmission,
                             float4 transmission_color,
                             float transmission_roughness,
                             float ior,
                             float3 N,
                             float alpha,
                             float weight,
                             float transmission_mode,
                             [[resource_table]] KernelGlobals &kg,
                             ShadingData &sd,
                             Closure &result)
{
  result = Closure(0);

  float a = saturate(alpha);
  float base_w = max(weight, 0.0f);
  float w = base_w * a;
  float trans = saturate(transmission);
  float ind_diff = max(indirect_diffuse, 0.0f);
  float ind_refl = max(indirect_reflection, 0.0f);
  float r_spec = saturate(roughness);
  float r_trans = saturate(transmission_roughness);
  float ior_v = max(ior, 1.0f);

  float3 fallback_n = (dot(sd.N, sd.N) > 1e-12f) ? normalize(sd.N) : sd.Ng;
  float3 surf_n = (dot(N, N) > 1e-12f) ? normalize(N) : fallback_n;

  float3 direct_rad = max(direct_shading.rgb, float3(0.0f));
  float3 diff_col = max(diffuse_color.rgb, float3(0.0f));
  float3 spec_col = max(specular_color.rgb, float3(0.0f));
  float3 trans_col = max(transmission_color.rgb, float3(0.0f));
  int tmode = int(transmission_mode + 0.5f);

#ifdef MAT_BAKE_COLOR
#  ifdef MAT_PT_SURFACE
  sd.pt_surface_params += float3(r_spec, 0.0f, trans) * base_w;
#  endif
  bake_color_principled_begin(sd, diff_col, base_w);
#endif

  ClosureTransparency transparent;
  transparent.transmittance = float3(1.0f - a) * base_w;
  transparent.holdout = 0.0f;
  closure_eval(kg, sd, transparent);

  if (w > 0.0f) {
    if (tmode == 2) {
      /* Translucent uses a separate G-buffer bin from Diffuse. */
      if (reduce_max(diff_col) * (1.0f - trans) > 0.0f || reduce_max(direct_rad) > 0.0f) {
        ClosureDiffuse diff_cl;
        diff_cl.N = surf_n;
        diff_cl.color = diff_col * (1.0f - trans) * w;
        closure_eval_npr(kg, sd, diff_cl, float3(0.0f), direct_rad * w, ind_diff);
      }
      if (trans > 0.0f && reduce_max(trans_col) > 0.0f) {
        ClosureTranslucent trans_cl;
        trans_cl.N = surf_n;
        trans_cl.color = trans_col * trans * w;
        closure_eval_npr(kg, sd, trans_cl, float3(0.0f), 1.0f);
      }
    }
    else {
      float diff_share = 1.0f - trans;
      if (diff_share > 1e-4f && (reduce_max(diff_col) > 0.0f || reduce_max(direct_rad) > 0.0f)) {
        ClosureDiffuse diff_cl;
        diff_cl.N = surf_n;
        diff_cl.color = diff_col * diff_share * w;
        closure_eval_npr(kg, sd, diff_cl, float3(0.0f), direct_rad * diff_share * w, ind_diff);
      }
      if (trans > 0.0f && (reduce_max(trans_col) > 0.0f || reduce_max(direct_rad) > 0.0f)) {
        if (tmode == 1) {
          ClosureThinRefraction refract;
          refract.N = surf_n;
          refract.roughness = thin_glass_transmission_roughness(r_trans, ior_v);
          refract.color = trans_col * trans * w;
          closure_eval_npr(kg, sd, refract, direct_rad * trans * w, 1.0f);
        }
        else {
          ClosureRefraction refract;
          refract.N = surf_n;
          refract.roughness = r_trans;
          refract.ior = ior_v;
          refract.color = trans_col * trans * w;
          closure_eval_npr(kg, sd, refract, direct_rad * trans * w, 1.0f);
        }
      }
    }

    if (ind_refl > 0.0f && reduce_max(spec_col) > 0.0f) {
      ClosureReflection refl;
      refl.N = surf_n;
      refl.roughness = r_spec;
      float refl_ind_w = ind_refl;
      /* PT combines glass reflection and refraction into one specular signal. Apply even
       * HDR gains before tracing so they cannot scale transmission. Translucency uses
       * the diffuse signal and keeps its separate indirect gain above unity. */
      if (trans > 0.0f && (tmode != 2 || ind_refl <= 1.0f)) {
        refl.color = spec_col * (ind_refl * w);
        refl_ind_w = 1.0f;
      }
      else {
        refl.color = spec_col * w;
      }
      closure_eval_npr(kg, sd, refl, float3(0.0f), float3(0.0f), 0.0f, float3(0.0f), refl_ind_w);
    }
  }

#ifdef MAT_BAKE_COLOR
  bake_color_principled_end(sd);
#endif
}
