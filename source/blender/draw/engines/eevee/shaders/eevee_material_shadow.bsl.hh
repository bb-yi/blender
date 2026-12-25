/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_forward_hwrt_shadow.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_raytrace_shared.hh"
#include "eevee_shadow_filter_methods.bsl.hh"
#include "gpu_shader_math_vector_reduce.bsl.hh"

namespace eevee {

float4 material_depth_powers(float depth)
{
  const float squared = square(depth);
  return float4(depth, squared, squared * depth, square(squared));
}

struct MaterialShadowDepths {
  float scale;
  float weight;
  float4 moments;

  void rescale(float new_scale)
  {
    if (new_scale > scale) {
      moments *= material_depth_powers(scale / new_scale);
      scale = new_scale;
    }
  }

  void add(float depth, float amount)
  {
    if (amount > 0.0f) {
      this->rescale(max(abs(depth), 1e-8f));
      moments += amount * material_depth_powers(depth / scale);
      weight += amount;
    }
  }

  void merge(MaterialShadowDepths other, float amount)
  {
    if (other.weight > 0.0f && amount > 0.0f) {
      this->rescale(other.scale);
      moments += amount * other.moments * material_depth_powers(other.scale / scale);
      weight += amount * other.weight;
    }
  }

  float occlusion(float blocked, bool four) const
  {
    if (blocked <= 0.0f || blocked >= weight) {
      return blocked;
    }
    return weight * (1.0f - node_distribution_visibility(moments / weight, 0.0f, four));
  }
};

struct MaterialShadowTap {
  float visibility;
  float self_occlusion;
  float cast_occlusion;
  float blocker_distance;
  MaterialShadowDepths depths;
};

struct MaterialShadowQuery {
  [[resource_table]] HardwareShadowScene hardware;
  [[resource_table]] LightRenderData lights;
  [[storage(29, read_write)]] HardwareShadowTintHit (&material_shadow_hits)[];
  [[storage(30, read)]] const uint (&material_shadow_heads)[];
  [[storage(31, read_write)]] uint (&material_shadow_count)[];
  [[push_constant]] int material_shadow_phase;

  bool is_enabled() const
  {
    return hardware.forward_shadow_options.x > 0.0f;
  }
  int samples() const
  {
    return hardware.forward_shadow_samples;
  }

  float3 hit_transmission(uint entry,
                          uint primitive,
                          bool front,
                          float2 bary,
                          float3 origin,
                          float uncovered,
                          float tint,
                          float3 fallback) const
  {
    const uint flags = front ? 1u : 0u;
    uint hash = (entry * 19349663u) ^ (primitive * 83492791u) ^ floatBitsToUint(bary.x);
    hash = (hash ^ (hash >> 16u) ^ floatBitsToUint(bary.y)) * 2246822519u;
    hash ^= hash >> 13u;
    uint head = material_shadow_count[3] == 0u ?
                    0u :
                    material_shadow_heads[hash & material_shadow_count[2]];
    while (head != 0u) {
      const HardwareShadowTintHit cached = material_shadow_hits[head - 1u];
      if (all(equal(cached.identity.xyz, uint3(entry, primitive, flags))) &&
          all(equal(cached.barycentric, float4(bary, uncovered, tint))) &&
          all(equal(cached.origin.xyz, origin)))
      {
        return cached.transmission.xyz;
      }
      head = cached.identity.w;
    }
    const uint offset = atomicAdd(material_shadow_count[0], 1u);
    if (material_shadow_phase == 1 && offset < material_shadow_count[1]) {
      material_shadow_hits[offset].identity = uint4(entry, primitive, flags, hash);
      material_shadow_hits[offset].barycentric = float4(bary, uncovered, tint);
      material_shadow_hits[offset].origin = float4(origin, 0.0f);
      material_shadow_hits[offset].transmission = float4(fallback, 0.0f);
    }
    return fallback;
  }

