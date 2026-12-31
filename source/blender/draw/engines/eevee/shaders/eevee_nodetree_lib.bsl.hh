/* SPDX-FileCopyrightText: 2022-2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_gsplat_lib.bsl.hh"
#include "draw_intersect.bsl.hh"
#include "draw_model.bsl.hh"
#include "draw_view.bsl.hh"
#include "draw_viewlayer.bsl.hh"
#include "draw_volume.bsl.hh"
#include "eevee_bxdf_lut_lib.bsl.hh"
#include "eevee_camera_lib.bsl.hh"
#include "eevee_fast_gi.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_light_eval.bsl.hh"
#include "eevee_light_iter.bsl.hh"
#include "eevee_material_shadow.bsl.hh"
#include "eevee_lightprobe.bsl.hh"
#include "eevee_lightprobe_plane.bsl.hh"
#include "eevee_nodetree.bsl.hh"
#include "eevee_nodetree_closures_lib.bsl.hh"
#include "eevee_pipeline.bsl.hh"
#include "eevee_ray_trace_screen_lib.bsl.hh"
#include "eevee_renderpass.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_shadow.bsl.hh"
#include "eevee_uniform.bsl.hh"
#include "eevee_utility_tx.bsl.hh"
#include "gpu_shader_codegen_lib.glsl"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

#if defined(NPR_SHADER) || defined(MAT_FILTER)
void input_aov_impl(uint hash, TextureHandle &color, TextureHandle &value);
bool TextureHandle_is_scene_depth(TextureHandle tex);
#endif

#ifdef MAT_DEFERRED_NPR
int2 npr_image_extent();
#endif

#ifdef MAT_FILTER
int2 filter_graph_output_extent();
float2 filter_pixel_position();
#  ifdef MAT_FILTER_NPR_CAPTURE
bool filter_local_passthrough();
#  endif
float3 filter_region_data();
float3 filter_input_region(int index, int2 p);
float4 filter_surface_attribute(int index);
bool TextureHandle_stores_transmittance_alpha(TextureHandle tex);
int2 filter_output_extent();
#endif

#ifdef NPR_SHADER
float4 g_combined_color;
float4 g_diffuse_color;
float4 g_diffuse_direct;
float4 g_diffuse_indirect;
float3 g_average_normal;
float4 g_specular_color;
float4 g_specular_direct;
float4 g_specular_indirect;

void npr_input_impl(TextureHandle &combined_color,
                    TextureHandle &diffuse_color,
                    TextureHandle &diffuse_direct,
                    TextureHandle &diffuse_indirect,
                    TextureHandle &specular_color,
                    TextureHandle &specular_direct,
                    TextureHandle &specular_indirect,
                    TextureHandle &emission,
                    TextureHandle &position,
                    TextureHandle &normal);
void npr_refraction_impl(TextureHandle &combined_color, TextureHandle &position);
#endif


namespace eevee {

/* Resource for the raycast node implementation using screen space raytracing. */
struct Raycast {
  [[sampler(PREPASS_NORMAL_TEX_SLOT)]] sampler2D prepass_normal_tx;
  [[sampler(RAYCAST_DEPTH_TEX_SLOT)]] sampler2D raycast_depth_tx;
  [[sampler(OBJECT_ID_TEX_SLOT)]] usampler2D object_id_tx;
};

}

struct LightAccumulation {
  packed_float3 diffuse_light;
  packed_float3 diffuse_color;
  packed_float3 glossy_light;
  packed_float3 glossy_color;
  packed_float3 transmission_light;
  packed_float3 transmission_color;
  int light_accumulation_count;
};

struct ShadingData {
#ifdef MAT_MESH_DECAL
  packed_float3 decal_receiver_P;
  packed_float3 decal_receiver_N;
#  ifdef MAT_ORTHO_DECAL
  float decal_projected_depth;
  float decal_fade;
#  endif
#endif
#if defined(MAT_DECAL) || defined(MAT_MESH_DECAL)
  packed_float3 decal_scene_color;
#endif
#ifdef MAT_DECAL
  packed_float3 decal_uvw;
  packed_float4 decal_tangent;
  float decal_screen_size;
  float decal_surface_edge_distance;
#endif
#if defined(MAT_DECAL) || defined(MAT_ORTHO_DECAL)
  packed_float3 decal_direction;
#endif
  /** Fragment coordinate. */
  float4 frag_co;
  /** World position. */
  packed_float3 P;
  /** Surface Normal. Normalized, overridden by bump displacement. */
  packed_float3 N;
  /** Raw interpolated normal (non-normalized) data. */
  packed_float3 Ni;
  /** Geometric Normal. */
  packed_float3 Ng;
  /** Curve Tangent Space. */
  packed_float3 curve_T, curve_B, curve_N;
  /** Barycentric coordinates. */
  packed_float2 barycentric_coords;
  packed_float3 barycentric_dists;
  /** Hair thickness in world space. */
  float hair_diameter;
  /** Index of the strand for per strand effects. */
  int hair_strand_id;
  /** Point-cloud infos. */
  packed_float3 point_position;
  float point_radius;
  int point_id;
  /** Ray properties (approximation). */
  float ray_depth;
  float ray_length;
  packed_float3 hit_view_origin;
  uchar ray_type;
  /** Is hair. */
  bool is_strand;
  /** Fragment front_facing value or true for other stages. */
  bool front_facing;

  LightAccumulation light_accum;

  /* NPR state is scoped to each material evaluation, not process-wide globals. */
  packed_float4 npr_diffusion;
  float npr_diffusion_weight;
  bool npr_diffusion_scope;
  packed_float3 npr_rim;
#ifdef MAT_DEFERRED_NPR
  packed_float4 npr_screen_displace;
#endif
  packed_float3 bake_color;
#ifdef MAT_PT_SURFACE
  packed_float3 pt_surface_params;
#endif
  float bake_color_weight;
  int bake_principled_depth;
  packed_float3 displacement_base;
  packed_float3 forward_lighting_P;
  float depth_offset_base_view_z;
  packed_float3 world_view_position;

  packed_float3 emission;
  packed_float3 transmittance;
  float holdout;

  packed_float3 volume_scattering;
  float volume_anisotropy;
  packed_float4 volume_phase_moments;
  packed_float3 volume_absorption;

  /* Global thickness set after nodetree_thickness evaluation. Otherwise set to 0.0f. */
  Thickness thickness;

  uint resource_id_raw;

  /* Sampled closure parameters. */
  [[capacity(closure_bin_len)]] Reservoir<ClosureUndetermined> closure_bins[3];

  bool closure_reflection_bin;

  /* Pending exact-aggregation slots so order-dependent reservoir competition never splits
   * identical additive closures (e.g. Glass 2.3 RGB-split Principled BSDFs). */
  ClosureUndetermined pending_refr;
  float pending_refr_weight;
  bool pending_refr_valid;

  ClosureUndetermined pending_refl;
  float pending_refl_weight;
  bool pending_refl_valid;

  Reservoir<ClosureUndetermined> closure_get(const eevee::PipelineConstants &pipe, uchar i) const
  {
    Reservoir<ClosureUndetermined> r = closure_bins[0];
    switch (i) {
      case 0:
        r = closure_bins[0];
        break;
      case 1:
        if (pipe.closure_bin_count > 1) [[static_branch]] {
          r = closure_bins[1];
        }
        else {
          assert(false);
        }
        break;
      case 2:
        if (pipe.closure_bin_count > 2) [[static_branch]] {
          r = closure_bins[2];
        }
        else {
          assert(false);
        }
        break;
      default:
        assert(false);
        break;
    }
    if (pipe.use_refraction) [[static_branch]] {
      if (i == 0 && pending_refr_valid) {
        r.add(pending_refr, pending_refr_weight);
      }
    }
    if (pipe.use_reflection && !pipe.use_clearcoat) [[static_branch]] {
      const uchar refl_bin = uchar(pipe.closure_bin_count - 1);
      if (i == refl_bin && pending_refl_valid) {
        r.add(pending_refl, pending_refl_weight);
      }
    }
    return r;
  }

  ClosureUndetermined closure_get_resolved(const eevee::PipelineConstants &pipe,
                                           uchar i,
                                           float additional_weight) const
  {
    Reservoir<ClosureUndetermined> r = closure_get(pipe, i);
    ClosureUndetermined cl = r.data;
    cl.color *= r.get_final_weight() * additional_weight;
    cl.npr.additive *= r.get_final_weight() * additional_weight;
    return cl;
  }
};

struct KernelGlobals {
  [[resource_table]] NodeTreeRes nt;

  [[resource_table]] draw::View view;
  [[resource_table]] draw::Model model;
  [[resource_table]] draw::Infos infos;
  [[resource_table]] draw::Attributes ob_attr;
  [[resource_table]] draw::ViewLayerAttributes vl_attr;

  [[resource_table]] eevee::PipelineConstants pipe;
  [[resource_table]] eevee::Uniform uniforms;
  [[resource_table]] eevee::Sampling sampling;

  [[resource_table]] [[condition(is_volume_pipe)]] draw::Volume volume;

  [[resource_table]] [[condition(!is_occupancy_pipe)]] UtilityTexture util_tx;

  [[resource_table]] [[condition(use_ambient_occlusion || use_hiz_data)]] eevee::HiZ hiz;

  [[resource_table]] [[condition(use_aov_output)]] eevee::RenderPassOutput renderpass_out;

  [[resource_table]] [[condition(use_raycast)]] eevee::Raycast raycast;
  [[resource_table]] [[condition(use_raycast)]] draw::ViewCulling view_culling;
  [[resource_table]] [[condition(use_hardware_raycast)]] eevee::HardwareRaycast hardware_raycast;

  [[resource_table]] [[condition(use_forward_lighting)]] eevee::LightEvalIterator light_eval;
  [[resource_table]] [[condition(use_forward_lighting || use_lightprobe_data)]]
  eevee::LightprobeRenderData lightprobes;
  [[resource_table]] [[condition(use_forward_lighting)]]
  eevee::LightprobePlaneRenderData lightprobe_planes;

  [[resource_table]] [[condition(use_forward_lighting && use_transparency || use_screenspace_info)]]
  eevee::PreviousLayerHiZ previous_layer_hiz;
  [[resource_table]] [[condition(use_forward_lighting && use_transparency || use_screenspace_info)]]
  eevee::PreviousLayerRadiance previous_layer_radiance;

  [[resource_table]] [[condition(use_lighting_nodes)]] eevee::LightRenderData lrd;
  [[resource_table]] [[condition(use_lighting_nodes)]] eevee::ShadowRenderData srd;
  [[resource_table, condition(use_material_shadow_query)]] eevee::MaterialShadowQuery material_shadow;
  [[resource_table]] eevee::LightEvalConstants light_eval_constants;
  [[resource_table]] [[condition(use_lighting_nodes && use_light_shader_texture_eval)]]
  eevee::LightShaderEvalData light_shader;

