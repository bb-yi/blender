/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Based on Frostbite Unified Volumetric.
 * https://www.ea.com/frostbite/news/physically-based-unified-volumetric-rendering-in-frostbite */

/* Store volumetric properties into the froxel textures. */

#pragma once

#include "eevee_volume_lib.bsl.hh"

/* Needed includes for shader nodes. */
#include "draw_volume.bsl.hh"
#include "eevee_attributes_volume_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_occupancy_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"

namespace eevee {

struct VolumeProperties {
  float3 scattering;
  float3 absorption;
  float3 emission;
  float anisotropy;
  float4 phase_moments;
};

struct SurfVolume {
  [[compilation_constant]] bool is_homogenous;
  [[compilation_constant]] bool is_world;

  [[resource_table]] draw::Volume volume;

  [[sampler(VOLUME_SCATTERING_TEX_SLOT)]] sampler3D detail_direct_tx;
  [[sampler(VOLUME_TRANSMITTANCE_TEX_SLOT)]] sampler3D detail_indirect_tx;
  [[sampler(VOLUME_LIGHT_WEIGHT_TEX_SLOT)]] sampler3D detail_weight_tx;
  [[sampler(VOLUME_MULTIPLE_TEX_SLOT)]] sampler3D detail_multiple_tx;
  [[sampler(VOLUME_DIFFUSION_TEX_SLOT)]] sampler3D detail_diffusion_tx;

  [[image(VOLUME_OCCUPANCY_SLOT, read, UINT_32)]] uimage3DAtomic occupancy_img;

  [[image(
      VOLUME_PROP_SCATTERING_IMG_SLOT, read_write, UFLOAT_11_11_10)]] image3D out_scattering_img;
  [[image(
      VOLUME_PROP_EXTINCTION_IMG_SLOT, read_write, UFLOAT_11_11_10)]] image3D out_extinction_img;
  [[image(VOLUME_PROP_EMISSION_IMG_SLOT, read_write, UFLOAT_11_11_10)]] image3D out_emissive_img;
  [[image(VOLUME_PROP_PHASE_IMG_SLOT, read_write, SFLOAT_16)]] image3D out_phase_img;
  [[image(VOLUME_PROP_PHASE_WEIGHT_IMG_SLOT, read_write, SFLOAT_16)]] image3D out_phase_weight_img;

  void write_detail(const Uniform &uni, int3 froxel, VolumeProperties prop, float jitter)
  {
    float3 extinction = prop.scattering + prop.absorption;
    float3 source = prop.emission;
    if (reduce_max(prop.scattering) > 0.0f) {
      float3 uvw = volume_lighting_coord(uni, froxel, jitter);
      float valid = textureLod(detail_weight_tx, volume_lighting_slice(uvw, 0.0f, 2.0f), 0.0f).r;
      float3 direct = textureLod(detail_direct_tx, uvw, 0.0f).rgb;
      float strength = prop.phase_moments.w * safe_rcp(average(prop.scattering));
      if (strength > 0.0f && uni.uniform_buf.volumes.multiple_scattering > 0.0f) {
        float3 extra = textureLod(detail_multiple_tx, volume_lighting_slice(uvw, 1.0f, 2.0f), 0.0f).rgb;
        if (uni.uniform_buf.volumes.use_diffusion != 0 && valid > 0.0f) {
          extra += valid * volume_diffused_light(uni, detail_diffusion_tx, uvw, extra / valid);
        }
        direct += extra * volume_multiple_factor(uni, strength, prop.scattering, extinction);
      }
      source = volume_source(uni,
                             prop.scattering * safe_rcp(valid),
                             prop.emission,
                             direct,
                             textureLod(detail_indirect_tx, uvw, 0.0f).rgb);
    }
    if (!is_world) [[static_branch]] {
      if (is_zero(extinction) && is_zero(source)) {
        return;
      }
      source += imageLoadFast(out_scattering_img, froxel).rgb;
      extinction += imageLoadFast(out_extinction_img, froxel).rgb;
    }
    imageStoreFast(out_scattering_img, froxel, volume_finite_light(source).xyzz);
    imageStoreFast(out_extinction_img, froxel, volume_finite_light(extinction).xyzz);
  }

