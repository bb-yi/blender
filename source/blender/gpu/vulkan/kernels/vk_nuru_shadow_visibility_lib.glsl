/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

struct ShadowCasterRecord {
  /* Draw instance ID, shadow blocker set, packed UV offset, packed Alpha image offset. */
  uvec4 identity;
  vec4 uv_x;
  vec4 uv_y;
  uvec4 raycast_batch;
};

/* Indexed by instanceCustomIndex. The Draw instance ID is shared across material batches. */
layout(scalar, binding = 10) readonly buffer ShadowCasters {
  ShadowCasterRecord shadow_casters[];
};
layout(scalar, binding = 11) readonly buffer ShadowUVs {
  vec2 shadow_uvs[];
};
layout(scalar, binding = 12) readonly buffer ShadowAlphaImages {
  uint shadow_alpha_images[];
};

const uint SHADOW_UNKNOWN_RECEIVER_ID = 0xFFFFFFFFu;
const uint SHADOW_CAST_OVERLAP_BIT = 0x80000000u;
const vec3 SHADOW_LUMA = vec3(0.2126f, 0.7152f, 0.0722f);

float shadow_encode_overlap(float hits, int sample_count)
{
  const uint partial_coverage = (uint(sample_count - 1) << 4u) | uint(hits);
  const uint encoded_coverage = hits == float(sample_count) ? 1u : partial_coverage;
  return float(encoded_coverage) / 255.0f;
}

#ifdef NURU_SHADOW_TINT
/* Layout matches eevee_raytrace_shared.hh. Only the tint kernel variants use this storage. */
struct ShadowTintHit {
  uvec4 identity;
  vec4 barycentric;
  vec4 origin;
  vec4 before_visibility;
  vec4 before_self;
  vec4 transmission;
};
struct ShadowTintRay {
  uvec4 range;
  vec4 tail_visibility;
  vec4 tail_self;
  vec4 fallback;
};
layout(scalar, binding = 7) readonly buffer ShadowTintBounds { ivec4 tint_bounds_rect; };
layout(scalar, binding = 13) buffer ShadowTintHits { ShadowTintHit tint_hits[]; };
layout(scalar, binding = 14) buffer ShadowTintRays { ShadowTintRay tint_rays[]; };
layout(scalar, binding = 15) buffer ShadowTintCount { uint tint_count; };

uint tint_pixel_index;
uint tint_ray_index;
uint tint_first;
uint tint_last;
int tint_sample_count;
bool tint_overflow;
uint tint_segment_events;
vec3 tint_segment_visibility;
vec3 tint_segment_self;

bool shadow_tint_pixel_init(ivec2 local, out uvec2 texel)
{
  const ivec4 rect = (uniforms.tint_params.z != 0) ? tint_bounds_rect : uniforms.tint_rect;
  if (any(greaterThanEqual(local, rect.zw))) {
    return false;
  }
  texel = uvec2(rect.xy + local);
  tint_pixel_index = uint(local.y * rect.z + local.x) *
                     uint(uniforms.tint_params.x);
  /* Early exits for the background or invalid rays must leave no live records. */
  for (int i = 0; i < uniforms.tint_params.x; i++) {
    tint_rays[tint_pixel_index + uint(i)].range.x = 0u;
  }
  return true;
}

void shadow_tint_ray_init(int sample_index, int sample_count)
{
  tint_ray_index = tint_pixel_index + uint(sample_index);
  tint_sample_count = sample_count;
  tint_first = 0u;
  tint_last = 0u;
  tint_overflow = false;
  tint_segment_visibility = vec3(1.0f);
  tint_segment_self = vec3(0.0f);
  tint_segment_events = 0u;
}

