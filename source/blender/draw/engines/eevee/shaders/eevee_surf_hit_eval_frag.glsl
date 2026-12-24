/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_surf_hit_eval_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_geom_hit_mesh)
#ifdef MAT_PT_SURFACE
FRAGMENT_SHADER_CREATE_INFO(eevee_surf_pt_surface)
#elif defined(MAT_SHADOW_TINT)
FRAGMENT_SHADER_CREATE_INFO(eevee_surf_shadow_tint)
#endif

#include "eevee_gbuffer_types.bsl.hh"
#include "eevee_hit_attr_lib.glsl"
#include "eevee_nodetree_lib.bsl.hh"
#include "gpu_shader_index_load_lib.glsl"
#include "gpu_shader_math_vector_reduce.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

/* Prototypes are not needed with the MSL wrapper class, where they are redeclarations. */
#ifndef GPU_METAL
void attrib_load(HitMeshVertex domain);
Closure nodetree_surface(KernelGlobals kg, ShadingData &sd, float closure_rand);
#endif

float4 closure_to_rgba(KernelGlobals /*kg*/, ShadingData & /*sd*/, Closure /*cl*/)
{
  return float4(0.0f);
}

float3 hit_eval_barycentric_expand(float2 barycentric_coords)
{
  /* Derivative helpers outside an edge must extrapolate the same affine field. */
  return float3(1.0f - barycentric_coords.x - barycentric_coords.y,
                barycentric_coords.x,
                barycentric_coords.y);
}

void hit_eval_init_globals(ShadingData &sd, float3 P, float3 N)
{
  [[resource_table]] const eevee::Uniform &uni = resource_table_get(eevee::Uniform);
  sd.P = P;
  sd.displacement_base = P;
  sd.forward_lighting_P = P;
  sd.Ni = sd.front_facing ? N : -N;
  sd.N = safe_normalize(sd.Ni);
  sd.ray_type = uni.pipeline_buf.ray_type;
  sd.ray_length = distance(P, sd.hit_view_origin);
  sd.thickness = Thickness::zero();
  sd.npr_diffusion_weight = 1.0f;
  /* Hit-eval replays the material on a tiny screen-space proxy triangle around the destination
   * pixel. Deriving the geometric normal from that proxy leaks the raw traced triangle plane back
   * into smooth hits, which is especially visible on reflected / refracted curved surfaces. Keep a
   * smooth-facing geometry proxy here instead of rebuilding `Ng` from the proxy triangle. */
  sd.Ng = uni.pipeline_buf.is_main_view_inverted ? -float3(sd.N) : float3(sd.N);
}

ClosureUndetermined hit_eval_closure_select_type(const ShadingData &sd,
                                                 ClosureType wanted_type)
{
  [[resource_table]] const eevee::PipelineConstants &pipe =
      resource_table_get(eevee::PipelineConstants);
  ClosureUndetermined best = closure_new(CLOSURE_NONE_ID);
  best.N = sd.N;

  float best_score = 0.0f;
  for (int i = 0; i < pipe.closure_bin_count; i++) {
    ClosureUndetermined candidate = sd.closure_get_resolved(pipe, uchar(i), 1.0f);
    if (candidate.type != wanted_type || candidate.weight() <= CLOSURE_WEIGHT_CUTOFF) {
      continue;
    }

    float score = average(abs(candidate.color));
    if (score > best_score) {
      best = candidate;
      best_score = score;
    }
  }

  return best;
}