  uint resource_id_get(const ShadingData &sd)
  {
    draw::ID id{sd.resource_id_raw};
    if (pipe.is_shadow_pipe) {
      return id.resource_id<64>();
    }
    return id.resource_id<1>();
  }

  uint view_id_get(const ShadingData &sd)
  {
    draw::ID id{sd.resource_id_raw};
    if (pipe.is_shadow_pipe) {
      return id.view_id<64>();
    }
    return id.view_id<1>();
  }

  ObjectMatrices object_matrices_get(const ShadingData &sd)
  {
    return model.get(resource_id_get(sd));
  }

  ObjectInfos object_infos_get(const ShadingData &sd)
  {
    return infos.get(resource_id_get(sd));
  }

  ViewMatrices view_matrices_get(const ShadingData &sd)
  {
    return view.get(view_id_get(sd));
  }

  ViewMatrices camera_matrices_get(const ShadingData & /*sd*/)
  {
    return {.viewmat = uniforms.uniform_buf.camera.shading_viewmat,
            .viewinv = uniforms.uniform_buf.camera.shading_viewinv,
            .winmat = uniforms.uniform_buf.camera.winmat,
            .wininv = uniforms.uniform_buf.camera.wininv};
  }

  ObjectMatrices light_matrices_get(int light_index)
  {
    if (pipe.use_lighting_nodes) [[static_branch]] {
      return model.get(lrd.light_buf[light_index].resource_id);
    }
    return {};
  }
};

#if defined(NPR_SHADER) || defined(MAT_FILTER)
float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 offset, bool texel_offset);
float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex);
float4 TextureHandle_eval_uv(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 uv);
#else
float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 offset, bool texel_offset)
{
  return float4(0.0f);
}
float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex)
{
  return TextureHandle_eval(kg, sd, tex, float2(0.0f), false);
}
float4 TextureHandle_eval_uv(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 uv)
{
  return TextureHandle_eval(kg, sd, tex, uv, false);
}
#endif

uint draw_info_context_flags()
{
  [[resource_table]] const eevee::Uniform &uni = resource_table_get(eevee::Uniform);
  return uni.pipeline_buf.draw_context;
}

float2 render_info_samples()
{
#ifdef CREATE_INFO_eevee_Sampling
  [[resource_table]] const eevee::Sampling &sampling = resource_table_get(eevee::Sampling);
  return float2(float(sampling.sampling_buf.sample_index),
                float(max(sampling.sampling_buf.sample_count, 1)));
#else
  return float2(0.0f, 1.0f);
#endif
}

float3 coordinate_incoming(KernelGlobals &kg, const ShadingData &sd, float3 P)
{
  return kg.view_matrices_get(sd).world_incident_vector(P);
}

float3 lightprobe_world_sample(KernelGlobals &kg, ShadingData &sd, float3 L, float lod)
{
  if (kg.pipe.use_forward_lighting || kg.pipe.use_lightprobe_data) [[static_branch]] {
    float3 V = coordinate_incoming(kg, sd, sd.P);
    eevee::LightProbeSample probe_sample = kg.lightprobes.load(sd.frag_co.xy, sd.P, sd.Ng, V);
    return kg.lightprobes.spheres.spherical_sample_normalized_with_parallax(probe_sample, sd.P, L, lod);
  }
  return float3(0.0f);
}

void closure_weights_reset(KernelGlobals &kg, ShadingData &sd, float closure_rand)
{
  sd.closure_bins[0].reset(closure_rand);
  if (kg.pipe.closure_bin_count > 1) [[static_branch]] {
    sd.closure_bins[1].reset(closure_rand);
  }
  if (kg.pipe.closure_bin_count > 2) [[static_branch]] {
    sd.closure_bins[2].reset(closure_rand);
  }

  sd.volume_scattering = float3(0.0f);
  sd.volume_anisotropy = 0.0f;
  sd.volume_phase_moments = float4(0.0f);
  sd.volume_absorption = float3(0.0f);

  sd.emission = float3(0.0f);
  sd.npr_rim = float3(0.0f);
  sd.transmittance = float3(0.0f);
  sd.volume_scattering = float3(0.0f);
  sd.volume_absorption = float3(0.0f);
  sd.holdout = 0.0f;
  sd.closure_reflection_bin = true;
  sd.pending_refr = ClosureUndetermined{};
  sd.pending_refr_weight = 0.0f;
  sd.pending_refr_valid = false;
  sd.pending_refl = ClosureUndetermined{};
  sd.pending_refl_weight = 0.0f;
  sd.pending_refl_valid = false;

  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    sd.light_accum = LightAccumulation{};
  }
}

template<typename T> void closure_base_copy(ClosureUndetermined &cl, T in_cl)
{
  cl.color = in_cl.color;
  cl.N = in_cl.N;
  cl.type = closure_type_get(in_cl);
  cl.data = float4(0.0f);
  cl.npr = closure_npr_direct_default();
}

template void closure_base_copy<ClosureDiffuse>(ClosureUndetermined &, ClosureDiffuse);
template void closure_base_copy<ClosureSubsurface>(ClosureUndetermined &, ClosureSubsurface);
template void closure_base_copy<ClosureTranslucent>(ClosureUndetermined &, ClosureTranslucent);
template void closure_base_copy<ClosureReflection>(ClosureUndetermined &, ClosureReflection);
template void closure_base_copy<ClosureRefraction>(ClosureUndetermined &, ClosureRefraction);
template void closure_base_copy<ClosureThinRefraction>(ClosureUndetermined &,
                                                       ClosureThinRefraction);

#ifdef MAT_BAKE_COLOR

void bake_color_accumulate(ShadingData &sd, float3 color, float weight)
{
  if (weight <= 1e-5f) {
    return;
  }
  sd.bake_color += max(color, float3(0.0f)) * weight;
  sd.bake_color_weight += weight;
}

void bake_color_principled_begin(ShadingData &sd, float3 base_color, float weight)
{
  bake_color_accumulate(sd, base_color, weight);
  sd.bake_principled_depth += 1;
}

void bake_color_principled_end(ShadingData &sd)
{
  sd.bake_principled_depth = max(sd.bake_principled_depth - 1, 0);
}

bool bake_color_use_closure_accumulator(const ShadingData &sd)
{
  return sd.bake_principled_depth == 0;
}

float3 bake_color_resolve(const ShadingData &sd)
{
  return sd.bake_color;
}
#endif


bool closure_prepare_candidate(ShadingData &sd,
                               ClosureUndetermined &candidate,
                               float &sampling_weight)
{
  if (sd.npr_diffusion_weight <= 0.0f) {
    return false;
  }
  candidate.color *= sd.npr_diffusion_weight;
  candidate.npr.additive *= sd.npr_diffusion_weight;
  sampling_weight = candidate.weight();
#if defined(MAT_NPR_SURFACE_DIFFUSION) && !defined(MAT_CAPTURE) && !defined(MAT_BAKE_COLOR)
  candidate.npr.diffusion = sd.npr_diffusion;
  if (candidate.npr.diffusion.w > 0.0f && reduce_max(candidate.npr.diffusion.xyz) > 0.0f) {
    /* Dark texels still need the diffusion metadata to receive neighboring radiance. */
    sampling_weight = max(sampling_weight, sd.npr_diffusion_weight);
  }
#endif
  return sampling_weight >= 1e-6f;
}

bool closure_can_aggregate(ClosureUndetermined cl)
{
  if (cl.npr.enabled || closure_npr_policy_enabled(cl.npr.light_policy) ||
      abs(cl.npr.indirect_weight - 1.0f) > 1e-4f)
  {
    return false;
  }
#if defined(MAT_NPR_SURFACE_DIFFUSION) && !defined(MAT_CAPTURE) && !defined(MAT_BAKE_COLOR)
  if (cl.npr.diffusion.w > 0.0f) {
    return false;
  }
#endif
  if (reduce_min(cl.color) < -1e-6f) {
    return false;
  }
  return abs(cl.data.z) <= 1e-4f && abs(cl.data.w) <= 1e-4f;
}

bool closure_is_equivalent(ClosureUndetermined a, ClosureUndetermined b)
{
  if (a.type != b.type || dot(a.N, b.N) <= 0.9999f || abs(a.data.x - b.data.x) > 1e-4f) {
    return false;
  }
  if (a.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID && abs(a.data.y - b.data.y) > 1e-4f) {
    return false;
  }
  return true;
}

bool closure_has_higher_agg_priority(ClosureUndetermined cand, ClosureUndetermined cur)
{
  if (cand.data.x + 1e-4f < cur.data.x) {
    return true;
  }
  if (abs(cand.data.x - cur.data.x) <= 1e-4f &&
      cand.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID &&
      cur.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID && cand.data.y + 1e-4f < cur.data.y)
  {
    return true;
  }
  return false;
}

void closure_select(ShadingData &sd,
                    Reservoir<ClosureUndetermined> &reservoir,
                    ClosureUndetermined candidate)
{
  float sampling_weight = 0.0f;
  if (!closure_prepare_candidate(sd, candidate, sampling_weight)) {
    return;
  }
  reservoir.add(candidate, sampling_weight);
}

void closure_select_aggregated(ShadingData &sd,
                               Reservoir<ClosureUndetermined> &reservoir,
                               ClosureUndetermined &pending,
                               float &pending_weight,
                               bool &pending_valid,
                               ClosureUndetermined candidate)
{
  float sampling_weight = 0.0f;
  if (!closure_prepare_candidate(sd, candidate, sampling_weight)) {
    return;
  }
  if (!closure_can_aggregate(candidate)) {
    reservoir.add(candidate, sampling_weight);
    return;
  }
  if (!pending_valid) {
    pending = candidate;
    pending_weight = sampling_weight;
    pending_valid = true;
    return;
  }
  if (closure_is_equivalent(pending, candidate)) {
    pending.color += candidate.color;
    pending_weight += sampling_weight;
    return;
  }
  if (closure_has_higher_agg_priority(candidate, pending)) {
    reservoir.add(pending, pending_weight);
    pending = candidate;
    pending_weight = sampling_weight;
    return;
  }
  reservoir.add(candidate, sampling_weight);
}

