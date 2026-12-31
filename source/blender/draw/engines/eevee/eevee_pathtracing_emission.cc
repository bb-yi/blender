/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "BKE_mesh.hh"
#include "BLI_hash_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_task.hh"
#include "BLI_time.hh"

#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"
#include "eevee_pathtracing_ray_flags.h"

namespace blender::eevee {

void PathTracingModule::sync_mesh_lights()
{
  const bool debug = std::getenv("EEVEE_PT_DEBUG_RESET") != nullptr;
  const double start = debug ? BLI_time_now_seconds() : 0.0;
  int builds = 0;
  int64_t requested = 0;
  /* Volume receivers can sync after emitters. Filter once, before assigning any
   * triangle budget, and retain the same candidates in the shared light tree. */
  const bool volume_nee = inst_.scene->eevee.pathtracing_cycles_alignment &&
                          inst_.volume.enabled() &&
                          (has_gpu_froxel_volumes_ || !volumes_.is_empty() ||
                           !cpu_vdb_grids_.is_empty() || !deferred_proc_volumes_.is_empty() ||
                           math::length(data_buf_.world_vol_scatter_g.xyz()) > 1e-6f);
  for (MeshLightInstance &light : mesh_light_instances_) {
    const uint visibility = instances_[light.instance_id].visibility_mask;
    if (!(visibility & (PT_RAY_DIFFUSE | PT_RAY_GLOSSY)) &&
        !(volume_nee && light.visible_volume))
    {
      continue;
    }
    ObjectGeometry &geometry = geometry_.lookup(instance_meshes_[light.instance_id]);
    if (geometry.light_triangles.is_empty()) {
      if (geometry.cpu_data_released && !geometry.is_curves && geometry.mesh != nullptr) {
        rebuild_mesh_primitives(geometry,
                                *geometry.mesh,
                                geometry.cached_totcol,
                                geometry.cached_mesh_needs_tangents,
                                false);
      }
      builds++;
      geometry.light_triangles.resize(geometry.material_triangles.size());
      for (const int slot : geometry.material_triangles.index_range()) {
        geometry.light_triangles[slot].reserve(geometry.material_triangles[slot]);
      }
      for (const int i : geometry.local_primitives.index_range()) {
        const PrimitiveRecord &prim = geometry.local_primitives[i];
        if (prim.area > 0.0f && prim.material_id < uint(geometry.light_triangles.size())) {
          auto &tris = geometry.light_triangles[prim.material_id];
          const double area = tris.is_empty() ? 0.0 : tris.last().cumulative_area;
          tris.append({area + prim.area, i});
        }
      }
    }
    double flux = 0.0;
    for (MeshLightSlot &slot : light.slots) {
      if (slot.slot < 0 || slot.slot >= geometry.light_triangles.size()) {
        slot.cumulative_flux = flux;
        continue;
      }
      const auto &tris = geometry.light_triangles[slot.slot];
      if (!tris.is_empty()) {
        flux += tris.last().cumulative_area * slot.luminance;
        light.count += uint(tris.size());
      }
      slot.cumulative_flux = flux;
    }
    requested += std::min(light.count, uint(mesh_light_budget_));
  }

  /* Divide the global cap proportionally, carrying the rounding remainder between instances. */
  const int64_t global_emissive_cap = 65536;
  int64_t remaining = std::min<int64_t>(requested, global_emissive_cap);
  emissive_lights_.resize(remaining);
  for (MeshLightInstance &light : mesh_light_instances_) {
    if (light.count == 0 || requested == 0) {
      continue;
    }
    const uint wanted = std::min(light.count, uint(mesh_light_budget_));
    light.start = uint(emissive_lights_.size() - remaining);
    light.draws = uint((remaining * wanted + requested / 2) / requested);
    remaining -= light.draws;
    requested -= wanted;
  }

  /* Workers write disjoint slices. Keep deterministic light IDs and cluster order independent
   * of the task scheduler. A collapsed transform may yield fewer records than requested. */
  threading::parallel_for(mesh_light_instances_.index_range(), 1, [&](IndexRange range) {
    for (const int i : range) {
      if (mesh_light_instances_[i].draws != 0) {
        build_mesh_light_records(mesh_light_instances_[i]);
      }
    }
  });
  uint used = 0;
  for (const MeshLightInstance &light : mesh_light_instances_) {
    if (light.draws == 0) {
      continue;
    }
    if (used < light.start) {
      std::move(emissive_lights_.begin() + light.start,
                emissive_lights_.begin() + light.start + light.draws,
                emissive_lights_.begin() + used);
    }
    cluster_mesh_lights(used, light.draws);
    used += light.draws;
  }
  emissive_lights_.resize(used);
  if (debug) {
    printf("PTDBG mesh_lights=%d emitters=%d builds=%d budget=%d cpu_ms=%.4f\n",
           int(emissive_lights_.size()),
           int(mesh_light_instances_.size()),
           builds,
           mesh_light_budget_,
           (BLI_time_now_seconds() - start) * 1000.0);
  }
}

void PathTracingModule::build_mesh_light_records(MeshLightInstance &light)
{
  const uint instance_id = light.instance_id;
  if (int(instance_id) >= instances_.size() || int(instance_id) >= instance_meshes_.size()) {
    light.draws = 0;
    return;
  }
  InstanceRecord &instance = instances_[instance_id];
  const uint vis_mask = instance.visibility_mask;
  const ObjectGeometry *geometry_ptr = geometry_.lookup_ptr(instance_meshes_[instance_id]);
  if (geometry_ptr == nullptr || geometry_ptr->mesh == nullptr) {
    light.draws = 0;
    return;
  }
  const ObjectGeometry &geometry = *geometry_ptr;
  const Mesh &mesh = *geometry.mesh;
  const Span<float3> positions = mesh.vert_positions();
  const Span<int3> corner_tris = mesh.corner_tris();
  const Span<int> corner_verts = mesh.corner_verts();
  const uint draws = light.draws;
  /* Match the inverse-transpose normal used by path hits, including mirrored instances. */
  const float orientation = math::is_negative(instance.object_to_world) ? -1.0f : 1.0f;
  uint written = 0;
  auto emit = [&](const MeshLightSlot &slot, const int index, const double weight) {
    const int3 tri = corner_tris[index];
    const float4x4 &transform = instance.object_to_world;
    const float3 v0 = math::transform_point(transform, positions[corner_verts[tri.x]]);
    const float3 e1 = math::transform_point(transform, positions[corner_verts[tri.y]]) - v0;
    const float3 e2 = math::transform_point(transform, positions[corner_verts[tri.z]]) - v0;
    const float3 normal = math::cross(e1, e2);
    const float twice_area = math::length(normal);
    if (twice_area <= 0.0f) {
      return;
    }
    /* Correct only the integration area. Both MIS directions still see the original radiance. */
    const float area = float(0.5 * twice_area * weight);
    LightRecord record = {};
    record.position_type = float4(v0, 5.0f);
    record.direction_power = float4(e1, area * float(M_PI) * slot.luminance);
    record.color_radius = float4(slot.color, area);
    record.spot_flags = float4(e2, 0.0f);
    record.area_right = float4(normal * (orientation / twice_area), 0.0f);
    record.area_up = float4(float(instance_id), float(index), 0.0f, 0.0f);
    record.influence_shadow = float4(float((vis_mask & PT_RAY_DIFFUSE) != 0),
                                     float((vis_mask & PT_RAY_GLOSSY) != 0),
                                     1.0f,
                                     float((vis_mask & PT_RAY_TRANSMISSION) != 0));
    record.volume_factor = float(light.visible_volume);
    record.light_flags = PT_LIGHT_FLAG_MESH | PT_LIGHT_FLAG_CASTS_SHADOW |
                         (light.visible_volume ? PT_LIGHT_FLAG_VOLUME : 0u) |
                         ((vis_mask & PT_RAY_DIFFUSE) ? PT_LIGHT_FLAG_SURFACE_DIFFUSE : 0u) |
                         ((vis_mask & PT_RAY_GLOSSY) ? PT_LIGHT_FLAG_SURFACE_SPECULAR : 0u);
    record.excluded_shadow_sets = light.excluded_shadow_sets;
    record.excluded_light_sets = light.excluded_light_sets;
    emissive_lights_[light.start + written++] = record;
  };
  if (draws == light.count) {
    for (const MeshLightSlot &slot : light.slots) {
      if (slot.slot < 0 || slot.slot >= geometry.light_triangles.size()) {
        continue;
      }
      for (const auto &tri : geometry.light_triangles[slot.slot]) {
        emit(slot, tri.index, 1.0);
      }
    }
  }
  else {
    /* Stratify in local flux order. A fixed seed avoids temporal flicker when transforming
     * an instance. World-space area above accounts for non-uniform scaling. */
    const double step = light.slots.last().cumulative_flux / draws;
    int slot_index = 0;
    double offset = 0.0;
    for (uint i = 0; i < draws; i++) {
      const double jitter = (double(BLI_hash_int_2d(instance_id, i)) + 0.5) / 4294967296.0;
      const double target = step * (i + jitter);
      while (light.slots[slot_index].cumulative_flux <= target &&
             slot_index + 1 < light.slots.size())
      {
        offset = light.slots[slot_index++].cumulative_flux;
      }
      const MeshLightSlot &slot = light.slots[slot_index];
      if (slot.slot < 0 || slot.slot >= geometry.light_triangles.size()) {
        continue;
      }
      const auto &tris = geometry.light_triangles[slot.slot];
      if (tris.is_empty() || slot.luminance <= 0.0) {
        continue;
      }
      const double luma = slot.luminance;
      const double area = (target - offset) / luma;
      const auto *tri = std::upper_bound(tris.begin(),
                                         tris.end(),
                                         area,
                                         [](double value, const ObjectGeometry::LightTriangle &t) {
                                           return value < t.cumulative_area;
                                         });
      const int tri_pos = int(tri == tris.end() ? tris.size() - 1 : tri - tris.begin());
      const int index = tris[tri_pos].index;
      const double prev_area = (tri_pos > 0) ? tris[tri_pos - 1].cumulative_area : 0.0;
      const double tri_area = tris[tri_pos].cumulative_area - prev_area;
      emit(slot, index, step / (luma * tri_area));
    }
  }
  /* Every positive-area triangle participates in the distribution, including those that
   * were not picked in this particular realization of the stratified sample set. */
  instance.emissive_end = written ? instance.primitive_count : 0;
  light.draws = written;
}

void PathTracingModule::cluster_mesh_lights(const uint inst_em_start, const uint inst_em_count)
{
  if (inst_em_count <= 64u) {
    for (uint k = 0u; k < inst_em_count; k++) {
      const LightRecord &tr = emissive_lights_[inst_em_start + k];
      const float3 v0 = tr.position_type.xyz();
      const float3 v1 = v0 + tr.direction_power.xyz();
      const float3 v2 = v0 + tr.spot_flags.xyz();
      emissive_light_bounds_.append(LocalLightBounds{
          math::min(v0, math::min(v1, v2)),
          math::max(v0, math::max(v1, v2)),
          (v0 + v1 + v2) * (1.0f / 3.0f),
          tr.area_right.xyz(),
          0.0f,
          float(M_PI), /* Mesh emission is two-sided: never cull back-facing triangles. */
          tr.direction_power.w,
          inst_em_start + k,
      });
    }
  }
  else {
    constexpr uint cluster_size = 64u;
    for (uint c_off = 0u; c_off < inst_em_count; c_off += cluster_size) {
      const uint cnt = std::min(cluster_size, inst_em_count - c_off);
      float3 bmin(1e30f), bmax(-1e30f), axis_sum(0.0f), em_area_sum(0.0f);
      float flux_sum = 0.0f, area_sum = 0.0f;
      for (uint k = 0u; k < cnt; k++) {
        const LightRecord &tr = emissive_lights_[inst_em_start + c_off + k];
        const float3 v0 = tr.position_type.xyz();
        const float3 v1 = v0 + tr.direction_power.xyz();
        const float3 v2 = v0 + tr.spot_flags.xyz();
        bmin = math::min(bmin, math::min(v0, math::min(v1, v2)));
        bmax = math::max(bmax, math::max(v0, math::max(v1, v2)));
        flux_sum += tr.direction_power.w;
        area_sum += tr.color_radius.w;
        em_area_sum += tr.color_radius.xyz() * tr.color_radius.w;
        axis_sum += tr.area_right.xyz() * tr.direction_power.w;
      }
      const float3 center = 0.5f * (bmin + bmax);
      const float radius = std::max(0.5f * math::length(bmax - bmin), 1e-3f);
      const float axis_len = math::length(axis_sum);
      const float3 cone_axis = (axis_len > 1e-6f) ? (axis_sum / axis_len) :
                                                    float3(0.0f, 0.0f, 1.0f);
      const float dir_strength = std::clamp(axis_len / std::max(flux_sum, 1e-6f), 0.0f, 1.0f);
      const float3 avg_em = em_area_sum / std::max(area_sum, 1e-6f);

      LightRecord crec = {};
      crec.position_type = float4(center, 6.0f); /* type 6 = LightCluster LOD */
      crec.direction_power = float4(cone_axis, flux_sum);
      crec.color_radius = float4(avg_em, radius);
      /* The analytical light offset is added in end_sync(). */
      crec.spot_flags = float4(float(inst_em_start + c_off), float(cnt), area_sum, dir_strength);
      /* All triangles in this cluster belong to the same emitter instance. */
      const LightRecord &member = emissive_lights_[inst_em_start + c_off];
      crec.influence_shadow = member.influence_shadow;
      crec.volume_factor = member.volume_factor;
      crec.light_flags = member.light_flags;
      crec.excluded_shadow_sets = member.excluded_shadow_sets;
      crec.excluded_light_sets = member.excluded_light_sets;
      emissive_clusters_.append(crec);
      emissive_cluster_bounds_.append(LocalLightBounds{
          bmin,
          bmax,
          center,
          cone_axis,
          acosf(std::clamp(dir_strength, -1.0f, 1.0f)),
          float(M_PI), /* Two-sided mesh emission cluster. */
          flux_sum,
          uint(emissive_clusters_.size() - 1)});
    }
  }
}

}  // namespace blender::eevee