/* PT surfaces and shadow replay use the draw buffers and the same generated node graph. */
void hit_eval_surface_at_triangle(KernelGlobals kg,
                                  ShadingData &sd,
                                  uint primitive_id,
                                  float2 barycentric_coords,
                                  float3 object_P,
                                  float3 traced_world_P,
                                  bool interpolate_position,
                                  float2 footprint)
{
  float3 barycentric = hit_eval_barycentric_expand(barycentric_coords);
  /* The shadow replay center has a zero footprint, so the derivative branch
   * below does not write this field. Keep the actual hit barycentrics as the
   * default for Geometry -> Parametric and any other node using them. */
  sd.barycentric_coords = barycentric_coords;
  const uint primitive_index = primitive_id * 3u + uint(max(hit_eval_index_start, 0));
  const uint i0 = gpu_index_load(primitive_index + 0u);
  const uint i1 = gpu_index_load(primitive_index + 1u);
  const uint i2 = gpu_index_load(primitive_index + 2u);

  const float3 pos0 = hit_attr_fetch_float3(pos, gpu_attr_0, gpu_attr_0_meta, i0);
  const float3 pos1 = hit_attr_fetch_float3(pos, gpu_attr_0, gpu_attr_0_meta, i1);
  const float3 pos2 = hit_attr_fetch_float3(pos, gpu_attr_0, gpu_attr_0_meta, i2);
  const float3 nor0 = hit_attr_fetch_float3(nor, gpu_attr_1, gpu_attr_1_meta, i0);
  const float3 nor1 = hit_attr_fetch_float3(nor, gpu_attr_1, gpu_attr_1_meta, i1);
  const float3 nor2 = hit_attr_fetch_float3(nor, gpu_attr_1, gpu_attr_1_meta, i2);

  const ObjectMatrices obj = kg.object_matrices_get(sd);
  const ObjectInfos ob_infos = kg.object_infos_get(sd);
  [[resource_table]] const eevee::Uniform &hit_uniform = resource_table_get(eevee::Uniform);
  if (any(notEqual(footprint, float2(0.0f)))) {
    const ViewMatrices view = kg.view_matrices_get(sd);
    const float4 clip0 = view.point_world_to_homogenous(obj.point_object_to_world(pos0));
    const float4 clip1 = view.point_world_to_homogenous(obj.point_object_to_world(pos1));
    const float4 clip2 = view.point_world_to_homogenous(obj.point_object_to_world(pos2));
    const float4 center = clip0 * barycentric.x + clip1 * barycentric.y + clip2 * barycentric.z;
    /* Invert the local camera projection for a one-pixel differential. Multiply
     * through by w before solving so no division by w occurs at the camera plane.
     * A point behind the eye uses the same right/up orientation as Window. */
    const float4 h = center / hit_eval_clip_denom(center);
    const float2 edge1 = (clip1.xy - clip0.xy) * h.w - h.xy * (clip1.w - clip0.w);
    const float2 edge2 = (clip2.xy - clip0.xy) * h.w - h.xy * (clip2.w - clip0.w);
    const float determinant = edge1.x * edge2.y - edge1.y * edge2.x;
    if (abs(determinant) > 1.e-6f * length(edge1) * length(edge2)) {
      const float2 pixel = footprint * (2.0f * abs(center.w) * h.w) /
                           float2(hit_uniform.uniform_buf.film.render_extent);
      const float2 delta = float2(pixel.x * edge2.y - pixel.y * edge2.x,
                                  edge1.x * pixel.y - edge1.y * pixel.x) / determinant;
      /* Edge-on triangles can remain orthogonal in screen space while one edge collapses near
       * zero length, blowing up the barycentric differential and forcing the top mip level. */
      if (max(abs(delta.x), max(abs(delta.y), abs(delta.x + delta.y))) <= 1.0f) {
        barycentric += float3(-delta.x - delta.y, delta);
        sd.barycentric_coords = barycentric.yz;
      }
    }
  }
  if (interpolate_position) {
    object_P = pos0 * barycentric.x + pos1 * barycentric.y + pos2 * barycentric.z;
  }
  float3 world_P = obj.point_object_to_world(object_P);
  if (!interpolate_position && dot(traced_world_P, traced_world_P) > 1.0e-10f) {
    world_P = traced_world_P;
    object_P = obj.point_world_to_object(traced_world_P);
  }
  float3 object_N = nor0 * barycentric.x + nor1 * barycentric.y + nor2 * barycentric.z;
  if (!(dot(object_N, object_N) > 1.0e-10f)) {
    object_N = cross(pos1 - pos0, pos2 - pos0);
  }
  hit_eval_init_globals(sd, world_P, safe_normalize(obj.normal_object_to_world(object_N)));
#ifdef MAT_SHADOW_TINT
  sd.ray_type = RAY_TYPE_SHADOW;
#endif
#if defined(MAT_SHADOW_TINT) || defined(MAT_PT_SURFACE)
  const float4 clip = kg.view_matrices_get(sd).point_world_to_homogenous(world_P);
  const float denom = hit_eval_clip_denom(clip);
  const float2 screen_xy = hit_eval_clip_to_screen_xy(clip);
  const float screen_z = (clip.w > 1.0e-5f) ? saturate((clip.z / clip.w) * 0.5f + 0.5f) : 0.0f;
  sd.frag_co = float4(screen_xy * float2(hit_uniform.uniform_buf.film.render_extent),
                      1.0f - screen_z,
                      1.0f / denom);
#endif
  HitMeshVertex domain = HitMeshVertex{
      MeshVertex{object_P, to_float3x3(obj.model_inverse),
                 object_P * ob_infos.orco_mul + ob_infos.orco_add},
      int3(i0, i1, i2),
      barycentric};
  attrib_load(domain);
  fragment_displacement(kg, sd);
  nodetree_surface(kg, sd, 0.5f);
}