void closure_select_diffuse(KernelGlobals &kg, ShadingData &sd, ClosureUndetermined cl)
{
  if (kg.pipe.use_diffuse) [[static_branch]] {
    if (!kg.pipe.use_clearcoat && kg.pipe.use_translucent && kg.pipe.closure_bin_count > 1)
        [[static_branch]]
    {
      /* Use second slot so we can have diffuse + translucent without noise. */
      closure_select(sd, sd.closure_bins[1], cl);
    }
    else {
      /* Either is single closure or use same bin as transmission bin. */
      closure_select(sd, sd.closure_bins[0], cl);
    }
  }
}

void closure_select_reflection(KernelGlobals &kg, ShadingData &sd, ClosureUndetermined cl)
{
  if (kg.pipe.use_reflection) [[static_branch]] {
    if (kg.pipe.use_clearcoat) [[static_branch]] {
      /* Alternate between two bins on a per closure basis.
       * Allow clearcoat layer without noise.
       * Choosing the bin with the least weight can choose a
       * different bin for the same closure and
       * produce issue with ray-tracing denoiser.
       * Always start with the second bin, this one doesn't
       * overlap with other closure. */
      if (kg.pipe.closure_bin_count == 2) [[static_branch]] {
        /* Multiple reflection closures. */
        if (sd.closure_reflection_bin) {
          closure_select(sd, sd.closure_bins[1], cl);
        }
        else {
          closure_select(sd, sd.closure_bins[0], cl);
        }
      }
      else if (kg.pipe.closure_bin_count == 3) [[static_branch]] {
        /* Multiple reflection closures and one other closure. */
        if (sd.closure_reflection_bin) {
          closure_select(sd, sd.closure_bins[2], cl);
        }
        else {
          closure_select(sd, sd.closure_bins[1], cl);
        }
      }
      else {
        /* Clearcoat should always have at least 2 bins. */
        assert(0);
      }
      sd.closure_reflection_bin = !sd.closure_reflection_bin;
    }
    else {
      if (kg.pipe.closure_bin_count == 1) [[static_branch]] {
        /* Only one reflection closure is present in the whole tree. */
        closure_select_aggregated(
            sd, sd.closure_bins[0], sd.pending_refl, sd.pending_refl_weight, sd.pending_refl_valid, cl);
      }
      else if (kg.pipe.closure_bin_count == 2) [[static_branch]] {
        /* Only one reflection and one other closure. */
        closure_select_aggregated(
            sd, sd.closure_bins[1], sd.pending_refl, sd.pending_refl_weight, sd.pending_refl_valid, cl);
      }
      else if (kg.pipe.closure_bin_count == 3) [[static_branch]] {
        /* Only one reflection and two other closures. */
        closure_select_aggregated(
            sd, sd.closure_bins[2], sd.pending_refl, sd.pending_refl_weight, sd.pending_refl_valid, cl);
      }
    }
  }

}

/* Color and additive radiance are weighted on entry, as for native 5.3 closures.
 * The multiplier is illumination and must not be multiplied by the closure weight twice. */
Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureDiffuse diffuse,
                         float3 multiplier,
                         float3 additive,
                         float indirect_weight,
                         ClosureNPRLightPolicy policy)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, diffuse.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, diffuse);
  cl.npr.multiplier = multiplier;
  cl.npr.additive = additive;
  cl.npr.indirect_weight = max(indirect_weight, 0.0f);
  cl.npr.light_policy = policy;
  cl.npr.enabled = true;
  closure_select_diffuse(kg, sd, cl);
  return Closure(0);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureDiffuse diffuse,
                         float3 multiplier,
                         float3 additive,
                         float indirect_weight)
{
  return closure_eval_npr(kg, sd, diffuse, multiplier, additive, indirect_weight,
                          closure_npr_light_policy_default());
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureDiffuse diffuse, float3 multiplier, float3 additive)
{
  return closure_eval_npr(kg, sd, diffuse, multiplier, additive, 1.0f);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureSubsurface subsurface,
                         float3 multiplier,
                         float3 additive,
                         float indirect_weight,
                         ClosureNPRLightPolicy policy)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, subsurface.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, subsurface);
  cl.data.rgb = subsurface.sss_radius;
  cl.npr.multiplier = multiplier;
  cl.npr.additive = additive;
  cl.npr.indirect_weight = max(indirect_weight, 0.0f);
  cl.npr.light_policy = policy;
  cl.npr.enabled = true;
  closure_select(sd, sd.closure_bins[0], cl);
  return Closure(0);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureSubsurface subsurface,
                         float3 multiplier,
                         float3 additive,
                         float indirect_weight)
{
  return closure_eval_npr(kg, sd, subsurface, multiplier, additive, indirect_weight,
                          closure_npr_light_policy_default());
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureSubsurface subsurface, float3 multiplier, float3 additive)
{
  return closure_eval_npr(kg, sd, subsurface, multiplier, additive, 1.0f);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureReflection reflection,
                         float3 multiplier,
                         float3 additive,
                         float anisotropy,
                         float3 tangent,
                         float indirect_weight,
                         ClosureNPRLightPolicy policy)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, reflection.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, reflection);
  tangent = closure_tangent_orthogonalize(reflection.N, tangent);
  cl.data = float4(reflection.roughness, clamp(anisotropy, 0.0f, 1.0f), closure_tangent_pack(tangent));
  cl.npr.multiplier = multiplier;
  cl.npr.additive = additive;
  cl.npr.indirect_weight = max(indirect_weight, 0.0f);
  cl.npr.light_policy = policy;
  cl.npr.enabled = true;
  closure_select_reflection(kg, sd, cl);
  return Closure(0);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureReflection reflection,
                         float3 multiplier,
                         float3 additive,
                         float anisotropy,
                         float3 tangent,
                         float indirect_weight)
{
  return closure_eval_npr(kg, sd, reflection, multiplier, additive, anisotropy, tangent, indirect_weight,
                          closure_npr_light_policy_default());
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureReflection reflection, float3 multiplier, float3 additive)
{
  return closure_eval_npr(kg, sd, reflection, multiplier, additive, 0.0f, float3(0.0f), 1.0f);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureReflection reflection,
                         float3 multiplier,
                         float3 additive,
                         float anisotropy,
                         float3 tangent)
{
  return closure_eval_npr(kg, sd, reflection, multiplier, additive, anisotropy, tangent, 1.0f);
}

void closure_npr_rim_add(KernelGlobals &kg, ShadingData &sd, float3 radiance, float weight)
{
#if defined(MAT_NPR_SURFACE_DIFFUSION) && !defined(MAT_CAPTURE) && !defined(MAT_BAKE_COLOR)
  if (sd.npr_diffusion.w > 0.0f && reduce_max(sd.npr_diffusion.xyz) > 0.0f) {
    ClosureUndetermined cl = closure_new(CLOSURE_BSDF_DIFFUSE_ID);
    cl.N = sd.N;
    cl.npr.enabled = true;
    cl.npr.indirect_weight = 0.0f;
    cl.npr.additive = radiance * weight;
    closure_select_diffuse(kg, sd, cl);
    return;
  }
#endif
  sd.npr_rim += radiance * weight * sd.npr_diffusion_weight;
}

/* Native layers inside the NPR node retain native direct-light evaluation. Their independent
 * indirect gain is metadata, not albedo and not a request to replace direct lighting. */
Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureDiffuse diffuse,
                                float indirect_weight,
                                ClosureNPRLightPolicy policy)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, diffuse.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, diffuse);
  cl.npr.indirect_weight = max(indirect_weight, 0.0f);
  cl.npr.light_policy = policy;
  closure_select_diffuse(kg, sd, cl);
  return Closure(0);
}

Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureDiffuse diffuse, float indirect_weight)
{
  return closure_eval_npr_native(kg, sd, diffuse, indirect_weight, closure_npr_light_policy_default());
}

Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureReflection reflection,
                                float indirect_weight,
                                ClosureNPRLightPolicy policy)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, reflection.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, reflection);
  cl.data = float4(reflection.roughness, 0.0f, 0.0f, 0.0f);
  cl.npr.indirect_weight = max(indirect_weight, 0.0f);
  cl.npr.light_policy = policy;
  closure_select_reflection(kg, sd, cl);
  return Closure(0);
}

Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureReflection reflection, float indirect_weight)
{
  return closure_eval_npr_native(kg, sd, reflection, indirect_weight, closure_npr_light_policy_default());
}

Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureTranslucent translucent,
                                float indirect_weight,
                                ClosureNPRLightPolicy policy)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, translucent.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, translucent);
  cl.npr.indirect_weight = max(indirect_weight, 0.0f);
  cl.npr.light_policy = policy;
  closure_select(sd, sd.closure_bins[0], cl);
  return Closure(0);
}

Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureTranslucent translucent, float indirect_weight)
{
  return closure_eval_npr_native(kg, sd, translucent, indirect_weight, closure_npr_light_policy_default());
}

Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureRefraction refraction, ClosureNPRLightPolicy policy)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, refraction.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, refraction);
  cl.data = float4(refraction.roughness, refraction.ior, 0.0f, 0.0f);
  cl.npr.light_policy = policy;
  closure_select(sd, sd.closure_bins[0], cl);
  return Closure(0);
}

Closure closure_eval_npr_native(KernelGlobals &kg, ShadingData &sd, ClosureThinRefraction refraction, ClosureNPRLightPolicy policy)
{
  ClosureUndetermined cl;
  closure_base_copy(cl, refraction);
  cl.data = float4(refraction.roughness, 0.0f, 0.0f, 0.0f);
  cl.npr.light_policy = policy;
  closure_select(sd, sd.closure_bins[0], cl);
  return Closure(0);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureTranslucent translucent,
                         float3 additive,
                         float indirect_weight)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, translucent.color, 1.0f);
  }
#endif
  if (kg.pipe.use_translucent) [[static_branch]] {
    ClosureUndetermined cl;
    closure_base_copy(cl, translucent);
    cl.npr.enabled = true;
    cl.npr.multiplier = float3(0.0f);
    cl.npr.additive = additive;
    cl.npr.indirect_weight = max(indirect_weight, 0.0f);
    cl.npr.light_policy = closure_npr_light_policy_default();
    closure_select(sd, sd.closure_bins[0], cl);
  }
  return Closure(0);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureRefraction refraction,
                         float3 additive,
                         float indirect_weight)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, refraction.color, 1.0f);
  }
#endif
  if (kg.pipe.use_refraction) [[static_branch]] {
    ClosureUndetermined cl;
    closure_base_copy(cl, refraction);
    cl.data = float4(refraction.roughness, refraction.ior, 0.0f, 0.0f);
    cl.npr.enabled = true;
    cl.npr.multiplier = float3(0.0f);
    cl.npr.additive = additive;
    cl.npr.indirect_weight = max(indirect_weight, 0.0f);
    cl.npr.light_policy = closure_npr_light_policy_default();
    closure_select(sd, sd.closure_bins[0], cl);
  }
  return Closure(0);
}

