/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#pragma once

#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_sys_types.hh"
#include "BLI_ustring.hh"

namespace blender {

struct Image;
struct Mesh;
struct GPUHardwareRaytraceScene;

/** Must match #HWRT_SPECULAR_MAX_BOUNCES in eevee_raytrace_shared.hh. */
static constexpr int GPU_HARDWARE_RAYTRACE_SPECULAR_MAX_BOUNCES = 8;

namespace gpu {
class Batch;
class BottomLevelAS;
class StorageBuf;
class Texture;
class TopLevelAS;
class VertBuf;
}

struct GPUHardwareRaytraceShadowAlpha {
  Image *image = nullptr;
  char uv_attribute[32] = {};
  float4 uv_x = float4(1, 0, 0, 0);
  float4 uv_y = float4(0, 1, 0, 0);
  uint64_t image_update = 0;
  uint32_t extension = 0;
  bool nearest = false;

  bool operator==(const GPUHardwareRaytraceShadowAlpha &) const = default;
};

static constexpr uint32_t GPU_HARDWARE_RAYTRACE_THIN_WALLED = 1u << 0;
/** The primary shadow pass can replay the GPU material at this transmissive hit. */
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_DYNAMIC_SHADOW_TINT = 1u << 8;
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_MATERIAL_SHADOW_ALPHA = 1u << 9;
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_CONSTANT_SHADOW_ALPHA = 1u << 10;
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_SHADOW_ONLY_SHELL = 1u << 11;

/* Same optical parameters as the PT MaterialRecord. Alpha on a raster cutout
 * describes geometric coverage, independently of the glass underneath it. */
struct GPUHardwareRaytraceShadowMaterial {
  float4 color_alpha = float4(1.0f);
  float4 params = float4(1.0f, 0.0f, 0.0f, 1.0f); /* Roughness, metallic, transmission, IOR. */
  uint32_t flags = 0u;

  bool operator==(const GPUHardwareRaytraceShadowMaterial &) const = default;
};

struct GPUHardwareRaytraceSceneEntry {
  gpu::Batch *batch = nullptr;
  float4x4 object_to_world = float4x4::identity();
  uint32_t instance_count = 1;
  uint32_t user_id = 0;
  GPUHardwareRaytraceShadowMaterial shadow_material;
  int material_slot = -1;
  bool is_sculpt = false;
  float shadow_terminator_geometry_offset = 0.1f;
  uint32_t shadow_caster_id = 0xFFFFFFFFu;
  uint32_t shadow_blocker_set = 0;
  int raycast_batch_id = 0;
  bool casts_shadow = true;
  bool visible_raycast = false;
  bool raycast_only_alpha = false;
  bool needs_surface_normals = true;
  const gpu::BottomLevelAS *shared_blas = nullptr;
  const Mesh *shared_mesh = nullptr;
  GPUHardwareRaytraceShadowAlpha shadow_alpha;
};

struct GPUHardwareRaytraceForwardBindings {
  gpu::TopLevelAS *tlas = nullptr;
  gpu::StorageBuf *casters = nullptr;
  gpu::StorageBuf *uvs = nullptr;
  gpu::StorageBuf *alpha = nullptr;
  gpu::StorageBuf *proxies = nullptr;
  gpu::StorageBuf *normal_ranges = nullptr;
  gpu::StorageBuf *smooth_normals = nullptr;
  uint32_t shadow_geometry_flags = 0;
};

bool GPU_hardware_raytrace_forward_bindings(GPUHardwareRaytraceScene *scene,
                                           GPUHardwareRaytraceForwardBindings &r_bindings);
GPUHardwareRaytraceScene *GPU_hardware_raytrace_empty_scene();
struct GPUHardwareRaytraceAttributeSource {
  const Mesh *mesh;
  const gpu::Batch *batch;
  uint32_t subdiv_corners_num = 0;