void shadow_tint_record(uint entry,
                        uint primitive,
                        vec2 barycentric,
                        bool front_facing,
                        vec3 origin,
                        vec3 fallback,
                        float uncovered,
                        float tint_weight,
                        bool self,
                        bool opaque_eligible)
{
  uint index = atomicAdd(tint_count, 1u);
  const uint capacity = min(uint(uniforms.tint_params.y), uint(tint_hits.length()));
  if (index >= capacity) {
    tint_overflow = true;
    return;
  }
  uint flags = front_facing ? 1u : 0u;
  flags |= self ? 2u : 0u;
  ShadowTintHit hit;
  hit.identity = uvec4(entry, primitive, (tint_ray_index << 2u) | flags, 0u);
  hit.barycentric = vec4(barycentric, uncovered, tint_weight);
  hit.origin = vec4(origin, 0.0f);
  hit.before_visibility = vec4(tint_segment_visibility, float(tint_segment_events));
  hit.before_self = vec4(tint_segment_self, opaque_eligible ? 1.0f : 0.0f);
  hit.transmission = vec4(fallback, 0.0f);
  tint_hits[index] = hit;
  if (tint_last != 0u) {
    tint_hits[tint_last - 1u].identity.w = index + 1u;
  }
  else {
    tint_first = index + 1u;
  }
  tint_last = index + 1u;
  tint_segment_visibility = vec3(1.0f);
  tint_segment_self = vec3(0.0f);
  tint_segment_events = 0u;
}

void shadow_tint_finish(vec4 fallback, vec3 upper_visibility, uint receiver_id, uint events, bool classify_overlap)
{
  if (tint_first == 0u || tint_overflow ||
      (receiver_id == SHADOW_UNKNOWN_RECEIVER_ID && all(equal(upper_visibility, vec3(0.0f)))))
  {
    return;
  }
  ShadowTintRay ray;
  ray.range = uvec4(tint_first, uint(tint_sample_count), uint(events == 5u),
                    tint_segment_events | (classify_overlap ? 8u : 0u));
  ray.tail_visibility = vec4(tint_segment_visibility, 0.0f);
  ray.tail_self = vec4(tint_segment_self, 0.0f);
  ray.fallback = fallback;
  tint_rays[tint_ray_index] = ray;
}
#endif

bool shadow_link_is_restricted()
{
  return any(notEqual(uniforms.shadow_options.xy, uvec2(0xFFFFFFFFu)));
}

vec3 hardware_shadow_apply_color_transmission(vec3 tint, float color_intensity)
{
  const float luma = dot(tint, vec3(0.2126f, 0.7152f, 0.0722f));
  return mix(vec3(luma), tint, clamp(color_intensity, 0.0f, 1.0f));
}

bool shadow_link_includes(uint user_id)
{
  uint set_index = shadow_casters[user_id].identity.y;
  return set_index < 64u &&
         (uniforms.shadow_options[set_index >> 5u] & (1u << (set_index & 31u))) != 0u;
}

int shadow_alpha_address(int pixel, int size, int extension_mode)
{
  if (extension_mode == 1 || extension_mode == 2) {
    return clamp(pixel, 0, size - 1);
  }
  const bool mirror = extension_mode == 3;
  const int period = mirror ? size * 2 : size;
  const int wrapped = (pixel % period + period) % period;
  return mirror && wrapped >= size ? period - 1 - wrapped : wrapped;
}

float shadow_alpha_texel(uint offset, ivec2 size, ivec2 pixel, int extension_mode)
{
  if (extension_mode == 2 &&
      (any(lessThan(pixel, ivec2(0))) || any(greaterThanEqual(pixel, size))))
  {
    return 0.0f;
  }
  pixel = ivec2(shadow_alpha_address(pixel.x, size.x, extension_mode),
                shadow_alpha_address(pixel.y, size.y, extension_mode));
  const uint index = uint(pixel.y * size.x + pixel.x);
  return unpackUnorm2x16(shadow_alpha_images[offset + 2u + index / 2u])[index & 1u];
}

float shadow_alpha_sample(ShadowCasterRecord caster, uint primitive, vec2 barycentric)
{
  const uint corner = caster.identity.z + primitive * 3u;
  const vec2 uv = shadow_uvs[corner] * (1.0f - barycentric.x - barycentric.y) +
                  shadow_uvs[corner + 1u] * barycentric.x +
                  shadow_uvs[corner + 2u] * barycentric.y;
  const vec2 mapped = vec2(dot(caster.uv_x.xyz, vec3(uv, 1.0f)),
                           dot(caster.uv_y.xyz, vec3(uv, 1.0f)));
  const uint offset = caster.identity.w;
  const ivec2 size = ivec2(shadow_alpha_images[offset], shadow_alpha_images[offset + 1u]);
  const int extension_mode = int(caster.uv_x.w);
  const vec2 texel = mapped * vec2(size);
  if ((uint(caster.uv_y.w) & 1u) != 0u) {
    return shadow_alpha_texel(offset, size, ivec2(floor(texel)), extension_mode);
  }
  const ivec2 base = ivec2(floor(texel - 0.5f));
  const vec2 weight = fract(texel - 0.5f);
  const float a = shadow_alpha_texel(offset, size, base, extension_mode);
  const float b = shadow_alpha_texel(offset, size, base + ivec2(1, 0), extension_mode);
  const float c = shadow_alpha_texel(offset, size, base + ivec2(0, 1), extension_mode);
  const float d = shadow_alpha_texel(offset, size, base + ivec2(1, 1), extension_mode);
  return mix(mix(a, b, weight.x), mix(c, d, weight.x), weight.y);
}