  void write_froxel(int3 froxel, VolumeProperties prop, bool hybrid, bool refine)
  {
    float2 phase = float2(prop.anisotropy, 1.0f);

    /* Do not add phase weight if there's no scattering. */
    if (all(equal(prop.scattering, float3(0.0f)))) {
      phase = float2(0.0f);
    }

    float3 extinction = refine ? prop.absorption : prop.scattering + prop.absorption;
    int3 secondary = froxel + int3(0, 0, imageSize(out_scattering_img).z);
    float weight = average(prop.scattering);

    if (!is_world) [[static_branch]] {
      /* Additive Blending. No race condition since we have a barrier between each conflicting
       * invocations. */
      float3 previous = imageLoadFast(out_scattering_img, froxel).rgb;
      prop.scattering += previous;
      prop.emission += imageLoadFast(out_emissive_img, froxel).rgb;
      extinction += imageLoadFast(out_extinction_img, froxel).rgb;
      if (hybrid) {
        float4 moments = float4(imageLoadFast(out_phase_img, froxel).r,
                                imageLoadFast(out_phase_weight_img, froxel).r,
                                imageLoadFast(out_phase_img, secondary).r,
                                imageLoadFast(out_phase_weight_img, secondary).r);
        prop.phase_moments += moments * average(previous);
        weight += average(previous);
      }
      else {
        phase.x += imageLoadFast(out_phase_img, froxel).r;
        phase.y += imageLoadFast(out_phase_weight_img, froxel).r;
      }
    }

    imageStoreFast(out_scattering_img, froxel, prop.scattering.xyzz);
    imageStoreFast(out_extinction_img, froxel, extinction.xyzz);
    imageStoreFast(out_emissive_img, froxel, prop.emission.xyzz);
    if (hybrid) {
      float4 moments = prop.phase_moments * safe_rcp(weight);
      imageStoreFast(out_phase_img, froxel, moments.xxxx);
      imageStoreFast(out_phase_weight_img, froxel, moments.yyyy);
      imageStoreFast(out_phase_img, secondary, moments.zzzz);
      imageStoreFast(out_phase_weight_img, secondary, moments.wwww);
    }
    else {
      imageStoreFast(out_phase_img, froxel, phase.xxxx);
      imageStoreFast(out_phase_weight_img, froxel, phase.yyyy);
    }
  }