  MaterialShadowTap trace(float3 origin,
                          float3 direction,
                          float distance_max,
                          uint2 membership,
                          uint receiver,
                          bool overlap,
                          int depth_order = 0) const
  {
    const float3 luma = float3(0.2126f, 0.7152f, 0.0722f);
    const bool linked = any(notEqual(membership, uint2(0xFFFFFFFFu)));
    const float strength = hardware.forward_shadow_options.z;
    float3 visibility = float3(1.0f);
    float own = 0.0f, gap = 0.0f, minimum = 0.0f;
    MaterialShadowDepths depths = {};
    bool transmitted = false;
    uint events = 0u;
    while (minimum < distance_max) {
      rayQuery query;
      rayQueryInitialize(query,
                         hardware.scene.hardware_scene_as,
                         gpu_RayFlagsNoOpaque,
                         (uint(hardware.forward_shadow_options.y) & 4u) != 0u ? 0x03u : 0x01u,
                         origin,
                         minimum,
                         direction,
                         distance_max);
      while (rayQueryProceed(query)) {
        uint index = rayQueryGetIntersectionInstanceCustomIndex(query, false);
        InstanceRecord cinst = hardware.scene.pt_instance_buf[index];
        if (cinst.flags == 0xFFFFFFFFu) {
          continue;
        }
        uint set = cinst.blocker_shadow_set & 0xFFu;
        if (!linked || (set < 64u && (membership[set >> 5u] & (1u << (set & 31u))) != 0u)) {
          rayQueryConfirmIntersection(query);
        }
      }
      if (rayQueryGetIntersectionType(query, true) != gpu_RayQueryCommittedIntersectionTriangle) {
        break;
      }
      uint index = rayQueryGetIntersectionInstanceCustomIndex(query, true);
      uint primitive = rayQueryGetIntersectionPrimitiveIndex(query, true);
      float2 bary = rayQueryGetIntersectionBarycentrics(query, true);
      float distance = rayQueryGetIntersectionT(query, true);
      minimum = uintBitsToFloat(max(floatBitsToUint(abs(distance)) + 1u, 0x00800000u));
      InstanceRecord inst = hardware.scene.pt_instance_buf[index];
      const bool self_hit = inst.flags == receiver;
      float3 through = float3(0.0f);
      bool refracts = false;
      if ((inst.visibility_mask & 0x01u) != 0u) {
        transmitted = true;
      }
      else {
        const bool is_shell = (inst.visibility_mask & PT_INST_FLAG_SHADOW_SHELL) != 0u;
        const uint pid = is_shell ? 0u : (inst.primitive_offset + primitive);
        uint mat_idx = inst.material_offset;
        uint replay_prim = primitive;
        if (!is_shell) {
          PrimitiveRecord prim = hardware.scene.pt_primitive_buf[pid];
          mat_idx = inst.material_offset + prim.material_id;
          replay_prim = prim.material_triangle_and_sign & 0x7FFFFFFFu;
        }
        MaterialRecord mat = hardware.scene.pt_material_buf[mat_idx];
        bool material_alpha = (mat.flags & PT_MAT_FLAG_SHADOW_MATERIAL_ALPHA) != 0u;
        bool replay_tint = (mat.flags & PT_MAT_FLAG_SHADOW_REPLAY_TINT) != 0u;
        uint replay_entry = hardware.scene.pt_shadow_replay_map[mat_idx];
        bool has_replay = (replay_entry != 0xFFFFFFFFu) && (material_alpha || replay_tint);
        if (material_alpha || (mat.flags & PT_MAT_FLAG_TRANSPARENT_SHADOW) != 0u) {
          refracts = mat.params.z > 0.0f;
          const bool textured_alpha = !is_shell && !material_alpha &&
                                      hardware.scene.has_alpha(mat_idx, false);
          const bool cutout = textured_alpha ||
                              ((mat.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u && mat.params.z <= 1.0e-4f);
          uint flags = ((mat.flags & PT_MAT_FLAG_THIN_WALLED) != 0u ? 1u : 0u) |
                       (cutout && !textured_alpha ? (1u << 10u) : 0u);
          float alpha = textured_alpha ?
                            hardware.scene.opacity(mat_idx, pid, primitive, bary, false) :
                            saturate(mat.extra_params.w);
          float2 weights = hwrt_shadow_weights(mat.params,
                                               alpha,
                                               flags,
                                               cutout,
                                               transmitted && !cutout ? 1.0f : strength);
          float uncovered = material_alpha ? 0.0f : weights.x;
          float tint = material_alpha ? -1.0f - strength : weights.y;
          through = material_alpha ? float3(1.0f) :
                                     float3(uncovered) + tint * saturate(mat.base_color.rgb);
          transmitted = transmitted || (!cutout && !material_alpha);
          if (has_replay && (material_alpha || (tint > 0.0f && replay_tint))) {
            through = this->hit_transmission(replay_entry,
                                             replay_prim,
                                             rayQueryGetIntersectionFrontFace(query, true),
                                             bary,
                                             origin,
                                             uncovered,
                                             tint,
                                             through);
          }
        }
      }
      float3 next_visibility = visibility * through;
      float absorbed = dot(visibility - next_visibility, luma);
      if (overlap) {
        events = hwrt_shadow_append(events, hwrt_shadow_event(through, self_hit, !refracts));
      }
      if (depth_order == 1) {
        const float transmitted_weight = saturate(dot(through, luma));
        depths.weight *= transmitted_weight;
        depths.moments *= transmitted_weight;
        depths.add(-distance, 1.0f - transmitted_weight);
      }
      else if (depth_order == 2) {
        float bias = max(reduce_max(abs(origin)) * 2.5e-6f, 2e-7f);
        depths.add(max(distance - bias, 0.0f), absorbed);
      }
      gap += absorbed * distance;
      if (self_hit) {
        own += absorbed;
      }
      visibility = next_visibility;
      if (depth_order != 1 && hwrt_shadow_extinguished(visibility) && events != 1u)
      {
        break;
      }
    }
    float visible = saturate(dot(visibility, luma));
    if (depth_order == 1 && depths.weight > 0.0f) {
      depths.moments *= (1.0f - visible) / depths.weight;
      depths.weight = 1.0f - visible;
      gap = -depths.moments.x * depths.scale;
    }
    return MaterialShadowTap{visible,
                             own,
                             saturate(1.0f - visible - own + float(events == 5u)),
                             gap * safe_rcp(1.0f - visible),
                             depths};
  }

  MaterialShadowTap filter_tap(float3 origin,
                               float3 direction,
                               float maximum,
                               uint2 membership,
                               uint receiver,
                               bool overlap,
                               bool blocker_search,
                               bool moments) const
  {
    MaterialShadowTap tap = this->trace(origin,
                                        direction,
                                        maximum,
                                        membership,
                                        receiver,
                                        overlap,
                                        (blocker_search || moments) ? 1 : 0);
    if (moments && tap.visibility > 1e-5f) {
      const MaterialShadowTap behind = this->trace(
          origin, -direction, 1e5f, membership, receiver, false, 2);
      tap.depths.merge(behind.depths, tap.visibility);
    }
    return tap;
  }
};

float2 material_shadow_disk(int sample_id, int samples, float2 rotation, bool rectangle)
{
  const float2 point = fract(random::hammersley_2d(sample_id, samples) + rotation);
  return rectangle ? 2.0f * point - 1.0f : sample_disk(point);
}

float3 material_shadow_filter(const MaterialShadowQuery &query,
                              const Uniform &uni,
                              const draw::View &views,
                              LightData light,
                              bool directional,
                              float3 position,
                              float3 Ng,
                              float3 normal,
                              float normal_bias,
                              float geometry_bias,
                              uint receiver,
                              bool overlap,
                              int method,
                              float radius_input,
                              float max_penumbra,
                              int quality,
                              float2 rotation,
                              float softness)
{
  LightVector light_vector = LightVector::get(light, directional, position);
  float3 direction = light_vector.L;
  bool contact = method == int(NodeShadowFilter::PCSS) || method == int(NodeShadowFilter::VSSM) ||
                 method == int(NodeShadowFilter::CHS);
  bool moments = method >= int(NodeShadowFilter::VSM) && method <= int(NodeShadowFilter::MSM);
  const ViewMatrices view = views.get(0);
  float pixel = shadow_screen_pixel_size(
      uni.uniform_buf.shadow.film_pixel_radius, view.is_perspective(), view.z_distance(position));
  float texel = directional ? M_SQRT2 / float(SHADOW_MAP_MAX_RES) *
                                  shadow_directional_clipmap_footprint(
                                      light,
                                      transform_direction_transposed(
                                          light.object_to_world, position - view.viewinv[3].xyz),
                                      pixel) :
                              shadow_texel_radius_at_position(uni, views, light, false, position);
  const bool emitter = method <= 2;
  float radius_texels = emitter             ? max(radius_input, 0.0f) :
                        radius_input < 0.0f ? (contact ? 64.0f : light.filter_radius) :
                                              radius_input;
  float radius = method == int(NodeShadowFilter::CHS) ? max(0.0f, max_penumbra) :
                                                        texel * clamp(radius_texels, 0.0f, 64.0f);
  float3 origin = forward_shadow_origin(position, Ng) +
                  normal * shadow_terminator_offset(normal, direction, normal_bias, geometry_bias);
  float3 right, up;
  make_orthonormal_basis(direction, right, up);
  float cosine = dot(direction, Ng);
  float inverse_slope = (cosine < 0.0f ? -1.0f : 1.0f) / max(abs(cosine), 0.05f);
  int taps = clamp(quality, 1, 32);
  float max_distance = directional ? 1.0e5f : light_vector.dist;
  float source = directional ? tan(softness * light.hwrt_shadow_size) :
                               softness * light.hwrt_shadow_size;
  const bool area = !directional && is_area_light(light.type);
  const bool rectangle = area && light.type == LIGHT_RECT;
  const float2 area_size = area ? softness * light.area.hwrt_shadow_half_size : float2(0.0f);
  if (contact && area) {
    source = reduce_max(area_size);
    right = light.x_axis() * (area_size.x * safe_rcp(source));
    up = light.y_axis() * (area_size.y * safe_rcp(source));
  }
  if (method == int(NodeShadowFilter::Hard)) {
    radius = 0.0f;
  }
  if (contact && radius > 0.0f) {
    float gap = 0.0f, occ = 0.0f;
    MaterialShadowDepths search_depths = {};
    const bool variance = method == int(NodeShadowFilter::VSSM);
    int search_count = min(taps, 16);
    for (int sample_id = 0; sample_id < search_count; sample_id++) {
      float2 disk = sample_id == 0 ?
                        float2(0.0f) :
                        material_shadow_disk(sample_id, search_count, rotation, rectangle);
      float3 offset = radius * (right * disk.x + up * disk.y);
      offset -= direction * dot(offset, Ng) * inverse_slope;
      float3 target = origin + offset;
      float3 delta = directional ? direction : light.position() - target;
      MaterialShadowTap tap = query.filter_tap(target,
                                               safe_normalize(delta),
                                               directional ? max_distance : length(delta),
                                               light.shadow_set_membership,
                                               receiver,
                                               false,
                                               true,
                                               variance);
      float weight = 1.0f - tap.visibility;
      occ += weight;
      gap += weight * tap.blocker_distance;
      if (variance) {
        search_depths.merge(tap.depths, 1.0f);
      }
    }
    gap = occ > 0.0f ? gap / occ : 0.0f;
    if (variance && occ > 0.0f) {
      float estimate = -search_depths.moments.x * search_depths.scale *
                       safe_rcp(search_depths.occlusion(occ, false));
      if (estimate > 0.0f) {
        gap = estimate;
      }
    }
    radius = min(radius,
                 directional ? source * gap : source * gap / max(max_distance - gap, 1e-6f));
  }
  if (radius > 0.0f && (method == 2 || (method == 1 && radius_input < 0.0f))) {
    /* The light filter jitters the receiver once per film sample. Node samples integrate
     * the emitter from that same point, including when it subtends zero solid angle. */
    /* The atlas offset also lifts the point to avoid depth quantization. Hardware rays
     * need only the displacement along the surface, or close blockers are skipped. */
    float3 filter_offset = shadow_pcf_offset(direction, Ng, rotation);
    origin += radius * (filter_offset - Ng * dot(filter_offset, Ng));
    radius = 0.0f;
  }
  if (radius == 0.0f && (!emitter || source == 0.0f)) {
    taps = 1;
  }
  float3 summed = float3(0.0f);
  MaterialShadowDepths depths = {};
  for (int sample_id = 0; sample_id < taps; sample_id++) {
    float2 disk = material_shadow_disk(
        sample_id, taps, fract(rotation + float2(0.37f, 0.71f)), contact && rectangle);
    float3 offset = radius * (right * disk.x + up * disk.y);
    offset -= direction * dot(offset, Ng) * inverse_slope;
    float3 target = origin + offset;
    float3 delta = directional ? direction : light.position() - target;
    if (emitter && source > 0.0f) {
      float2 samples = material_shadow_disk(sample_id, taps, rotation, rectangle);
      delta += is_area_light(light.type) ? light.x_axis() * (area_size.x * samples.x) +
                                               light.y_axis() * (area_size.y * samples.y) :
                                           source * (right * samples.x + up * samples.y);
    }
    MaterialShadowTap tap = query.filter_tap(target,
                                             safe_normalize(delta),
                                             directional ? max_distance : length(delta),
                                             light.shadow_set_membership,
                                             receiver,
                                             overlap,
                                             false,
                                             moments && radius > 0.0f);
    summed += float3(tap.visibility, tap.self_occlusion, tap.cast_occlusion);
    if (moments) {
      depths.merge(tap.depths, 1.0f);
    }
  }
  summed /= float(taps);
  if (moments && radius > 0.0f && summed.x > 0.0f && summed.x < 1.0f) {
    float visibility = 1.0f - depths.occlusion((1.0f - summed.x) * float(taps),
                                               method == int(NodeShadowFilter::MSM)) /
                                  float(taps);
    summed.yz *= (1.0f - visibility) / (1.0f - summed.x);
    summed.x = visibility;
  }
  return saturate(summed);
}

bool material_shadow_is_enabled()
{
  [[resource_table]] const MaterialShadowQuery &query = resource_table_get(MaterialShadowQuery);
  return query.is_enabled();
}

float3 material_shadow_node_light(LightData light,
                                  bool directional,
                                  float3 position,
                                  float3 Ng,
                                  float3 N,
                                  float normal_offset,
                                  float geometry_offset,
                                  uint receiver,
                                  bool overlap,
                                  int method,
                                  float radius,
                                  float penumbra,
                                  int quality,
                                  float2 pixel)
{
  [[resource_table]] const MaterialShadowQuery &query = resource_table_get(MaterialShadowQuery);
  [[resource_table]] const Uniform &uni = resource_table_get(Uniform);
  [[resource_table]] const draw::View &views = resource_table_get(draw::View);
  [[resource_table]] const ShadowRenderData &settings = resource_table_get(ShadowRenderData);
  return material_shadow_filter(query,
                                uni,
                                views,
                                light,
                                directional,
                                position,
                                Ng,
                                N,
                                normal_offset,
                                geometry_offset,
                                receiver,
                                overlap,
                                method,
                                radius,
                                penumbra,
                                quality > 0 ? quality : query.samples(),
                                node_filter_rotation(settings, pixel),
                                1.0f);
}

}  // namespace eevee