Closure closure_eval_npr(KernelGlobals &kg, ShadingData &sd, ClosureThinRefraction refraction,
                         float3 additive,
                         float indirect_weight)
{
  if (kg.pipe.use_refraction) [[static_branch]] {
    ClosureUndetermined cl;
    closure_base_copy(cl, refraction);
    cl.data = float4(refraction.roughness, 0.0f, 0.0f, 0.0f);
    cl.npr.enabled = true;
    cl.npr.multiplier = float3(0.0f);
    cl.npr.additive = additive;
    cl.npr.indirect_weight = max(indirect_weight, 0.0f);
    cl.npr.light_policy = closure_npr_light_policy_default();
    closure_select(sd, sd.closure_bins[0], cl);
  }
  return Closure(0);
}


/* Single BSDFs. */
Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureDiffuse diffuse)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, diffuse.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, diffuse);
  closure_select_diffuse(kg, sd, cl);
  return Closure(0);
}

Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureSubsurface subsurface)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, subsurface.color, 1.0f);
  }
#endif
  if (kg.pipe.use_sss) [[static_branch]] {
    ClosureUndetermined cl;
    closure_base_copy(cl, subsurface);
    cl.data.rgb = subsurface.sss_radius;
    /* Transmission Closures are always in first bin. */
    closure_select(sd, sd.closure_bins[0], cl);
  }
  return Closure(0);
}

Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureTranslucent translucent)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, translucent.color, 1.0f);
  }
#endif
  if (kg.pipe.use_translucent) [[static_branch]] {
    ClosureUndetermined cl;
    closure_base_copy(cl, translucent);
    /* Transmission Closures are always in first bin. */
    closure_select(sd, sd.closure_bins[0], cl);
  }
  return Closure(0);
}

Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureReflection reflection)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, reflection.color, 1.0f);
  }
#endif
  ClosureUndetermined cl;
  closure_base_copy(cl, reflection);
  cl.data.r = reflection.roughness;
  closure_select_reflection(kg, sd, cl);
  return Closure(0);
}

Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureRefraction refraction)
{
#ifdef MAT_BAKE_COLOR
  if (bake_color_use_closure_accumulator(sd)) {
    bake_color_accumulate(sd, refraction.color, 1.0f);
  }
#endif
  if (kg.pipe.use_refraction) [[static_branch]] {
    ClosureUndetermined cl;
    closure_base_copy(cl, refraction);
    cl.data.r = refraction.roughness;
    cl.data.g = refraction.ior;
    /* Transmission Closures are always in first bin. */
    closure_select_aggregated(
        sd, sd.closure_bins[0], sd.pending_refr, sd.pending_refr_weight, sd.pending_refr_valid, cl);
  }
  return Closure(0);
}

Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureThinRefraction refraction)
{
  if (kg.pipe.use_refraction) [[static_branch]] {
    ClosureUndetermined cl;
    closure_base_copy(cl, refraction);
    cl.data.r = refraction.roughness;
    /* Transmission Closures are always in first bin. */
    closure_select_aggregated(
        sd, sd.closure_bins[0], sd.pending_refr, sd.pending_refr_weight, sd.pending_refr_valid, cl);
  }
  return Closure(0);
}

Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureEmission emission)
{
#if defined(MAT_NPR_SURFACE_DIFFUSION) && !defined(MAT_CAPTURE) && !defined(MAT_BAKE_COLOR)
  if (sd.npr_diffusion.w > 0.0f && reduce_max(sd.npr_diffusion.xyz) > 0.0f) {
    ClosureUndetermined cl = closure_new(CLOSURE_BSDF_DIFFUSE_ID);
    cl.N = sd.N;
    cl.npr.enabled = true;
    cl.npr.indirect_weight = 0.0f;
    cl.npr.additive = emission.emission;
    closure_select_diffuse(kg, sd, cl);
    return Closure(0);
  }
#endif
  sd.emission += emission.emission * sd.npr_diffusion_weight;
  return Closure(0);
}

Closure closure_eval(KernelGlobals & /*kg*/, ShadingData &sd, ClosureTransparency transparency)
{
  sd.transmittance += transparency.transmittance * sd.npr_diffusion_weight;
  sd.holdout += transparency.holdout * sd.npr_diffusion_weight;
  return Closure(0);
}

Closure closure_eval(KernelGlobals & /*kg*/, ShadingData &sd, ClosureVolumeScatter volume_scatter)
{
  sd.volume_scattering += volume_scatter.scattering;
  sd.volume_anisotropy += volume_scatter.anisotropy;
  float4 phase = volume_scatter.phase_parameters;
  float blend = saturate(phase.z);
  float2 lobes = clamp(phase.xy, -1.0f, 1.0f) * float2(1.0f - blend, blend);
  sd.volume_phase_moments += average(volume_scatter.scattering) *
                             float4(lobes, blend, max(phase.w, 0.0f));
  return Closure(0);
}

Closure closure_eval(KernelGlobals & /*kg*/,
                     ShadingData &sd,
                     ClosureVolumeAbsorption volume_absorption)
{
  sd.volume_absorption += volume_absorption.absorption;
  return Closure(0);
}

Closure closure_eval(KernelGlobals &kg, ShadingData &sd, ClosureHair hair)
{
  ClosureDiffuse diffuse;
  diffuse.color = hair.color;
  diffuse.N = sd.N;
  if (kg.pipe.is_curves) [[static_branch]] {
    constexpr uint mask = DRAW_CONTEXT_PATH_TRACING | DRAW_CONTEXT_RENDER_TEXTURE_CAPTURE |
                          DRAW_CONTEXT_SPHERE_PROBE_CAPTURE | DRAW_CONTEXT_PLANAR_PROBE_CAPTURE;
    if ((kg.uniforms.pipeline_buf.draw_context & mask) == DRAW_CONTEXT_PATH_TRACING) {
      /* Keep the selected lobe's parameters with it through reservoir sampling. */
      ClosureUndetermined cl;
      closure_base_copy(cl, diffuse);
      cl.N = sd.curve_N;
      /* The raster normal follows the cylinder, while curve_N points toward the viewer
       * in its cross section. Their cosine is Chiang's cos(gamma_o). */
      cl.data.zw = closure_tangent_pack(closure_tangent_orthogonalize(cl.N, hair.T));
      const uint angle = uint(round(closure_tangent_angle_pack(cl) * 128.0f)) & 127u;
      const uint longitudinal = uint(round(saturate(hair.roughness.x) * 127.0f));
      /* Positive W tags a strand even at zero roughness. The diffuse reservoir carries
       * this axis independently of any decimated ray-tracing proxy. */
      cl.data = float4(saturate(hair.roughness.y), 1.0f / max(hair.ior, 1.001f),
                       saturate(dot(sd.N, sd.curve_N)), float(1u + (angle << 7u) + longitudinal));
      closure_select_diffuse(kg, sd, cl);
      return Closure(0);
    }
  }
  /* Keep the diffuse preview in raster, capture and probe passes. */
  diffuse.color = hair.preview_color;
  return closure_eval(kg, sd, diffuse);
}

/* Glass BSDF. */
Closure closure_eval(KernelGlobals &kg,
                     ShadingData &sd,
                     ClosureReflection reflection,
                     ClosureRefraction refraction)
{
  closure_eval(kg, sd, reflection);
  closure_eval(kg, sd, refraction);
  return Closure(0);
}

/* Dielectric BSDF. */
Closure closure_eval(KernelGlobals &kg,
                     ShadingData &sd,
                     ClosureDiffuse diffuse,
                     ClosureReflection reflection)
{
  closure_eval(kg, sd, diffuse);
  closure_eval(kg, sd, reflection);
  return Closure(0);
}

/* Coat BSDF. */
Closure closure_eval(KernelGlobals &kg,
                     ShadingData &sd,
                     ClosureReflection reflection,
                     ClosureReflection coat)
{
  closure_eval(kg, sd, reflection);
  closure_eval(kg, sd, coat);
  return Closure(0);
}

/* Volume BSDF. */
Closure closure_eval(KernelGlobals &kg,
                     ShadingData &sd,
                     ClosureVolumeScatter volume_scatter,
                     ClosureVolumeAbsorption volume_absorption,
                     ClosureEmission emission)
{
  closure_eval(kg, sd, volume_scatter);
  closure_eval(kg, sd, volume_absorption);
  closure_eval(kg, sd, emission);
  return Closure(0);
}

/* Specular BSDF. */
Closure closure_eval(KernelGlobals &kg,
                     ShadingData &sd,
                     ClosureDiffuse diffuse,
                     ClosureReflection reflection,
                     ClosureReflection coat)
{
  closure_eval(kg, sd, diffuse);
  closure_eval(kg, sd, reflection);
  closure_eval(kg, sd, coat);
  return Closure(0);
}

/* Principled BSDF. */
Closure closure_eval(KernelGlobals &kg,
                     ShadingData &sd,
                     ClosureDiffuse diffuse,
                     ClosureReflection reflection,
                     ClosureReflection coat,
                     ClosureRefraction refraction)
{
  closure_eval(kg, sd, diffuse);
  closure_eval(kg, sd, reflection);
  closure_eval(kg, sd, coat);
  closure_eval(kg, sd, refraction);
  return Closure(0);
}

/* NOP since we are sampling closures. */
Closure closure_add(Closure /*cl1*/, Closure /*cl2*/)
{
  return Closure(0);
}
Closure closure_mix(Closure /*cl1*/, Closure /*cl2*/, float /*fac*/)
{
  return Closure(0);
}

float ambient_occlusion_eval(const KernelGlobals &kg,
                             const ShadingData &sd,
                             float3 normal,
                             float max_distance,
                             const float inverted,
                             const float sample_count)
{
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  if (kg.pipe.use_ambient_occlusion) [[static_branch]] {
    if (!kg.pipe.is_occupancy_pipe) [[static_branch]] {
      const eevee::Sampling &samp = kg.sampling;
      const UtilityTexture &util_tx = kg.util_tx;
      const eevee::HiZ &hiz = kg.hiz;
      const eevee::Uniform &uni = kg.uniforms;
      const draw::View &views = kg.view;

      const ViewMatrices view = views.get(0);

      float3 vP = view.point_world_to_view(sd.P);
      float3 vN = view.normal_world_to_view(normal);

      float4 noise = util_tx.fetch(sd.frag_co.xy, UTIL_BLUE_NOISE_LAYER);
      noise = fract(noise + samp.rng_3D_get(SAMPLING_AO_U).xyzx);

      float result = eevee::fast_gi::eval<float>(uni,
                                                 view,
                                                 uni.raytrace_buf.fast_gi_thickness,
                                                 hiz.hiz_tx,
                                                 hiz.hiz_tx /* Dummy. */,
                                                 hiz.hiz_tx /* Dummy. */,
                                                 vP,
                                                 vN,
                                                 noise,
                                                 uni.uniform_buf.ao.pixel_size,
                                                 max_distance,
                                                 uni.uniform_buf.ao.angle_bias,
                                                 2,
                                                 int(sample_count / 2.0f),
                                                 inverted != 0.0f,
                                                 true);

      return saturate(result);
    }
  }
#endif
  return 1.0f;
}