#ifdef MAT_PT_SURFACE
void hit_eval_pt_surface(
    KernelGlobals kg, ShadingData &sd, uint triangle, uint side, int2 local, uint pitch)
{
  /* At pitch two, a quad evaluates one lattice point and its camera-pixel neighbors.
   * Use signed tile coordinates so helper lanes never wrap to an unrelated edge. */
  const int2 coord = local / int(pitch);
  const float2 footprint = float2(local - coord * int(pitch));
  const float2 bary = side > 1u ? float2(coord) / float(side - 1u) : float2(1.0f / 3.0f);
  sd.resource_id_raw = pt_surface_resource;
  sd.front_facing = pt_surface_face == 0u;
  sd.barycentric_coords = bary;
  sd.hit_view_origin = kg.view_matrices_get(sd).point_view_to_world(float3(0.0f));
  sd.bake_color = float3(0.0f);
  sd.bake_color_weight = 0.0f;
  sd.bake_principled_depth = 0;
  sd.pt_surface_params = float3(0.0f);
  hit_eval_surface_at_triangle(kg, sd, triangle, bary, float3(0.0f), float3(0.0f), true, footprint);
  if (any(notEqual(footprint, float2(0.0f)))) {
    return;
  }
  const uint stride = side * (side + 1u) / 2u;
  const uint row = uint(coord.y) * (2u * side + 1u - uint(coord.y)) / 2u;
  const uint face = triangle * pt_surface_sides + pt_surface_face;
  const uint index = pt_surface_offset + face * stride + row + uint(coord.x);
  /* An unlit layer has no albedo. Reuse its three halfs for the RGB transmittance, so
   * additive effects, cutouts and colored filters share the same 16-byte record. */
  const bool unlit = sd.bake_color_weight == 0.0f;
  const float3 transmittance = saturate(float3(sd.transmittance));
  const float3 color = unlit ? transmittance : saturate(bake_color_resolve(sd));
  const float3 emission = clamp(float3(sd.emission), float3(0.0f), float3(65504.0f));
  const float3 params = saturate(float3(sd.pt_surface_params));
  uint encoded;
  if (unlit) {
    encoded = 0x40000000u;
  }
  else if (reduce_max(transmittance) > 0.0f) {
    const uint3 p = uint3(params * 255.0f + 0.5f);
    encoded = 0x80000000u | p.x | (p.y << 8u) | (p.z << 16u) |
              (uint(average(transmittance) * 127.0f + 0.5f) << 24u);
  }
  else {
    const uint3 p = uint3(params * 1023.0f + 0.5f);
    encoded = p.x | (p.y << 10u) | (p.z << 20u);
  }
  pt_surface_samples[index] = uint4(packHalf2x16(color.xy),
                                    packHalf2x16(float2(color.z, emission.x)),
                                    packHalf2x16(emission.yz),
                                    encoded);
}
#elif defined(MAT_SHADOW_TINT)
void hit_eval_shadow_tint(KernelGlobals kg, ShadingData &sd, uint hit_index, float2 footprint)
{
  const HardwareShadowTintHit hit = shadow_tint_hits[hit_index];
  /* The direct order includes rays that were fully blocked later in the walk. */
  if (shadow_tint_rays[hit.identity.z >> 2u].range.x == 0u) {
    return;
  }
  sd.resource_id_raw = shadow_tint_entries[hit.identity.x].y;
  sd.front_facing = (hit.identity.z & SHADOW_TINT_HIT_FRONT_FACING) != 0u;
  sd.hit_view_origin = hit.origin.xyz;
  hit_eval_surface_at_triangle(
      kg, sd, hit.identity.y, hit.barycentric.xy, float3(0.0f), float3(0.0f), true, footprint);

  ClosureUndetermined transmission = hit_eval_closure_select_type(
      sd, CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID);
  if (transmission.type == CLOSURE_NONE_ID) {
    transmission = hit_eval_closure_select_type(sd, CLOSURE_BSDF_TRANSLUCENT_ID);
  }
  if (hit.barycentric.w < 0.0f) {
    float3 visibility = saturate(float3(sd.transmittance));
    if (transmission.type != CLOSURE_NONE_ID) {
      visibility += (-1.0f - hit.barycentric.w) * transmission.color;
    }
    shadow_tint_hits[hit_index].transmission = float4(saturate(visibility), 0.0f);
    return;
  }
  float3 tint = (transmission.type == CLOSURE_NONE_ID) ?
                    float3(sd.transmittance) : transmission.color;
  if (any(isnan(tint)) || any(isinf(tint))) {
    return;
  }
  shadow_tint_hits[hit_index].transmission = float4(
      hit.barycentric.z + hit.barycentric.w * saturate(tint), 0.0f);
}
#endif