  bool operator==(const GPUHardwareRaytraceAttributeSource &) const = default;
};
/** Extract an owned, tightly packed float attribute if it fits the component limit. */
using GPUHardwareRaytraceSubdivAttributeFn = gpu::VertBuf *(*)(const Mesh &mesh,
                                                               UString name,
                                                               int max_components);
gpu::StorageBuf *GPU_hardware_raytrace_attributes_update(
    GPUHardwareRaytraceScene &scene,
    Span<GPUHardwareRaytraceAttributeSource> sources,
    Span<UString> names,
    bool geometry_dirty,
    GPUHardwareRaytraceSubdivAttributeFn extract_subdiv_attribute = nullptr);

struct GPUHardwareRaytraceShadowTintCapture {
  gpu::StorageBuf *hits = nullptr;
  gpu::StorageBuf *rays = nullptr;
  gpu::StorageBuf *count = nullptr;
  int2 offset = int2(0);
  int2 extent = int2(0);
  int samples = 1;
  int hit_capacity = 0;
  /* Only for tiles with independent capture storage and disjoint visibility rectangles. */
  bool allow_batch = false;
  /* Optional GPU-computed bounds rectangle and indirect dispatch for zero-readback tracing. */
  gpu::StorageBuf *indirect_dispatch = nullptr;
  gpu::StorageBuf *indirect_bounds = nullptr;
};

struct GPUHardwareRaytraceDirectionalShadowParams {
  bool world_position_receiver = false;
  gpu::Texture *receiver_id_tx = nullptr;
  gpu::Texture *shadow_overlap_tx = nullptr;
  uint2 shadow_link_mask = uint2(0xFFFFFFFFu);
  bool classify_shadow = false;
  bool use_receiver_surface_depth = false;
  gpu::Texture *depth_tx = nullptr;
  gpu::Texture *gbuf_header_tx = nullptr;
  gpu::Texture *gbuf_normal_tx = nullptr;
  gpu::Texture *prepass_normal_tx = nullptr;
  bool use_prepass_receiver = false;
  gpu::Texture *shadow_visibility_tx = nullptr;
  gpu::StorageBuf *world_sunlight_direction_buf = nullptr;
  float4x4 viewinv = float4x4::identity();
  float4x4 wininv = float4x4::identity();
  int2 full_resolution = int2(1);
  int shadow_layer = 0;
  int world_sun_slot = -1;
  float3 light_direction = float3(0.0f, 0.0f, 1.0f);
  float normal_bias = 1.0e-3f;
  float shadow_angle = 0.0f;
  int sample_count = 1;
  /** Nuru: glass transmission color saturation for the tinted shadow (0..1). */
  float color_intensity = 0.5f;
  /** Nuru: blend opaque HWRT shadows (0) with transparent transmission shadows (1). */
  float shadow_transparency = 1.0f;
  uint32_t sample_index = 0;
  GPUHardwareRaytraceShadowTintCapture tint;
};

struct GPUHardwareRaytraceLocalShadowLight {
  /* Nonempty for a bounded raster receiver dispatch. Packed hit buffers use full coverage. */
  int4 receiver_rect = int4(0);
  float influence_radius = 0.0f;
  uint2 shadow_link_mask = uint2(0xFFFFFFFFu);
  int shadow_layer = 0;
  uint32_t light_type = 0;
  float3 light_position = float3(0.0f);
  float shadow_radius = 0.0f;
  float3 light_x_axis = float3(1.0f, 0.0f, 0.0f);
  float area_size_x = 0.0f;
  float3 light_y_axis = float3(0.0f, 1.0f, 0.0f);
  float area_size_y = 0.0f;
  float3 shadow_offset = float3(0.0f);
  float area_shadow_scale = 1.0f;
};

struct GPUHardwareRaytraceLocalShadowParams {
  Span<GPUHardwareRaytraceLocalShadowLight> lights;
  bool world_position_receiver = false;
  gpu::Texture *receiver_id_tx = nullptr;
  gpu::Texture *shadow_overlap_tx = nullptr;
  bool classify_shadow = false;
  bool use_receiver_surface_depth = false;
  gpu::Texture *depth_tx = nullptr;
  gpu::Texture *gbuf_header_tx = nullptr;
  gpu::Texture *gbuf_normal_tx = nullptr;
  gpu::Texture *prepass_normal_tx = nullptr;
  bool use_prepass_receiver = false;
  gpu::Texture *shadow_visibility_tx = nullptr;
  float4x4 viewinv = float4x4::identity();
  float4x4 wininv = float4x4::identity();
  int2 full_resolution = int2(1);
  int sample_count = 1;
  float color_intensity = 0.5f;
  float shadow_transparency = 1.0f;
  uint32_t sample_index = 0;
  GPUHardwareRaytraceShadowTintCapture tint;
};

struct GPUHardwareRaytraceSceneStats {
  int geometry_count = 0;
  int instance_count = 0;
  int built_blas_count = 0;
  bool built_scene = false;
};

struct GPUHardwareRaytraceSceneUpdateParams {
  bool update_tlas = true;
  bool update_material_data = true;
  /** Instance transforms changed. Refresh world-space geometry. */
  bool update_world_geometry_data = true;
  /** Entries whose geometry may have changed. The backend compares the current batch with
   * the cache and refreshes the BLAS, TLAS and shading data when their inputs change. */
  Span<int> rebuild_blas_indices;
  /** Entries sharing a PT BLAS whose handle swapped or whose BLAS was refitted in place. */
  Span<int> update_shared_blas_indices;
};

struct GPUHardwareRaytraceScene;

GPUHardwareRaytraceScene *GPU_hardware_raytrace_scene_build(
    Span<GPUHardwareRaytraceSceneEntry> entries, GPUHardwareRaytraceSceneStats *r_stats = nullptr);
bool GPU_hardware_raytrace_scene_update(GPUHardwareRaytraceScene *scene,
                                     Span<GPUHardwareRaytraceSceneEntry> entries,
                                     const GPUHardwareRaytraceSceneUpdateParams &update_params,
                                     GPUHardwareRaytraceSceneStats *r_stats = nullptr);
bool GPU_hardware_raytrace_scene_trace_directional_shadow(
    GPUHardwareRaytraceScene *scene, const GPUHardwareRaytraceDirectionalShadowParams &params);
bool GPU_hardware_raytrace_scene_trace_local_shadow(
    GPUHardwareRaytraceScene *scene, const GPUHardwareRaytraceLocalShadowParams &params);
bool GPU_hardware_raytrace_scene_shadow_batch_begin(GPUHardwareRaytraceScene *scene);
bool GPU_hardware_raytrace_scene_shadow_batch_end(GPUHardwareRaytraceScene *scene);
void GPU_hardware_raytrace_scene_free(GPUHardwareRaytraceScene *scene);

}  // namespace blender