void raycast_eval(KernelGlobals &kg,
                  const ShadingData &sd,
                  float3 position,
                  float3 direction,
                  float max_distance,
                  bool self_only,
                  bool &is_hit,
                  bool &self_hit,
                  float &hit_distance,
                  float3 &hit_position,
                  float3 &hit_normal)
{

  is_hit = false;
  self_hit = false;
  hit_distance = max_distance;
  hit_position = float3(0.0f);
  hit_normal = float3(0.0f);

  direction = normalize(direction);

  if (kg.pipe.use_raycast) [[static_branch]] {
    if (!kg.uniforms.pipeline_buf.can_raycast) {
      /* We can't ray-cast on pre-pass for ray-cast visible objects.
       * We use a UBO property to avoid compiling more shader variants. */
      return;
    }

    float3 ws_start = position;
    float3 ws_end = position + direction * max_distance;
    if (!clip_ray(ws_start,
                  ws_end,
                  direction,
                  max_distance,
                  kg.view_culling.get(0).frustum_planes.planes))
    {
      return;
    }

    {
      const eevee::Raycast &raycast = kg.raycast;
      const ViewMatrices view = kg.view.get(0);

      {
        /* Offset the start to prevent wrong intersection due to depth precision. */
        float3 vs_start = view.point_world_to_view(ws_start);
        float start_depth = view.depth_view_to_screen(vs_start.z);
        float offset_depth = uintBitsToFloat(floatBitsToUint(start_depth) + 2);
        float offset_delta = abs(view.depth_screen_to_view(offset_depth) - vs_start.z);
        ws_start += direction * offset_delta;
      }

      float noise_offset = kg.sampling.rng_1D_get(SAMPLING_RAYTRACE_W);
      float jitter = random::interleaved_gradient(sd.frag_co.xy, 1.0f, noise_offset);

      float2 hit_uv = float2(0.0f);
      uint self_id = kg.resource_id_get(sd) & uint(0xFFFF);

      float result = raytrace_screen_2(view,
                                       view.point_world_to_view(ws_start),
                                       view.point_world_to_view(ws_end),
                                       view.normal_world_to_view(direction),
                                       raycast.raycast_depth_tx,
                                       kg.uniforms.raytrace_buf,
                                       64,
                                       jitter,
                                       raycast.object_id_tx,
                                       self_only ? self_id : 0u,
                                       hit_uv);
      if (result >= 0.0f) {
        is_hit = true;
        hit_position = ws_start + direction * result;
        hit_distance = distance(position, hit_position);
        hit_normal = normalize(texture(raycast.prepass_normal_tx, hit_uv).xyz * 2.0f - 1.0f);
        int2 hit_texel = int2(hit_uv * float2(textureSize(raycast.object_id_tx, 0)));
        uint hit_id = texelFetch(raycast.object_id_tx, hit_texel, 0).x;
        self_hit = self_only || (hit_id == self_id);
      }
    }
  }
}

void hardware_raycast_eval(KernelGlobals &kg,
                           const ShadingData &sd,
                           float3 position,
                           float3 direction,
                           float max_distance,
                           bool self_only,
                           bool &is_hit,
                           bool &self_hit,
                           float &hit_distance,
                           float3 &hit_position,
                           float3 &hit_normal,
                           float4 &hit_attributes)
{
  if (kg.pipe.use_hardware_raycast) [[static_branch]] {
    kg.hardware_raycast.trace(position,
                              direction,
                              max_distance,
                              kg.resource_id_get(sd),
                              sd.P,
                              self_only,
                              is_hit,
                              self_hit,
                              hit_distance,
                              hit_position,
                              hit_normal,
                              hit_attributes);
  }
  else {
    raycast_eval(kg,
                 sd,
                 position,
                 direction,
                 max_distance,
                 self_only,
                 is_hit,
                 self_hit,
                 hit_distance,
                 hit_position,
                 hit_normal);
  }
}

float4 hardware_raycast_attribute(KernelGlobals &kg, float4 hit, int attribute_id, int &components)
{
  components = 0;
#ifdef MAT_HARDWARE_RAYCAST_ATTRIBUTES
  if (kg.pipe.use_hardware_raycast) [[static_branch]] {
    return kg.hardware_raycast.attribute(hit, uint(attribute_id), components);
  }
#endif
  return float4(0.0f);
}

float3 nodetree_displacement(KernelGlobals &kg, ShadingData &sd);
float nodetree_depth_offset(KernelGlobals &kg, ShadingData &sd);
float4 nodetree_npr(KernelGlobals &kg, ShadingData &sd);
float4 closure_to_rgba(KernelGlobals &kg, ShadingData &sd, Closure cl);

/**
 * Used for packing.
 * This is the reflection coefficient also denoted r.
 * https://en.wikipedia.org/wiki/Fresnel_equations#Complex_amplitude_reflection_and_transmission_coefficients
 */
float f0_from_ior(float eta)
{
  return (eta - 1.0f) / (eta + 1.0f);
}

/**
 * Simplified form of F_eta(eta, 1.0).
 * This is the power reflection coefficient also denoted R.
 * https://en.wikipedia.org/wiki/Fresnel_equations#Complex_amplitude_reflection_and_transmission_coefficients
 */
float F0_from_ior(float eta)
{
  return square(f0_from_ior(eta));
}
float F0_from_f0(float f0)
{
  return square(f0);
}

/**
 * Return the fresnel color from a precomputed LUT value.
 */
template<typename T> float3 F_brdf_single_scatter(float3 f0, float3 f90, T lut)
{
  return f0 * lut.scale + f90 * lut.bias;
}
template float3 F_brdf_single_scatter<eevee::lut::GGXBrdfData>(float3,
                                                               float3,
                                                               eevee::lut::GGXBrdfData);
template float3 F_brdf_single_scatter<eevee::lut::GGXBsdfData>(float3,
                                                               float3,
                                                               eevee::lut::GGXBsdfData);

/* Multi-scattering brdf approximation from
 * "A Multiple-Scattering Microfacet Model for Real-Time Image-based Lighting"
 * https://jcgt.org/published/0008/01/03/paper.pdf by Carmelo J. Fdez-Agüera. */
template<typename T> float3 F_brdf_multi_scatter(float3 f0, float3 f90, T lut)
{
  float3 FssEss = F_brdf_single_scatter(f0, f90, lut);

  float Ess = lut.scale + lut.bias;
  float Ems = 1.0f - Ess;
  float3 Favg = f0 + (f90 - f0) / 21.0f;

  /* The original paper uses `FssEss * radiance + Fms*Ems * irradiance`, but
   * "A Journey Through Implementing Multi-scattering BRDFs and Area Lights" by Steve McAuley
   * suggests to use `FssEss * radiance + Fms*Ems * radiance` which results in comparable quality.
   * We handle `radiance` outside of this function, so the result simplifies to:
   * `FssEss + Fms*Ems = FssEss * (1 + Ems*Favg / (1 - Ems*Favg)) = FssEss / (1 - Ems*Favg)`.
   * This is a simple albedo scaling very similar to the approach used by Cycles:
   * "Practical multiple scattering compensation for microfacet model". */
  return FssEss / (1.0f - Ems * Favg);
}
template float3 F_brdf_multi_scatter<eevee::lut::GGXBrdfData>(float3,
                                                              float3,
                                                              eevee::lut::GGXBrdfData);
template float3 F_brdf_multi_scatter<eevee::lut::GGXBsdfData>(float3,
                                                              float3,
                                                              eevee::lut::GGXBsdfData);

void brdf_f82_tint_lut(KernelGlobals &kg,
                       float3 F0,
                       float3 F82,
                       float cos_theta,
                       float roughness,
                       bool do_multiscatter,
                       float3 &reflectance)
{
  if (!kg.pipe.is_occupancy_pipe) [[static_branch]] {
    eevee::lut::GGXBrdfData lut = eevee::lut::GGXBrdfData::sample_utility_tx(
        kg.util_tx, cos_theta, roughness);

    reflectance = do_multiscatter ? F_brdf_multi_scatter(F0, float3(1.0f), lut) :
                                    F_brdf_single_scatter(F0, float3(1.0f), lut);

    /* Precompute the F82 term factor for the Fresnel model.
     * In the classic F82 model, the F82 input directly determines the value of the Fresnel
     * model at ~82 degrees, similar to F0 and F90.
     * With F82-Tint, on the other hand, the value at 82 degrees is the value of the classic
     * Schlick model multiplied by the tint input. Therefore, the factor follows by setting
     * `F82Tint(cosI) = FSchlick(cosI) - b*cosI*(1-cosI)^6` and `F82Tint(acos(1/7)) =
     * FSchlick(acos(1/7)) * f82_tint` and solving for `b`. */
    constexpr float f = 6.0f / 7.0f;
    constexpr float f5 = (f * f) * (f * f) * f;
    constexpr float f6 = (f * f) * (f * f) * (f * f);
    float3 F_schlick = mix(F0, float3(1.0f), f5);
    float3 b = F_schlick * (7.0f / f6) * (1.0f - F82);
    reflectance -= b * lut.metal_bias;
  }
}

/* Computes the reflectance and transmittance based on the tint (`f0`, `f90`, `transmission_tint`)
 * and the BSDF LUT. */