  VolumeProperties eval_froxel(KernelGlobals &kg,
                               ShadingData sd,
                               const Uniform &uni,
                               const ViewMatrices view,
                               const ObjectMatrices obj,
                               const ObjectInfos ob_infos,
                               int3 froxel,
                               float jitter)
  {
    float3 uvw = volume_sample_coord(uni, froxel, jitter);

    float3 vP = volume_jitter_to_view(uni, view, uvw);
    float3 wP = view.point_view_to_world(vP);
    float3 lP = obj.point_world_to_object(wP);
    /* Compute Original Coordinate (ORCO). */
    float3 lP_orco = lP * ob_infos.orco_mul + ob_infos.orco_add;

    sd.P = wP;
    sd.N = float3(0.0f);
    sd.Ng = float3(0.0f);
    sd.ray_length = distance(sd.P, view.position());

    VolumePoint volume_pt;
    volume_pt.lP = lP;
    volume_pt.orco_default = lP_orco;
    for (int i = 0; i < 16 /* DRW_GRID_PER_VOLUME_MAX */; i++) [[unroll]] {
      volume_pt.grid_co[i] = transform_point(volume.drw_volume.grids_xform[i], lP);
    }

    attrib_load(volume_pt);

    nodetree_volume(kg, sd);

    sd.volume_scattering *= volume.drw_volume.density_scale;
    sd.volume_absorption *= volume.drw_volume.density_scale;
    sd.emission *= volume.drw_volume.density_scale;

    VolumeProperties prop;
    prop.scattering = sd.volume_scattering;
    prop.absorption = sd.volume_absorption;
    prop.emission = sd.emission;
    prop.anisotropy = sd.volume_anisotropy;
    prop.phase_moments = sd.volume_phase_moments * volume.drw_volume.density_scale;
    return prop;
  }
};

/* Note: Only the front fragments have to be invoked. */
[[fragment]] [[early_fragment_tests]] [[texture_atomic]]
void surf_volume([[resource_table]] KernelGlobals &kg,
                 [[resource_table]] PipelineConstants &pipe,
                 [[resource_table]] SurfVolume &srt,
                 [[resource_table]] const Uniform &uni,
                 [[resource_table]] const draw::Model &models,
                 [[resource_table]] const draw::View &views,
                 [[resource_table]] const draw::Infos &infos,
                 [[resource_table]] const Sampling &sampling,
                 [[resource_table]] const UtilityTexture & /*util_tx*/,
                 [[in]] const VertOutCommon &interp,
                 [[in]] [[condition(is_curves)]] const VertOutCurves &curves_interp,
                 [[in]] [[condition(is_pointcloud)]] const VertOutPointcloud &ptcloud_interp,
                 [[frag_coord]] const float4 frag_co,
                 [[front_facing]] const bool front_face)
{
  int3 froxel = int3(int2(frag_co.xy), 0);
  bool detail = any(notEqual(uni.uniform_buf.volumes.tex_size, uni.uniform_buf.volumes.lighting_size));
  if (detail && !volume_in_detail_bounds(uni, froxel.xy)) {
    return;
  }
  float offset = sampling.rng_1D_get(SAMPLING_VOLUME_W);
  float jitter = volume_froxel_jitter(froxel.xy, offset);

  draw::ID id{interp.resource_id_raw};
  const uint resource_id = id.resource_id<1>();
  const ObjectMatrices obj = models.get(resource_id);
  const ObjectInfos ob_infos = infos.get(resource_id);
  const ViewMatrices view = views.get(0);

  VolumeProperties prop;

  ShadingData sd = init_globals(pipe, uni, interp, view, front_face, frag_co);
  if (pipe.is_mesh) [[static_branch]] {
    init_globals_mesh(interp, sd, float3(0.0));
  }
  else if (pipe.is_curves) [[static_branch]] {
    init_globals_curves(interp, curves_interp, sd, view);
  }
  else if (pipe.is_pointcloud) [[static_branch]] {
    init_globals_pointcloud(ptcloud_interp, sd);
  }

  if (srt.is_homogenous) [[static_branch]] {
    /* Homogenous volumes only evaluate properties at volume entrance and write the same values for
     * each froxel. */
    prop = srt.eval_froxel(kg, sd, uni, view, obj, ob_infos, froxel, jitter);
  }

  occupancy::Bits occupancy;

  if (!srt.is_world) [[static_branch]] {
    for (int j = 0; j < imageSize(srt.occupancy_img).z; j++) {
      occupancy.bits[j] = imageLoad(srt.occupancy_img, int3(froxel.xy, j)).r;
    }
  }

  int first = max(uni.uniform_buf.volumes.detail_begin, 0);
  int last = min(first + imageSize(srt.out_scattering_img).z, uni.uniform_buf.volumes.tex_size.z);
  for (int j = first / 32; j * 32 < last; j++) {
    for (int i = 0; i < 32; i++) {
      froxel.z = j * 32 + i;

      if (froxel.z < first) {
        continue;
      }
      if (froxel.z >= last) {
        break;
      }

      if (!srt.is_world) [[static_branch]] {
        if (((occupancy.bits[j] >> i) & 1u) == 0) {
          continue;
        }
      }

      if (!srt.is_homogenous) [[static_branch]] {
        /* Heterogeneous volumes evaluate properties at every froxel position. */
        prop = srt.eval_froxel(kg, sd, uni, view, obj, ob_infos, froxel, jitter);
      }
      if (detail && uni.uniform_buf.volumes.detail_begin < 0) {
        srt.write_detail(uni, froxel, prop, jitter);
      }
      else {
        srt.write_froxel(froxel - int3(0, 0, first),
                         prop,
                         uni.uniform_buf.volumes.use_hybrid != 0,
                         detail);
      }
    }
  }
}

}  // namespace eevee