/* RGB is visibility. A is the share of occlusion caused by the receiver's own instance. */
vec4 hardware_shadow_detailed_visibility(accelerationStructureEXT scene_as,
                                         vec3 origin,
                                         vec3 direction,
                                         float tmin,
                                         float tmax,
                                         float transparency,
                                         float color_intensity,
                                         uint receiver_id,
                                         bool include_overlap,
                                         inout float overlap)
{
  const bool restricted = shadow_link_is_restricted();
#ifndef NURU_SHADOW_TINT
  /* Opaque queries only need the nearest instance for self/cast classification.
   * Continue past a self hit solely when the receiver also asks about overlap. */
  if (!restricted && uniforms.shadow_options.w == 0u) {
    const bool classify = receiver_id != SHADOW_UNKNOWN_RECEIVER_ID;
    const uint flags = gl_RayFlagsOpaqueEXT | (classify ? 0u : gl_RayFlagsTerminateOnFirstHitEXT);
    bool self = false;
    while (tmin < tmax) {
      rayQueryEXT opaque;
      rayQueryInitializeEXT(opaque, scene_as, flags, HWRT_SHADOW_CASTER_MASK,
                            origin, tmin, direction, tmax);
      while (rayQueryProceedEXT(opaque)) {
      }
      if (rayQueryGetIntersectionTypeEXT(opaque, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
        return self ? vec4(0.0, 0.0, 0.0, 1.0) : vec4(1.0, 1.0, 1.0, 0.0);
      }
      if (!classify ||
          shadow_casters[rayQueryGetIntersectionInstanceCustomIndexEXT(opaque, true)].identity.x !=
              receiver_id) {
        overlap += float(self);
        return vec4(0.0, 0.0, 0.0, float(self));
      }
      self = true;
      if (!include_overlap) {
        break;
      }
      tmin = shadow_ray_after_hit(rayQueryGetIntersectionTEXT(opaque, true));
    }
    return self ? vec4(0.0, 0.0, 0.0, 1.0) : vec4(1.0, 1.0, 1.0, 0.0);
  }
#endif
  const bool textured = (uniforms.shadow_options.w & 1u) != 0u;
  const uint flags = restricted ? gl_RayFlagsNoOpaqueEXT :
                     textured ? gl_RayFlagsNoneEXT : gl_RayFlagsOpaqueEXT;
  vec3 visibility = vec3(1.0f);
#ifdef NURU_SHADOW_TINT
  vec3 upper_visibility = vec3(1.0f);
#endif
  float self_shadow = 0.0f;
  bool transmitted = false;

  uint events = 0u;
  while (tmin < tmax) {
    rayQueryEXT query;
    rayQueryInitializeEXT(query, scene_as, flags, HWRT_SHADOW_CASTER_MASK, origin, tmin, direction, tmax);
    while (rayQueryProceedEXT(query)) {
      const uint candidate_id = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(query, false));
      if (restricted && !shadow_link_includes(candidate_id)) {
        continue;
      }
      const ShadowCasterRecord caster = shadow_casters[candidate_id];
      if (caster.identity.z != 0u && caster.uv_y.w < 2.0f &&
          shadow_alpha_sample(caster,
                              uint(rayQueryGetIntersectionPrimitiveIndexEXT(query, false)),
                              rayQueryGetIntersectionBarycentricsEXT(query, false)) <= 1.0e-5f)
      {
        continue;
      }
      rayQueryConfirmIntersectionEXT(query);
    }
    if (rayQueryGetIntersectionTypeEXT(query, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
      break;
    }

    const uint user_id = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(query, true));
    tmin = shadow_ray_after_hit(rayQueryGetIntersectionTEXT(query, true));
    const HardwareMaterialProxy proxy = material_proxies[user_id];
    const uint proxy_flags = uint(proxy.flags_cutoff.x);
    const bool material_alpha = (proxy_flags & (1u << 9u)) != 0u;
    const ShadowCasterRecord caster = shadow_casters[user_id];
    const bool textured_alpha = caster.identity.z != 0u && caster.uv_y.w < 2.0f;
    const bool cutout = textured_alpha || (proxy_flags & (1u << 10u)) != 0u;
    const float alpha = textured_alpha ? shadow_alpha_sample(
        caster, uint(rayQueryGetIntersectionPrimitiveIndexEXT(query, true)),
        rayQueryGetIntersectionBarycentricsEXT(query, true)) : proxy.color_alpha.a;
    const vec2 weights = hwrt_shadow_weights(proxy.params, alpha, proxy_flags, cutout,
                                              transmitted && !cutout ? 1.0f : transparency);
    const float uncovered = weights.x;
    const float tint_weight = weights.y;
    const vec3 transmission = material_alpha ? vec3(1.0f) :
        vec3(uncovered) + tint_weight * clamp(proxy.color_alpha.rgb, 0.0f, 1.0f);
    transmitted = transmitted || (!cutout && !material_alpha);
    const vec3 next_visibility = visibility * transmission;
    const bool self = receiver_id != SHADOW_UNKNOWN_RECEIVER_ID &&
                      caster.identity.x == receiver_id;
    const bool opaque_eligible = proxy.params.z <= 0.0f;
    const uint event = include_overlap ? hwrt_shadow_event(transmission, self, opaque_eligible) : 0u;
    events = hwrt_shadow_append(events, event);
    if (self) {
      self_shadow += dot(visibility - next_visibility, SHADOW_LUMA);
    }
    visibility = next_visibility;
#ifdef NURU_SHADOW_TINT
    const bool dynamic_tint = material_alpha || (tint_weight > 0.0f && (proxy_flags & (1u << 8u)) != 0u);
    if (dynamic_tint) {
      shadow_tint_record(user_id,
                         uint(rayQueryGetIntersectionPrimitiveIndexEXT(query, true)),
                         rayQueryGetIntersectionBarycentricsEXT(query, true),
                         rayQueryGetIntersectionFrontFaceEXT(query, true),
                         origin, transmission, uncovered, material_alpha ? -1.0f - transparency : tint_weight, self, opaque_eligible);
      /* Dynamic color could be brighter than its proxy, so use a conservative early-out. */
      upper_visibility *= material_alpha ? 1.0f : uncovered + tint_weight;
    }
    else {
      tint_segment_events = hwrt_shadow_append(tint_segment_events, event);
      vec3 next_segment = tint_segment_visibility * transmission;
      if (self) {
        tint_segment_self += tint_segment_visibility - next_segment;
      }
      tint_segment_visibility = next_segment;
      upper_visibility *= transmission;
    }
    /* An unresolved Alpha in front of an opaque self hit can change its classification.
     * Keep the tail until the replay has the external blocker information as well. */
    if (include_overlap && (events == 1u || (tint_first != 0u && (events & 4u) == 0u))) {
      continue;
    }
    if (hwrt_shadow_extinguished(upper_visibility)) {
#else
    if (events != 1u && hwrt_shadow_extinguished(visibility)) {
#endif
      break;
    }
  }
  overlap += float(events == 5u);
  vec4 result = vec4(hardware_shadow_apply_color_transmission(visibility, color_intensity), self_shadow);
#ifdef NURU_SHADOW_TINT
  shadow_tint_finish(result, upper_visibility, receiver_id, events, include_overlap);
#endif
  return result;
}

vec4 hardware_shadow_detailed_visibility(accelerationStructureEXT scene_as,
                                         vec3 origin,
                                         vec3 direction,
                                         float tmin,
                                         float tmax,
                                         float transparency,
                                         float color_intensity,
                                         uint receiver_id)
{
  float overlap = 0.0f;
  return hardware_shadow_detailed_visibility(
      scene_as, origin, direction, tmin, tmax, transparency, color_intensity, receiver_id, false, overlap);
}