void bsdf_lut(KernelGlobals &kg,
              float3 F0,
              float3 F90,
              float3 transmission_tint,
              float cos_theta,
              float roughness,
              float ior,
              bool do_multiscatter,
              float3 &reflectance,
              float3 &transmittance)
{

  if (ior == 1.0f) {
    reflectance = float3(0.0f);
    transmittance = transmission_tint;
    return;
  }

  /* TODO(not_mark): strip namespaces on BSL port. */
  eevee::lut::GGXBsdfData lut = {};

  const float f0 = f0_from_ior(ior);

  if (!kg.pipe.is_occupancy_pipe) [[static_branch]] {
    if (ior > 1.0f) {
      /* Gradually increase `f90` from 0 to 1 when IOR is in the range of [1.0f, 1.33f], to avoid
       * harsh transition at `IOR == 1`. */
      if (all(equal(F90, float3(1.0f)))) {
        F90 = float3(saturate(2.33f / 0.33f * f0));
      }

      eevee::lut::GGXBrdfData brdf_lut = eevee::lut::GGXBrdfData::sample_utility_tx(
          kg.util_tx, cos_theta, roughness);
      eevee::lut::GGXBtdfGt1Data btdf_lut = eevee::lut::GGXBtdfGt1Data::sample_utility_tx(
          kg.util_tx, cos_theta, roughness, f0);

      lut.scale = brdf_lut.scale;
      lut.bias = brdf_lut.bias;
      lut.transmission_factor = btdf_lut.transmission_factor;
    }
    else {
      lut = eevee::lut::GGXBsdfData::sample_utility_tx(kg.util_tx, cos_theta, roughness, ior);
    }
  }

  reflectance = F_brdf_single_scatter(F0, F90, lut);
  transmittance = (float3(1.0f) - F0) * lut.transmission_factor * transmission_tint;

  if (do_multiscatter) {
    const float real_F0 = F0_from_f0(f0);
    const float Ess = real_F0 * lut.scale + lut.bias + (1.0f - real_F0) * lut.transmission_factor;
    const float Ems = 1.0f - Ess;
    /* Assume that the transmissive tint makes up most of the overall color if it's not zero. */
    const float3 Favg = all(equal(transmission_tint, float3(0.0f))) ? F0 + (F90 - F0) / 21.0f :
                                                                      transmission_tint;

    float3 scale = 1.0f / (1.0f - Ems * Favg);
    reflectance *= scale;
    transmittance *= scale;
  }
}

/* Computes the reflectance and transmittance based on the BSDF LUT. */
float2 bsdf_lut(
    KernelGlobals &kg, float cos_theta, float roughness, float ior, bool do_multiscatter)
{
  float F0 = F0_from_ior(ior);
  float3 color = float3(1.0f);
  float3 reflectance, transmittance;
  bsdf_lut(kg,
           float3(F0),
           color,
           color,
           cos_theta,
           roughness,
           ior,
           do_multiscatter,
           reflectance,
           transmittance);
  return float2(reflectance.r, transmittance.r);
}

float3 brdf_lut(KernelGlobals &kg,
                float3 F0,
                float3 F90,
                float cos_theta,
                float roughness,
                bool do_multiscatter)
{
  if (!kg.pipe.is_occupancy_pipe) [[static_branch]] {
    eevee::lut::GGXBrdfData lut = eevee::lut::GGXBrdfData::sample_utility_tx(
        kg.util_tx, cos_theta, roughness);

    return do_multiscatter ? F_brdf_multi_scatter(F0, F90, lut) :
                             F_brdf_single_scatter(F0, F90, lut);
  }
  return float3(0.0f);
}

/* -------------------------------------------------------------------- */
/** \name Mixed render resolution
 *
 * Callbacks image texture sampling.
 *
 * \{ */

float texture_lod_bias_get(KernelGlobals &kg)
{
  const eevee::Uniform &uni = kg.uniforms;
  return uni.uniform_buf.film.texture_lod_bias;
}

/**
 * Scale hardware derivatives depending on render resolution.
 * This is because the distance between pixels increases as we lower the resolution. The hardware
 * uses neighboring pixels to compute derivatives and thus the value increases as we lower the
 * resolution. So we compensate by scaling them back to the expected amplitude at full resolution.
 */
float derivative_scale_get(KernelGlobals &kg)
{
  const eevee::Uniform &uni = kg.uniforms;
  return 1.0f / float(uni.uniform_buf.film.scaling_factor);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Fragment Displacement
 *
 * Displacement happening in the fragment shader.
 * Can be used in conjunction with a per vertex displacement.
 *
 * \{ */

#if defined(MAT_DISPLACEMENT_BUMP) && defined(GPU_FRAGMENT_SHADER) && \
    (defined(TESS_NORMAL_GEOMETRY) || defined(MAT_DISPLACEMENT_GEOM_NORMAL))
float3 displaced_surface_normal(KernelGlobals &kg, ShadingData &sd)
{
  constexpr float filter_width = 0.1f;


  const float3 P_shading = sd.P;
  const float3 N_shading = sd.N;
  /* Same inputs as the vertex shader displacement. */
  sd.P = sd.displacement_base;
  sd.N = safe_normalize(sd.Ni);

  /* Equivalent to `dF_branch` for a vector result. */
  g_derivative_filter_width = filter_width * derivative_scale_get(kg);
  g_derivative_flag = 1;
  const float3 disp_x = nodetree_displacement(kg, sd);
  g_derivative_flag = -1;
  const float3 disp_y = nodetree_displacement(kg, sd);
  g_derivative_flag = 0;
  const float3 disp = nodetree_displacement(kg, sd);

  const float3 dPdx = gpu_dfdx(sd.P) * g_derivative_filter_width;
  const float3 dPdy = gpu_dfdy(sd.P) * g_derivative_filter_width;
  const float3 T_x = dPdx - dot(dPdx, sd.N) * sd.N;
  const float3 T_y = dPdy - dot(dPdy, sd.N) * sd.N;
  float3 Ng = cross(T_x + disp_x - disp, T_y + disp_y - disp);

  sd.P = P_shading;
  sd.N = N_shading;
  if (dot(Ng, Ng) < 1e-30f) {
    return N_shading;
  }
  /* Keep the side of the shading normal, relative to the un-displaced surface. */
  return normalize((dot(cross(T_x, T_y), N_shading) < 0.0f) ? -Ng : Ng);
}
#endif

#if defined(MAT_DISPLACEMENT_BUMP) || defined(GLSL_CPP_STUBS)
/* Return new shading normal. */
float3 displacement_bump([[maybe_unused]] KernelGlobals &kg, ShadingData &sd)
{
#if defined(GPU_FRAGMENT_SHADER) && (defined(TESS_NORMAL_GEOMETRY) || defined(MAT_DISPLACEMENT_GEOM_NORMAL))
  return displaced_surface_normal(kg, sd);
#endif
  if (!kg.pipe.is_curves) [[static_branch]] {
    /* This is the filter width for automatic displacement + bump mapping, which is fixed.
     * NOTE: keep the same as default bump node filter width. */
    constexpr float bump_filter_width = 0.1f;

    float2 dHd;
    dF_branch(dot(nodetree_displacement(kg, sd), sd.N + dF_impl(sd.N)), bump_filter_width, dHd);

    float3 dPdx = gpu_dfdx(sd.P) * derivative_scale_get(kg);
    float3 dPdy = gpu_dfdy(sd.P) * derivative_scale_get(kg);

    /* Get surface tangents from normal. */
    float3 Rx = cross(dPdy, sd.N);
    float3 Ry = cross(sd.N, dPdx);

    /* Compute surface gradient and determinant. */
    float det = dot(dPdx, Rx);

    float3 surfgrad = dHd.x * Rx + dHd.y * Ry;

    float facing = FrontFacing ? 1.0f : -1.0f;
    return normalize(bump_filter_width * abs(det) * sd.N - facing * sign(det) * surfgrad);
  }
  else {
    return sd.N;
  }
}
#endif

void fragment_displacement([[maybe_unused]] KernelGlobals &kg, [[maybe_unused]] ShadingData &sd)
{
#ifdef MAT_DISPLACEMENT_BUMP
  sd.N = displacement_bump(kg, sd);
#endif
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Coordinate implementations
 *
 * Callbacks for the texture coordinate node.
 *
 * \{ */

struct Coordinates {
  float3 camera;
  float3 screen;
  float3 reflect;
  float3 incoming;
};

#if defined(MAT_GBUFFER_WORLD_SURFACE) || defined(MAT_GBUFFER_WORLD_SKY)
float2 gbuffer_world_camera_uv(KernelGlobals &kg, const ShadingData &sd)
{
  const ViewMatrices view = kg.view_matrices_get(sd);
  const ViewMatrices camera = kg.camera_matrices_get(sd);
  const CameraData cam = kg.uniforms.uniform_buf.camera;
  const float3 plate_view_position = camera.point_world_to_view(
      view.point_view_to_world(sd.world_view_position));
  return camera.point_view_to_screen(plate_view_position).xy * cam.uv_scale + cam.uv_bias;
}
#endif

#ifdef MAT_HIT_EVAL
/* Project homogeneous clip coordinates continuously onto [0, 1]^2 using the L-infinity norm of
 * (clip.x, clip.y, clip.w). Inside the camera frustum (clip.w >= max(|clip.x|, |clip.y|)) this
 * matches standard perspective/orthographic division (clip.xy / clip.w); outside the frustum and
 * behind the camera (clip.w <= 0) it stays bounded, preserves camera right/up orientation, and
 * avoids both the clip.w == 0 pole and any clip.xy == 0 step discontinuity. */
float hit_eval_clip_denom(float4 clip)
{
  return max(max(abs(clip.x), abs(clip.y)), max(abs(clip.w), 1.0e-5f));
}

float2 hit_eval_clip_to_screen_xy(float4 clip)
{
  return (clip.xy / hit_eval_clip_denom(clip)) * 0.5f + 0.5f;
}
#endif

Coordinates coordinate_impl(KernelGlobals &kg, const ShadingData &sd, float3 P, float3 N)
{
  const ViewMatrices view = kg.view_matrices_get(sd);

  Coordinates coords = {};

  if (false /* Probe. */) {
    /* Unsupported. It would make the probe camera-dependent. */
    coords.camera = P;
    coords.screen.xy = float2(0.5f);
  }
  else {
    const eevee::Uniform &uni = kg.uniforms;
    const CameraData cam = uni.uniform_buf.camera;
    const ViewMatrices camera_matrices = kg.camera_matrices_get(sd);
#if defined(MAT_GBUFFER_WORLD_SURFACE) || defined(MAT_GBUFFER_WORLD_SKY)
    /* Sample the plate in the unjittered camera, independently of the reconstructed depth. */
    coords.screen.xy = gbuffer_world_camera_uv(kg, sd);
    coords.camera = camera_matrices.point_world_to_view(P);
#else
    if (kg.pipe.is_world) [[static_branch]] {
      coords.camera = camera_matrices.normal_world_to_view(P);
      if (is_panoramic(cam.type)) {
        coords.screen.xy = eevee::camera::uv_from_world(cam, P) * cam.uv_scale + cam.uv_bias;
      }
      else {
        if (kg.pipe.is_volume_pipe) [[static_branch]] {
          /* World volume: P is the froxel position and N is zero. */
          coords.screen.xy = view.point_world_to_screen(P).xy;
        }
        else {
          if (dot(sd.world_view_position, sd.world_view_position) > 0.0f) {
            /* World background: retain view-space position directly (handles orthographic rays
             * that share a direction while avoiding world-origin precision loss). */
            coords.screen.xy = view.point_view_to_screen(sd.world_view_position).xy;
          }
          else {
            /* World direction fallback when view position is unset (e.g. probe/cubemap capture):
             * transform P as a direction for precision when the camera is far from the origin. */
            coords.screen.xy = view.point_view_to_screen(view.normal_world_to_view(P)).xy;
          }
        }
        coords.screen.xy = coords.screen.xy * cam.uv_scale + cam.uv_bias;
      }
    }
    else {
      coords.camera = camera_matrices.point_world_to_view(P);
      if (is_panoramic(cam.type)) {
        /* Panoramic camera render through per-face sub-views.
         * Can't use `view` here because that's only one sub-view, not the camera. */
        float3 dir = P - cam.viewinv[3].xyz;
        coords.screen.xy = eevee::camera::uv_from_world(cam, dir) * cam.uv_scale + cam.uv_bias;
      }
      else {
        const ViewMatrices view = kg.view_matrices_get(sd);
#ifdef MAT_HIT_EVAL
        const float4 clip = view.point_world_to_homogenous(P);
        coords.screen.xy = hit_eval_clip_to_screen_xy(clip);
#else
        coords.screen.xy = view.point_world_to_screen(P).xy;
#endif
        coords.screen.xy = coords.screen.xy * cam.uv_scale + cam.uv_bias;
      }
    }
#endif
  }
  coords.camera.z = -coords.camera.z;

#if !defined(MAT_GBUFFER_WORLD_SURFACE) && !defined(MAT_GBUFFER_WORLD_SKY)
  if (kg.pipe.is_world) [[static_branch]] {
    coords.reflect = N;
    coords.incoming = -P;
    return coords;
  }
#endif
  coords.incoming = coordinate_incoming(kg, sd, P);
  coords.reflect = -reflect(coords.incoming, N);
  return coords;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume Attribute post
 *
 * TODO(@fclem): These implementation details should concern the DRWContext and not be a fix on
 * the engine side. But as of now, the engines are responsible for loading the attributes.
 *
 * \{ */

/* Point clouds and curves and splats are not compatible with volume grids.
 * They will fall back to their own attributes loading. */

float attr_load_temperature_post(KernelGlobals &kg, float attr)
{
  if (kg.pipe.is_volume_pipe) [[static_branch]] {
    const draw::Volume &vol = kg.volume;
    /* Bring the value into standard range without having to modify the grid values */
    attr = (attr > 0.01f) ?
               (attr * vol.drw_volume.temperature_mul + vol.drw_volume.temperature_bias) :
               0.0f;
  }
  return attr;
}
float4 attr_load_color_post(KernelGlobals &kg, float4 attr)
{
  if (kg.pipe.is_volume_pipe) [[static_branch]] {
    const draw::Volume &vol = kg.volume;
    /* Density is premultiplied for interpolation, divide it out here. */
    attr.rgb *= safe_rcp(attr.a);
    attr.rgb *= vol.drw_volume.color_mul.rgb;
    attr.a = 1.0f;
  }
  return attr;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Uniform Attributes
 *
 * TODO(@fclem): These implementation details should concern the DRWContext and not be a fix on
 * the engine side. But as of now, the engines are responsible for loading the attributes.
 *
 * \{ */

float4 attr_load_uniform(KernelGlobals &kg,
                         const ShadingData &sd,
                         float4 /*attr*/,
                         const uint attr_hash)
{
  const draw::Attributes &ob_attributes = kg.ob_attr;
  return ob_attributes.get(kg.object_infos_get(sd), attr_hash);
}

float4 node_attribute_layer_impl(KernelGlobals &kg, const uint attr_hash)
{
  const draw::ViewLayerAttributes &vl_attributes = kg.vl_attr;
  return vl_attributes.get(attr_hash);
}

void scene_time_uniforms(KernelGlobals &kg, float &seconds, float &frame, float &timeline)
{
  const eevee::Uniform &uni = kg.uniforms;

  seconds = uni.uniform_buf.scene.time;
  frame = uni.uniform_buf.scene.frame;
  timeline = uni.uniform_buf.scene.timeline;
}

void light_iter_init(KernelGlobals &kg,
                     const ShadingData &sd,
                     eevee::light::VisibleLightIterator &iter)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
    const ViewMatrices view = kg.view_matrices_get(sd);
    const float3 forward = view.forward();
    const float linear_view_z = dot(forward, sd.P) - dot(forward, view.position());
    iter.init(
        kg.lrd, sd.frag_co.xy, linear_view_z, receiver_light_set_get(kg.object_infos_get(sd)));
#endif
  }
}

bool light_iter_next(KernelGlobals &kg, eevee::light::VisibleLightIterator &iter)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
    return iter.next(kg.lrd);
#endif
  }
  return false;
}

bool light_iter_should_skip(KernelGlobals &kg, eevee::light::VisibleLightIterator &iter, float3 P)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
    return iter.should_skip(kg.lrd, P);
#endif
  }
  return true;
}

#if (defined(GPU_FRAGMENT_SHADER) && defined(SRT_CONSTANT_use_lighting_nodes)) || \
    defined(GLSL_CPP_STUBS)

#  define LIGHT_ITER_BEGIN(light_index) \
    { \
      eevee_light_VisibleLightIterator iter; \
      light_iter_init(kg, sd, iter); \
      while (light_iter_next(kg, iter)) { \
        if (light_iter_should_skip(kg, iter, sd.P)) { \
          continue; \
        } \
        light_index = iter.index;

#else

/* Avoid double definition warning (GPU_SHADER_CREATE_INFO shenanigans).  */
#  ifdef LIGHT_ITER_BEGIN
#    undef LIGHT_ITER_BEGIN
#  endif

#  define LIGHT_ITER_BEGIN(light_index) \
    { \
      if (false) {

#endif

#define LIGHT_ITER_END() \
  } \
  }

bool native_light_shader_fetch([[resource_table]] KernelGlobals &kg,
                               const ShadingData &sd,
                               int light_index,
                               float4 &result)
{
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  if (kg.pipe.use_lighting_nodes && kg.light_eval_constants.use_light_shader_texture_eval)
      [[static_branch]]
  {
    return kg.light_shader.fetch(light_index, int2(sd.frag_co.xy), result);
  }
#endif
  return false;
}

void node_light_info_impl(KernelGlobals &kg,
                          const ShadingData &sd,
                          const int light_index,
                          float4 &color,
                          float &power,
                          float3 &position)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    const eevee::LightRenderData &lrd = kg.lrd;
    const draw::Model &models = kg.model;

    LightData light = lrd.light_buf[light_index];

    float4 evaluated;
    color = native_light_shader_fetch(kg, sd, light_index, evaluated) ?
                float4(evaluated.rgb, 1.0f) :
                float4(light.color, 1.0f);
    /* Pre-divide power by PI,
     * so users get a closer match to physically correct energy by default. */
    power = light.point_power * M_1_PI;
    /* Retrieve the data from the draw manager matrix, since Sun lights object_to_world doesn't
     * store the actual position. */
    position = models.get(light.resource_id).model[3].xyz;
  }
}

void node_light_evaluation_common_impl(KernelGlobals &kg,
                                       int light_index,
                                       float3 position,
                                       float3 &direction,
                                       float &distance,
                                       float &mask)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    const eevee::LightRenderData &lrd = kg.lrd;

    LightData light = lrd.light_buf[light_index];
    const bool is_directional = (light.type == LIGHT_SUN) || (light.type == LIGHT_SUN_ORTHO);
    LightVector lv = LightVector::get(light, is_directional, position);

    direction = lv.L;
    distance = lv.dist;
    mask = light_attenuation_surface(light, is_directional, lv);
  }
}

template<bool use_diffuse>
void node_light_evaluation_impl(KernelGlobals &kg,
                                const ShadingData &sd,
                                int light_index,
                                float3 position,
                                float3 normal,
                                float roughness,
                                float &factor)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    const eevee::LightRenderData &lrd = kg.lrd;
    UtilityTexture &util_tx = kg.util_tx;

    LightData light = lrd.light_buf[light_index];
    const bool is_directional = (light.type == LIGHT_SUN) || (light.type == LIGHT_SUN_ORTHO);
    LightVector lv = LightVector::get(light, is_directional, position);
    LightShape light_shape_vertices = LightShape::get(light, lv);

    const ViewMatrices view = kg.view_matrices_get(sd);
    const float3 V = view.world_incident_vector(position);

    /* TODO(not_mark): remove, and update tests as this causes precision change. */
    eevee::LTCData ltc_data;
    if constexpr (use_diffuse) {
      ltc_data = eevee::LTCData::identity(normal, V);
    }
    else {
      ltc_data = eevee::LTCData::sample_ltc_lut(util_tx, normal, V, dot(normal, V), roughness);
    }
    factor = eevee::ltc::evaluate(util_tx.utility_tx, light, light_shape_vertices, lv, ltc_data);

    factor *= light.shape_power;
    /* Remove the base power (exposed in Light Info).
     * The goal is to get a somewhat normalized factor. */
    factor /= (light.point_power * M_1_PI);

    float4 evaluated;
    if (!is_directional && native_light_shader_fetch(kg, sd, light_index, evaluated)) {
      /* The light shader defines distance falloff. Keep the LTC angular response. */
      factor *= safe_rcp(light_point_light(light, is_directional, lv));
    }
  }
}

template void node_light_evaluation_impl<true>(
    KernelGlobals &, const ShadingData &, int, float3, float3, float, float &);

template void node_light_evaluation_impl<false>(
    KernelGlobals &, const ShadingData &, int, float3, float3, float, float &);

float material_shadow_thickness(KernelGlobals &kg, const ShadingData &sd, float thickness)
{
  if (kg.pipe.use_material_shadow_query) [[static_branch]] {
    const eevee::MaterialShadowQuery &query = kg.material_shadow;
    if (query.is_enabled() && thickness != 0.0f) {
      const eevee::LightRenderData &lights = query.lights;
      float total = 0.0f, count = 0.0f;
      float limit = abs(thickness);
      float3 position = sd.P;
#ifdef MAT_DEPTH_OFFSET_NO_LIGHTING
      position = sd.forward_lighting_P;
#endif
      float bias = min(limit * 0.001f, max(reduce_max(abs(position)) * 1.25e-6f, 1e-7f));
      float3 inside = position - sd.Ng * bias;
      for (uint index = 0u; index < lights.light_cull_buf.items_count; index++) {
        LightData light = lights.light_buf[index];
        bool directional = is_sun_light(light.type);
        if (light.hwrt_shadow_layer < 0) {
          continue;
        }
        LightVector vector = LightVector::get(light, directional, inside);
        float attenuation = light_attenuation_surface(light, directional, vector) *
                            light_attenuation_facing(light, vector.L, vector.dist, -sd.Ng, true);
        if (attenuation < LIGHT_ATTENUATION_THRESHOLD) {
          continue;
        }
        eevee::MaterialShadowTap hit = query.trace(inside, vector.L,
            directional ? limit : min(limit, vector.dist), light.shadow_set_membership,
            kg.resource_id_get(sd), false);
        float distance = hit.blocker_distance + bias;
        if (hit.visibility < 1.0f && distance > limit * 0.001f && distance < limit) {
          total += distance;
          count += 1.0f;
        }
      }
      return count > 0.0f ? sign(thickness) * min(limit, total / count) : thickness;
    }
  }
  return thickness;
}

void node_shadow_raycast_impl(KernelGlobals &kg,
                              const ShadingData &sd,
                              const int light_index,
                              float3 position,
                              float softness,
                              float surface_position,
                              float4 &color)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    color = float4(1.0f);

#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
    LightData light = kg.lrd.light_buf[light_index];

    if (kg.pipe.use_material_shadow_query) [[static_branch]] {
      const eevee::MaterialShadowQuery &query = kg.material_shadow;
      if (query.is_enabled()) {
#if defined(MAT_DEPTH_OFFSET_NO_LIGHTING) || defined(MAT_DEPTH)
        if (surface_position > 0.5f) {
          position = sd.forward_lighting_P;
        }
#endif
        if (light.hwrt_shadow_layer >= 0) {
          const bool directional = is_sun_light(light.type);
          const ObjectInfos object = kg.object_infos_get(sd);
          const float3 shadow = eevee::material_shadow_filter(
              query, kg.uniforms, kg.view, light, directional, position, sd.Ng, sd.N,
              object.shadow_terminator_normal_offset, object.shadow_terminator_geometry_offset,
              kg.resource_id_get(sd), false, 1, -1.0f, 0.0f, query.samples(), float2(0.5f),
              saturate(softness));
          color.rgb = float3(shadow.x);
        }
        return;
      }
    }
    if (light.tilemap_index == LIGHT_NO_SHADOW) {
      return;
    }

    int ray_count = kg.uniforms.uniform_buf.shadow.ray_count;
    int ray_step_count = kg.uniforms.uniform_buf.shadow.step_count;

    ObjectInfos object_infos = kg.object_infos_get(sd);

    float shadow = eevee::shadow_eval(kg.srd,
                                      light,
                                      (light.type == LIGHT_SUN) || (light.type == LIGHT_SUN_ORTHO),
                                      false,
                                      false,
                                      sd.frag_co.xy,
                                      sd.thickness,
                                      position,
                                      sd.Ng,
                                      sd.N,
                                      object_infos.shadow_terminator_normal_offset,
                                      object_infos.shadow_terminator_geometry_offset,
                                      softness,
                                      ray_count,
                                      ray_step_count);

    color.rgb = float3(shadow);
#endif
  }
}

float4 node_attribute_light_impl([[resource_table]] KernelGlobals &kg,
                                 const int light_index,
                                 uint attr_hash)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    LightData light = kg.lrd.light_buf[light_index];
    return kg.ob_attr.get(kg.infos.get(light.resource_id), attr_hash);
  }
  return float4(0.0f);
}

bool node_attribute_light_is_sun_impl(KernelGlobals &kg, const int light_index)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    LightData light = kg.lrd.light_buf[light_index];
    return is_sun_light(light.type);
  }
  return false;
}

bool node_attribute_light_is_point_impl(KernelGlobals &kg, const int light_index)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    LightData light = kg.lrd.light_buf[light_index];
    return is_point_light(light.type) && !is_spot_light(light.type);
  }
  return false;
}

bool node_attribute_light_is_spot_impl(KernelGlobals &kg, const int light_index)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    LightData light = kg.lrd.light_buf[light_index];
    return is_spot_light(light.type);
  }
  return false;
}

bool node_attribute_light_is_area_impl(KernelGlobals &kg, const int light_index)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    LightData light = kg.lrd.light_buf[light_index];
    return is_area_light(light.type);
  }
  return false;
}

float node_attribute_light_cutoff_distance_impl(KernelGlobals &kg, const int light_index)
{
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    LightData light = kg.lrd.light_buf[light_index];
    if (is_sun_light(light.type)) {
      return 1e20f;
    }
    return inversesqrt(light.local.local.influence_radius_invsqr_surface);
  }
  return 1.0f;
}

void node_light_accumulation_impl(KernelGlobals &kg,
                                  ShadingData &sd,
                                  const int light_index,
                                  float3 diffuse_light,
                                  float3 diffuse_color,
                                  float3 glossy_light,
                                  float3 glossy_color,
                                  float3 transmission_light,
                                  float3 transmission_color,
                                  float weight,
                                  int active_lobes,
                                  int explicit_color_lobes,
                                  Closure &result)
{
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  if (kg.pipe.use_lighting_nodes) [[static_branch]] {
    LightData light = kg.lrd.light_buf[light_index];
    float3 diffuse_color_weight = (active_lobes & 1) != 0 ? diffuse_color * weight : float3(0.0f);
    float3 glossy_color_weight = (active_lobes & 2) != 0 ? glossy_color * weight : float3(0.0f);
    float3 transmission_color_weight = (active_lobes & 4) != 0 ? transmission_color * weight :
                                                               float3(0.0f);
    float4 evaluated;
    if (native_light_shader_fetch(kg, sd, light_index, evaluated)) {
      diffuse_light *= evaluated.a * ((explicit_color_lobes & 1) != 0 ? float3(1.0f) : evaluated.rgb);
      glossy_light *= evaluated.a * ((explicit_color_lobes & 2) != 0 ? float3(1.0f) : evaluated.rgb);
      transmission_light *= evaluated.a *
                            ((explicit_color_lobes & 4) != 0 ? float3(1.0f) : evaluated.rgb);
    }
    sd.light_accum.diffuse_light += diffuse_color_weight * diffuse_light *
                                    light.power_factor[LIGHT_DIFFUSE];
    sd.light_accum.glossy_light += glossy_color_weight * glossy_light *
                                   light.power_factor[LIGHT_SPECULAR];
    sd.light_accum.transmission_light += transmission_color_weight * transmission_light *
                                         light.power_factor[LIGHT_TRANSMISSION];
    sd.light_accum.diffuse_color += diffuse_color_weight;
    sd.light_accum.glossy_color += glossy_color_weight;
    sd.light_accum.transmission_color += transmission_color_weight;
    sd.light_accum.light_accumulation_count++;
  }
#endif

  result = Closure(0);
}

/** \} */

void output_aov(KernelGlobals &kg,
                int2 texel,
                float4 color,
                float value,
                uint hash,
                float holdout,
                eObjectInfoFlag ob_flag,
                uint source_resource,
                float3 source_material)
{
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  if (kg.pipe.use_aov_output) [[static_branch]] {
#ifdef MAT_FILTER
  /* Filter passes render at a potentially reduced pass extent, but the render-pass buffers
   * span the full stage extent. Rescale the fragment texel so scaled filter materials write
   * their AOVs across the whole render-pass layer instead of the bottom-left corner. */
  {
    int2 pass_extent = filter_output_extent();
    if (pass_extent.x > 0 && pass_extent.y > 0) {
      int2 rp_extent = int2(imageSize(kg.renderpass_out.rp_color_img).xy);
      if (rp_extent.x > 0 && rp_extent.y > 0) {
        texel = clamp(int2(float2(texel) * (float2(rp_extent) / float2(pass_extent))),
                      int2(0),
                      rp_extent - int2(1));
      }
    }
  }
#endif

    const RenderBuffersInfoData &render_pass = kg.uniforms.uniform_buf.render_pass;

    uint total_len = render_pass.aovs.color_len + render_pass.aovs.value_len;

    /* Search hashes in uint4 packs with 4 comparisons to find the index of a matching AOV hash. */
    uint hash_index;
    for (hash_index = 0u; hash_index < AOV_MAX && hash_index < total_len; hash_index += 4u) {
      bool4 cmp_mask = equal(render_pass.aovs.hash[hash_index >> 2u], uint4(hash));
      if (any(cmp_mask)) {
        /* Left-reduce `cmp_mask` to find the index of the matching AOV hash. */
        hash_index += (cmp_mask[0] ? 0u : (cmp_mask[1] ? 1u : (cmp_mask[2] ? 2u : 3u)));
        break;
      }
    }

    /* If a candidate was found by hash, output to texture array layer. */
    if (hash_index < total_len) {
      /* Object holdout. */
      if (flag_test(ob_flag, OBJECT_HOLDOUT)) {
        holdout = 1.0f;
      }
      holdout = saturate(holdout);

      /* Value hashes are stored after color hashes, so the index tells us the AOV type. */
      bool is_value = hash_index >= uint(render_pass.aovs.color_len);
      uint aov_index = hash_index - (is_value ? render_pass.aovs.color_len : 0u);

      /* Apply holdout to relevant AOV type. */
      float4 out_aov = is_value ? float4(value) : color;
      out_aov *= 1.0f - holdout;

      eevee::RenderPassOutput &rp_out = kg.renderpass_out;
      if (is_value) {
        rp_out.store_value(texel, int(render_pass.value_len + aov_index), out_aov.r);
      }
      else {
        rp_out.store_color(texel, int(render_pass.color_len + aov_index), out_aov);
      }
#ifdef MAT_DEFERRED
      int marker_base = render_pass.line_aov_marker_layers[hash_index / 4u][hash_index % 4u];
      if (marker_base >= 0) {
        rp_out.store_color(texel,
                           marker_base,
                           float4(float(source_resource & 2047u),
                                  float((source_resource >> 11u) & 2047u),
                                  float(source_resource >> 22u),
                                  1.0f));
        rp_out.store_color(texel, marker_base + 1, float4(source_material, 1.0f));
      }
#endif
    }
  }
#endif
}

#ifndef REPEAT_BEGIN
#  define REPEAT_BEGIN(count, var) \
    for (var = 0; round(float(var)) < round(float(count)); var += 1) {
#endif

#ifndef REPEAT_END
#  define REPEAT_END() }
#endif

#if (!defined(NPR_SHADER) || !defined(GPU_FRAGMENT_SHADER)) && !defined(FOREACH_LIGHT_BEGIN)
#  define FOREACH_LIGHT_BEGIN( \
      N, out_color, out_vector, out_distance, out_attenuation, out_shadow_mask)
#  define FOREACH_LIGHT_END()
#endif
