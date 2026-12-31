/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Eevee path tracing scene data and transport.
 */

#pragma once

#include <climits>
#include <memory>
#include <optional>
#include <string>

#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_vector.hh"

#include "DRW_gpu_wrapper.hh"
#include "DNA_image_types.h"
#include "DNA_mesh_types.h"
#include "DNA_scene_types.h"
#include "GPU_index_buffer.hh"
#include "GPU_ray_tracing.hh"
#include "GPU_rt_pipeline.hh"
#include "GPU_shader.hh"
#include "GPU_vertex_buffer.hh"
#include "draw_handle.hh"
#include "draw_pass.hh"

#include "eevee_pathtracing_shared.hh"
#include "eevee_pathtracing_volume.hh"
#include "eevee_raytrace_shared.hh"
#include "eevee_sync.hh"

struct Object;
struct Mesh;
struct ModifierData;
struct ParticleSystem;

namespace blender::eevee {

class Instance;
class DeferredLayer;
class VolumeModule;
struct ObjectHandle;
struct HairParticleInfo;

struct ImageAvgKey {
  const blender::Image *image = nullptr;
  int framenr = 0;

  uint64_t hash() const
  {
    const uint64_t h0 = uint64_t(uintptr_t(image));
    const uint64_t h1 = uint64_t(uint32_t(framenr)) * 0x9e3779b97f4a7c15ULL;
    return h0 ^ (h1 + 0x9e3779b97f4a7c15ULL + (h0 << 6u) + (h0 >> 2u));
  }

  friend bool operator==(const ImageAvgKey &a, const ImageAvgKey &b) = default;
};

struct MatTexSlotEntry {
  const blender::Image *image = nullptr;
  ImageUser iuser = {};
  bool has_iuser = false;
  int framenr = 0;
};

struct ImageAvgEntry {
  float4 avg = float4(0.8f, 0.8f, 0.8f, 1.0f);
  int64_t changeset_id = -1;
};

struct ImageAverageCache {
  Map<ImageAvgKey, ImageAvgEntry> entries;
  Set<blender::Image *> pending;
  bool defer = false;
  int current_frame = 0;
};

template<typename T> class PTDeviceStorageBuffer : NonMovable, NonCopyable {
 private:
  gpu::StorageBuf *ssbo_ = nullptr;
  int64_t len_ = 0;
  const char *name_ = "PTDeviceStorageBuf";

  void reallocate(int64_t new_size)
  {
    if (ssbo_) {
      GPU_storagebuf_free(ssbo_);
    }
    len_ = new_size;
    ssbo_ = GPU_storagebuf_create_ex(sizeof(T) * size_t(new_size), nullptr, GPU_USAGE_DEVICE_ONLY, name_);
  }

 public:
  explicit PTDeviceStorageBuffer(const char *name = nullptr)
  {
    if (name) {
      name_ = name;
    }
    reallocate(1);
  }

  ~PTDeviceStorageBuffer()
  {
    GPU_storagebuf_free(ssbo_);
  }

  void resize(int64_t new_size)
  {
    BLI_assert(new_size > 0);
    if (new_size != len_) {
      reallocate(new_size);
    }
  }

  /* Allocation failure is sticky on a Vulkan buffer. A same-size retry needs a new one. */
  void discard()
  {
    reallocate(1);
  }

  bool update_sub(int64_t element_offset, int64_t element_count, const T *data)
  {
    BLI_assert(element_offset >= 0 && element_count >= 0 && element_offset + element_count <= len_);
    if (element_count == 0) {
      return true;
    }
    return GPU_storagebuf_update_sub(ssbo_,
                                     size_t(element_offset) * sizeof(T),
                                     size_t(element_count) * sizeof(T),
                                     data);
  }

  void clear_to_zero()
  {
    GPU_storagebuf_clear_to_zero(ssbo_);
  }

  int64_t size() const
  {
    return len_;
  }

  operator gpu::StorageBuf *() const
  {
    return ssbo_;
  }

  gpu::StorageBuf **operator&()
  {
    return &ssbo_;
  }
};

struct RptePersistentHistory {
  std::unique_ptr<PTDeviceStorageBuffer<PtRestirReservoir>> prev_reservoirs;
  std::unique_ptr<PTDeviceStorageBuffer<uint4>> prev_geometry;
  size_t px_size = 0;
  bool valid = false;

  void reset()
  {
    prev_reservoirs.reset();
    prev_geometry.reset();
    px_size = 0;
    valid = false;
  }

  bool matches(size_t needed) const
  {
    return valid && px_size == needed && prev_reservoirs && prev_geometry &&
           size_t(prev_reservoirs->size()) == needed &&
           size_t(prev_geometry->size()) == needed;
  }
};

struct ComponentsPersistentHistory {
  std::unique_ptr<draw::Texture> prev_components_tx;
  int2 extent = int2(0);
  bool valid = false;

  void reset()
  {
    prev_components_tx.reset();
    extent = int2(0);
    valid = false;
  }
};

struct VolumePersistentHistory {
  std::unique_ptr<draw::Texture> scatter_tx;
  std::unique_ptr<draw::Texture> extinction_tx;
  int3 tex_size = int3(0);
  float4x4 history_viewmat = float4x4::zero();
  float4x4 history_winmat_stable = float4x4::identity();
  float history_depth_near = 0.0f;
  float history_depth_far = 0.0f;
  float history_depth_distribution = 0.0f;
  int history_frame_count = 0;
  bool history_camera_is_perspective = false;
  bool valid = false;

  void reset()
  {
    scatter_tx.reset();
    extinction_tx.reset();
    tex_size = int3(0);
    history_frame_count = 0;
    valid = false;
  }
};

struct TaaPersistentHistory {
  std::unique_ptr<draw::Texture> history_tx;
  std::unique_ptr<draw::Texture> outline_history_tx;
  int2 extent = int2(0);
  float2 prev_jitter = float2(0.0f);
  bool valid = false;

  void reset()
  {
    history_tx.reset();
    outline_history_tx.reset();
    extent = int2(0);
    prev_jitter = float2(0.0f);
    valid = false;
  }
};

/* Only the denoiser and motion state survive between consecutive frames of an animation.
 * Scene geometry, sampling buffers and film accumulation belong to the current instance. */
struct PathTracingHistory {
  float4x4 prev_world_to_view = float4x4::identity();
  float4x4 prev_view_to_clip = float4x4::identity();
  float2 prev_jitter = float2(0.0f);
  float prev_sample_time = 0.0f;
  bool has_prev = false;
  float3 prev_cam_pos = float3(0.0f);
  float3 prev_cam_forward = float3(0.0f, 0.0f, -1.0f);
  float4x4 prev_cam_viewinv = float4x4::identity();
  bool has_cam_pose = false;
  std::unique_ptr<PTDeviceStorageBuffer<SharcSlot>> persisted_sharc_buf;
  RptePersistentHistory persisted_rpte;
  ComponentsPersistentHistory persisted_components;
  VolumePersistentHistory persisted_volume;
  TaaPersistentHistory persisted_taa;
  Map<draw::ObjectKey, float4x4> prev_object_to_world;
  /* Independent of EEVEE's looping viewport sample index. */
  uint frame_counter = 0;
  int last_render_frame = -1;
  uint32_t camera_uid = 0;
  int2 film_extent = int2(0);
  int2 film_offset = int2(0);
  int2 nrd_extent = int2(0);
  bool nrd_session_started = false;
  uint64_t last_lighting_hash = 0;
  Vector<float4> last_world_capture;
  uint64_t last_visibility_hash = 0;
  uint32_t last_light_count = 0;
  uint2 bounce_limits = uint2(0);
  bool shadows_enabled = true;
  uint64_t last_sharc_light_hash = 0;
  float prev_sharc_scale_eff = 1.0f;
  float prev_sharc_roughness = 0.35f;
  PathTracingEEVEE_DenoiserBackend prev_denoiser = PATHTRACING_EEVEE_DENOISER_NONE;
  bool prev_shared_lighting = false;
  bool prev_camera_alpha_peel = false;
  bool prev_filter_scatter_sun = false;
  bool prev_sigma_sun = false;
  bool prev_split_world_sun = false;
  bool prev_split_local_diffuse = false;
  bool has_denoiser_prev = false;
  int prev_dlss_preset = 0;
  PathTracingEEVEE_DenoiserBackend prev_user_denoiser_pref = PATHTRACING_EEVEE_DENOISER_AUTO;
  uint sharc_train_index = 0;
  double prev_wall_time = 0.0;
};

class PathTracingModule {
 private:
  template<typename T> using DeviceStorageBuffer = PTDeviceStorageBuffer<T>;

  struct GeometryKey {
    uint8_t kind = 0; /* 0=SharedMesh, 1=ObjectEvalMesh, 2=SharedCurves, 3=ObjectEvalCurves, 4=DupliEvalMesh, 5=DupliEvalCurves, 6=ParticlePaths */
    uint64_t id = 0;
    uint64_t hash() const
    {
      const uint64_t h = id ^ (uint64_t(kind) * 0x9e3779b97f4a7c15ULL);
      return h ^ (h >> 33u);
    }
    friend bool operator==(const GeometryKey &a, const GeometryKey &b) = default;
  };

  struct ObjectGeometry {
    std::shared_ptr<gpu::BottomLevelAS> blas;
    const Mesh *mesh = nullptr;
    const void *positions = nullptr;
    const void *corner_tris = nullptr;
    const void *curve_key = nullptr;
    int cached_tri_count = -1;
    int cached_vert_count = -1;
    std::optional<bke::MeshNormalDomain> cached_normal_domain;
    uint64_t cached_content_hash0 = 0;
    uint64_t cached_content_hash1 = 0;
    uint64_t cached_normal_hash = 0;
    bool has_content_hash = false;
    int planned_curve_tri_count = -1;
    /* 缓存每网格的局部三角形表与偏移，拖动/旋转物体时完全跳过全场景三角形遍历与上传。 */
    Vector<PrimitiveRecord> local_primitives;
    Vector<TriAuxRecord> local_tri_aux;
    Vector<CurveSegRecord> local_curve_segs;
    /* Emitted ribbon lengths determine the index buffer for dynamic curves. */
    Vector<int, 0> curve_point_counts;
    Vector<uint> material_triangles;
    /* Local area distributions shared by all instances, independent of object material overrides. */
    struct LightTriangle {
      double cumulative_area;
      int index;
    };
    Vector<Vector<LightTriangle, 0>, 0> light_triangles;
    int cached_totcol = -1;
    uint primitive_offset = 0;
    uint tri_aux_offset = 0;
    bool needs_tri_aux = false;
    bool has_tri_aux = false;
    /* A write to either shared range needs a new packed layout first. */
    bool shares_gpu_records = false;
    int gpu_primitive_count = 0;
    uint curve_seg_offset = 0;
    int gpu_curve_seg_count = 0;
    bool has_gpu_offset = false;
    bool primitives_dirty = true;
    bool tri_aux_dirty = true;
    bool curve_segs_dirty = true;
    bool cpu_data_released = false;
    bool is_curves = false;
    bool is_two_plane_curves = false;
    const void *cached_corner_verts = nullptr;
    const void *cached_uv_data = nullptr;
    const void *cached_mat_index_data = nullptr;
    bool cached_mesh_needs_tangents = false;
    uint64_t geometry_update_sync = 0;
    uint64_t last_used_sync = 0;
    bool blas_allow_update = false;
    float3 local_min = float3(0.0f);
    float3 local_max = float3(0.0f);

    bool upload_triangles(gpu::VertBuf &positions, int triangle_count, bool allow_update);
    bool upload_indexed_triangles(gpu::IndexBuf &indices,
                                  gpu::VertBuf &positions,
                                  int triangle_count,
                                  bool allow_update);
  };

  Instance &inst_;

  bool enabled_ = false;
  bool scene_only_ = false;
  bool pipeline_pending_ = false;

  gpu::TopLevelASPtr tlas_;
  gpu::TopLevelASPtr empty_tlas_;
  Vector<const gpu::BottomLevelAS *> tlas_instances_;
  /* Keyed by stable GeometryKey so deformed eval meshes reuse BLAS & primitive offsets. */
  Map<GeometryKey, ObjectGeometry> geometry_;

  /* Only valid for fresh immutable BLAS inputs within one scene sync. Mesh ownership,
   * materials, attribute streams and transform history stay per GeometryKey. */
  Map<MeshPositionKey, GeometryKey> static_mesh_inputs_;
  bool upload_mesh_geometry(ObjectGeometry &geometry,
                            const GeometryKey &key,
                            const Mesh &mesh,
                            double *r_vertices_end);

  struct ShellKey {
    draw::ObjectKey object_key;
    int material_slot = 0;
    uint64_t hash() const
    {
      const uint64_t h0 = object_key.hash();
      const uint64_t h1 = uint64_t(uint32_t(material_slot)) * 0x9e3779b97f4a7c15ULL;
      return h0 ^ (h1 + 0x9e3779b97f4a7c15ULL + (h0 << 6u) + (h0 >> 2u));
    }
    friend bool operator==(const ShellKey &a, const ShellKey &b) = default;
  };
  struct ShellGeometry {
    gpu::BottomLevelASPtr blas;
    uint32_t vertex_count = 0;
    uint32_t index_count = 0;
    uint32_t index_start = 0;
    int32_t index_base = 0;
    bool has_elem = false;
    uint64_t last_used_sync = 0;
  };
  Map<ShellKey, ShellGeometry> shell_geometry_;
  int base_instance_count_ = 0;
  int base_material_count_ = 0;
  Vector<const gpu::BottomLevelAS *> base_tlas_instances_;
  bool has_shell_instances_ = false;
  uint64_t shell_sync_id_ = 0;
  bool base_has_transparent_shadows_ = false;

  draw::UniformBuffer<PathTracingData> data_buf_{"PathTracingData"};
  draw::StorageArrayBuffer<InstanceRecord, 1> instance_buf_{"PathTracingInstanceBuf"};
  DeviceStorageBuffer<PrimitiveRecord> primitive_buf_{"PathTracingPrimitiveBuf"};
  draw::StorageArrayBuffer<MaterialRecord, 1> material_buf_{"PathTracingMaterialBuf"};
  draw::StorageArrayBuffer<LightRecord, 1> light_buf_{"PathTracingLightBuf"};
  DeviceStorageBuffer<PathTracingAux> aux_buf_{"PathTracingAuxBuf"};
  DeviceStorageBuffer<PrimarySurfaceRecord> primary_surface_buf_{"PathTracingPrimarySurfaceBuf"};
  size_t aux_buf_gpu_size_ = 0;

  DeviceStorageBuffer<TriAuxRecord> tri_aux_buf_{"PathTracingTriAuxBuf"};
  DeviceStorageBuffer<CurveSegRecord> curve_seg_buf_{"PathTracingCurveSegBuf"};
  bool curve_segs_layout_dirty_ = true;
  bool curve_segs_dirty_ = true;
  bool curve_seg_buf_valid_ = false;

  /* Keep one owned reference per bindless slot, including across navigation-only redraws. */
  Map<ImageAvgKey, int> mat_tex_slices_;
  Vector<MatTexSlotEntry> mat_tex_list_;
  Vector<ImageAvgKey> active_mat_tex_keys_;
  Vector<gpu::Texture *> active_mat_textures_;

  /* The PT BLAS is in mesh order. The draw batches are sorted by material. */
  struct SurfaceBatch {
    gpu::Batch *batch;
    GPUMaterial *material;
    uint resource;
    uint material_index;
    uint triangles;
    draw::ObjectKey object_key;
    int slot = 0;
    bool is_static_clean = false;
    bool instance_dependent = false;
    int ray_type = 0;
    float priority = 1.0f;
    bool camera_view_dependent = false;
    bool in_frustum = true;
  };
  struct SurfaceCacheKey {
    draw::ObjectKey object_key;
    int slot = 0;
    uint64_t hash() const
    {
      const uint64_t h0 = object_key.hash();
      const uint64_t h1 = uint64_t(uint32_t(slot)) * 0x9e3779b97f4a7c15ULL;
      return h0 ^ (h1 + 0x9e3779b97f4a7c15ULL + (h0 << 6u) + (h0 >> 2u));
    }
    friend bool operator==(const SurfaceCacheKey &a, const SurfaceCacheKey &b) = default;
  };
  struct CachedSurfaceAlloc {
    uint4 grid = uint4(0u);
    uint triangles = 0u;
    GPUMaterial *material = nullptr;
    int ray_type = 0;
  };
  Vector<SurfaceBatch> surface_batches_;
  Set<uint> synced_surface_material_indices_;
  Map<SurfaceCacheKey, CachedSurfaceAlloc> prev_surface_alloc_;
  bool surface_cache_valid_ = false;
  bool surface_global_dirty_ = true;
  bool surface_lighting_dirty_ = false;
  struct SyncedSurfaceObject {
    GeometryKey geom_key;
    uint material_offset = 0;
  };
  Map<draw::ObjectKey, SyncedSurfaceObject> surface_object_map_;
  bool has_view_dependent_surfaces_ = false;
  bool refresh_view_surfaces_ = false;
  bool has_surface_view_ = false;
  float4x4 last_surface_viewmat_ = float4x4::identity();
  float4x4 last_surface_winmat_ = float4x4::identity();
  float2 last_surface_uv_scale_ = float2(1.0f);
  float2 last_surface_uv_bias_ = float2(0.0f);
  int2 last_surface_film_extent_ = int2(0);
  int2 last_surface_render_extent_ = int2(0);
  uint64_t surface_compile_generation_ = 0;
  bool surface_compile_pending_ = false;
  int sync_mesh_instance_ = -1;
  draw::StorageScratchBuffer<uint4, 1> surface_samples_{"PathTracingSurfaceSamples"};
  draw::Framebuffer surface_fb_{"PathTracingSurface"};
  draw::PassSimple surface_pass_{"PathTracing.Surface"};

  /* SHaRC 世界空间辐射缓存 */
  std::unique_ptr<DeviceStorageBuffer<SharcSlot>> sharc_buf_;
  DeviceStorageBuffer<SharcSlot> &ensure_sharc_buf()
  {
    if (!sharc_buf_) {
      sharc_buf_ = std::make_unique<DeviceStorageBuffer<SharcSlot>>("PathTracingSharcBuf");
    }
    return *sharc_buf_;
  }
  bool sharc_buf_initialized_ = false;
  bool sharc_reset_pending_ = false;
  bool sharc_decay_pending_ = false;
  bool sequence_cut_detected_ = false;
  draw::PassSimple sharc_resolve_pass_{"PathTracing.SharcResolve"};

  /* Direction proposals only. The phase advances per successful main trace, not per frame. */
  DeviceStorageBuffer<uint> sky_guide_buf_{"PathTracingSkyGuide"};
  uint sky_guide_phase_ = 0;

  /* ReGIR 1.3 Onion 360° 洋葱直接光网格 */
  draw::StorageArrayBuffer<NEEATTileSlot, 1> neeat_tile_buf_{"PathTracingNEEATTileBuf"};
  draw::StorageArrayBuffer<float4, 1> regir_onion_buf_{"PathTracingReGIROnionBuf"};
  size_t neeat_tile_gpu_size_ = 0;
  uint onion_cell_count_ = 0;
  float prev_onion_cell_size_ = -1.0f;
  float onion_cubic_root_factor_ = 0.0f;
  float onion_linear_factor_ = 0.0f;
  uint onion_num_layer_groups_ = 0;
  draw::PassSimple neeat_resolve_pass_{"PathTracing.NEEATResolve"};

  /* SER (RayGen + HitObject + ReorderThread) 后端；不支持时走同一套 Slang 源码编译的 Compute RayQuery。 */
  gpu::RTPipeline *rt_pipeline_ = nullptr;
  gpu::RTPipeline *rt_ser_surface_pipeline_ = nullptr;
  gpu::RTPipeline *rt_ser_simple_vol_pipeline_ = nullptr;
  gpu::RTPipeline *rt_compute_pipeline_ = nullptr;
  gpu::RTPipeline *rt_surface_pipeline_ = nullptr;
  gpu::RTPipeline *rt_simple_vol_pipeline_ = nullptr;
  gpu::RTPipeline *rt_shadow_pipeline_ = nullptr;
  std::unique_ptr<draw::UniformBuffer<PathTracingData>> sub_data_bufs_[16];
  draw::StorageArrayBuffer<uint32_t, 4> pt_shadow_alpha_buf_{"PTShadowAlphaBuf"};
  bool pt_shadow_has_alpha_ = false;
  bool pt_shadow_has_hidden_ = false;
  draw::StorageArrayBuffer<uint32_t, 4> pt_raycast_attr_buf_{"PTRaycastAttrBuf"};
  bool pt_raycast_attr_valid_ = false;
  Vector<UString> pt_raycast_attr_names_;
  Vector<GeometryKey> pt_raycast_attr_keys_;
  Vector<const Mesh *> pt_raycast_attr_meshes_;
  Vector<uint64_t> pt_raycast_attr_syncs_;
  Vector<bool> pt_raycast_attr_vis_;
  draw::StorageArrayBuffer<uint, 4> pt_forward_dummy_u32_buf_{"PTForwardDummyU32Buf"};
  draw::Texture pt_shadow_dummy_2d_tx_{"PTShadowDummy2D"};
  draw::Texture pt_shadow_dummy_uint_tx_{"PTShadowDummyUint"};
  draw::Texture pt_shadow_dummy_arr_tx_{"PTShadowDummyArr"};
  draw::Texture pt_shadow_dummy_uarr_tx_{"PTShadowDummyUArr"};
  draw::Texture pt_shadow_dummy_overlap_tx_{"PTShadowDummyOverlap"};
  draw::Texture pt_shadow_dummy_mat_tx_{"PTShadowDummyMat"};
  float max_shadow_terminator_cutoff_ = 0.0f;
  bool has_volumes_ = false;
  bool has_gpu_froxel_volumes_ = false;
  /* Keep rejected objects across syncs which reuse the PT scene. The rasterized volume
   * prepass can still run for other objects that share the same froxel textures. */
  Set<const Object *> rejected_volume_objects_;
  bool gpu_froxel_emit_cam_only_ = false;
  int gpu_froxel_emit_cam_only_count_ = 0;
  bool has_real_vdb_volumes_ = false;
  float gpu_froxel_anisotropy_sum_ = 0.0f;
  int gpu_froxel_anisotropy_count_ = 0;
  struct DeferredProcVolume {
    Object *ob = nullptr;
    const Mesh *mesh = nullptr;
    const bNode *vn = nullptr;
    float3 lmin = float3(0.0f);
    float3 lmax = float3(0.0f);
    float anisotropy = 0.0f;
    float3 sigma_s = float3(0.0f);
    float3 sigma_a = float3(0.0f);
    float3 emission = float3(0.0f);
    float blackbody_intensity = 0.0f;
    float3 blackbody_tint = float3(1.0f);
    float temperature_kelvin = 1000.0f;
    bool hide_camera = false;
    bool emit_cam_only = false;
    bool mesh_geo_dirty = false;
    uint recv_ls = 0u;
    uint world_off = 0u;
    Vector<std::pair<draw::ObjectKey, float4x4>> instances;
  };
  Vector<DeferredProcVolume> deferred_proc_volumes_;
  struct PanoFaceHistory {
    float4x4 prev_world_to_view = float4x4::identity();
    float4x4 prev_view_to_clip = float4x4::identity();
    float2 prev_jitter = float2(0.0f);
    uint frame_counter = 0u;
    bool has_prev = false;
  };
  std::array<PanoFaceHistory, 6> pano_face_history_;
  std::array<char, 6> pano_face_tokens_{};
  int active_face_ = 4; /* PANORAMIC_FACE_NEG_Z */
  bool is_first_pano_face_ = true;
  gpu::RTPipeline *sharc_train_pipeline_ = nullptr;
  gpu::RTPipeline *rpte_dupmap_pipe_ = nullptr;
  gpu::RTPipeline *rpte_temporal_pipe_ = nullptr;
  gpu::RTPipeline *rpte_spatial_pipe_ = nullptr;
  gpu::RTPipeline *rpte_resolve_pipe_ = nullptr;
  /* 延迟释放队列：保证 WorkInFlight(3) 在途命令执行完毕后再销毁旧 TLAS 与纹理 */
  struct RetiredTlas {
    gpu::TopLevelASPtr tlas;
    int frames_left = 4;
  };
  struct RetiredTexture {
    gpu::Texture *tex = nullptr;
    int frames_left = 4;
  };
  struct RetiredGeometry {
    std::shared_ptr<gpu::BottomLevelAS> blas;
    int frames_left = 4;
  };
  Vector<RetiredTlas> retired_tlas_;
  Vector<RetiredTexture> retired_textures_;
  Vector<RetiredGeometry> retired_geometry_;
  /* Per-sync deterministic slot assignment for procedural dupli prototypes
   * so GN meshes that allocate a fresh Mesh* every frame keep a stable GeometryKey. */
  Map<std::pair<uint32_t, uintptr_t>, uint32_t> dupli_proto_slots_;
  Map<uint32_t, uint32_t> dupli_proto_counts_;
  int64_t wasted_primitive_tris_ = 0;
  /* BSL Prepass 解包的 7 张标准 float4 纹理，供 VKRTPipeline(Slang) 直接读取。 */
  draw::Texture gbuf_pos_t_tx_ = {"PathTracingGbufPosT"};
  draw::Texture gbuf_norm_rough_tx_ = {"PathTracingGbufNormRough"};
  draw::Texture gbuf_diff_tx_ = {"PathTracingGbufDiff"};
  draw::Texture gbuf_spec_tx_ = {"PathTracingGbufSpec"};
  draw::Texture gbuf_emis_trans_tx_ = {"PathTracingGbufEmisTrans"};
  draw::Texture gbuf_motion_tx_ = {"PathTracingGbufMotion"};
  draw::Texture prev_motion_tx_ = {"PathTracingPrevMotion"};
  bool prev_motion_valid_ = false;
  int2 prev_motion_extent_ = int2(0);
  draw::Texture hist_age_tx_[2] = {{"PathTracingHistAge0"}, {"PathTracingHistAge1"}};
  int hist_age_ping_ = 0;
  draw::Texture gbuf_trans_tx_ = {"PathTracingGbufTrans"};
  draw::PassSimple unpack_pass_{"PathTracing.GbufUnpack"};
  draw::PassSimple components_pass_{"PathTracing.Components"};
  draw::Texture prev_components_tx_{"PathTracing.PrevComponents"};
  bool components_history_valid_ = false;
  bool components_history_restored_ = false;
  VolumePersistentHistory pending_volume_history_;
  draw::PassSimple taa_pass_{"PathTracing.TAA"};
  draw::PassSimple taa_outline_pass_{"PathTracing.TaaOutline"};
  draw::Texture taa_history_tx_{"PathTracing.TaaHistory"};
  draw::Texture taa_outline_history_tx_{"PathTracing.TaaOutlineHistory"};
  draw::Texture taa_scratch_tx_{"PathTracing.TaaScratch"};
  bool taa_history_restored_ = false;
  bool taa_outline_history_restored_ = false;
  bool taa_frame_valid_ = false;
  bool taa_outline_frame_valid_ = false;
  float2 taa_prev_jitter_ = float2(0.0f);
  float2 taa_velocity_scale_ = float2(1.0f, 0.0f);
  bool taa_use_deform_mv_ = false;
  float4x4 taa_prev_world_to_view_ = float4x4::identity();
  float4x4 taa_prev_view_to_clip_ = float4x4::identity();
  int prev_volume_mode_ = -1;

  draw::StorageArrayBuffer<LightBVHNode, 1> light_bvh_buf_{"PathTracingLightBVHBuf"};
  draw::StorageArrayBuffer<uint, 4> light_bvh_indices_buf_{"PathTracingLightBVHIdxBuf"};
  draw::StorageArrayBuffer<uint, 4> sun_light_indices_buf_{"PathTracingSunIdxBuf"};
  Vector<LightBVHNode> light_bvh_nodes_;
  Vector<uint> light_bvh_indices_;
  Vector<uint> sun_light_indices_;
  bool light_upload_pending_ = false;
  struct LocalLightBounds {
    float3 bmin;
    float3 bmax;
    float3 centroid;
    float3 axis;
    float theta_o;
    float theta_e;
    float flux;
    uint light_index;
  };
  Vector<LocalLightBounds> local_unshadowed_bounds_;
  Vector<LocalLightBounds> local_shadowed_bounds_;

  Vector<InstanceRecord> instances_;
  Vector<MaterialRecord> materials_;
  Vector<LightRecord> lights_;
  /* 自发光三角形与 64-三角形 LightCluster LOD 分别收集，end_sync 时统一编入 LightBVH。 */
  struct MeshLightSlot {
    int slot;
    float3 color;
    float luminance;
    double cumulative_flux;
  };
  struct MeshLightInstance {
    uint instance_id;
    bool visible_volume;
    Vector<MeshLightSlot, 1> slots;
    uint2 excluded_shadow_sets = uint2(0u);
    uint2 excluded_light_sets = uint2(0u);
    uint count = 0;
    uint start = 0;
    uint draws = 0;
  };
  Vector<MeshLightInstance> mesh_light_instances_;
  int mesh_light_budget_ = 0;
  Vector<LightRecord> emissive_lights_;
  Vector<LocalLightBounds> emissive_light_bounds_;
  Vector<LightRecord> emissive_clusters_;
  Vector<LocalLightBounds> emissive_cluster_bounds_;
  /* Debug metadata for the material dump (EEVEE_PT_DUMP_MATERIALS). */
  Vector<std::string> material_names_;
  Vector<int> material_is_fallback_;

  PathTracingHistory history_;
  PathTracingHistory *animation_slot_ = nullptr;
  float denoising_range_ = 1.0e6f;
  /* Match VelocityModule's keys for linked duplicates and geometry node instances. */
  Map<draw::ObjectKey, float4x4> current_object_to_world_;
  uint64_t sync_id_ = 0;
  bool lighting_reset_pending_ = false;
  bool history_reset_pending_ = false;

  /* Static-scene caching: the TLAS and the scene SSBOs only need rebuilding when the
   * dependency graph actually changes. Pure camera navigation leaves the depsgraph update
   * count untouched, so we can skip the whole sync (mesh traversal, BLAS build, TLAS build,
   * buffer uploads) and make viewport orbiting essentially free. Any object transform,
   * geometry, material or light edit bumps the depsgraph count and triggers a full re-sync. */
  uint64_t last_depsgraph_update_ = 0;
  bool geometry_upload_failed_ = false;
  bool skip_sync_ = false;
  bool incremental_transform_sync_ = false;
  bool incremental_aborted_ = false;
  bool last_sync_had_curves_ = false;
  bool shadow_pipeline_pending_ = false;
  int synced_incremental_instances_ = 0;
  uint64_t shadow_alpha_cache_sig_ = 0;
  Map<draw::ObjectKey, int> object_to_instance_idx_;
  /* Draw reuses a temporary Object and instance lists for duplis. Only ordinary
   * evaluated Object pointers remain valid until end_sync. */
  struct ReplayKey {
    draw::ObjectKey first;
    const void *data;
    int count;

    explicit ReplayKey(const draw::ObjectRef &ref)
        : first(draw::ObjectRef(ref, 0), 0), data(ref.object->data), count(ref.instances_count())
    {
    }

    bool operator==(const ReplayKey &) const = default;
    uint64_t hash() const
    {
      return get_default_hash(first.hash(), data, count);
    }
  };
  enum class ReplayKind : uint8_t { Object, Surface, Curves };
  struct ReplayCommand {
    Object *object;
    int dupli;
    ReplayKind kind;
    int index;
  };
  struct IncrementalReplaySurface {
    draw::ResourceHandleRange res_handle;
    uint recalc;
    int slot = 0;
    gpu::Batch *batch = nullptr;
    GPUMaterial *material = nullptr;
  };
  struct IncrementalReplayCurves {
    ModifierData *md = nullptr;
    ParticleSystem *psys = nullptr;
    uint recalc_flags = 0;
    uint sub_key = 0;
    bool has_hair_particle = false;
  };
  Vector<ReplayCommand> replay_commands_;
  Vector<ReplayKey> replay_duplis_;
  Vector<IncrementalReplaySurface> incremental_replay_surfaces_;
  Vector<IncrementalReplayCurves> incremental_replay_curves_;
  bool has_moving_instance_ = false;
  /* 场景中存在玻璃/透明材质时开启透射阴影步进；纯不透明场景保持 0 额外开销。 */
  bool has_transparent_shadows_ = false;
  bool has_deferred_alpha_ = false;
  bool has_shadow_catcher_ = false;
  bool has_light_linking_ = false;

  DeviceStorageBuffer<uint4> caustic_buf_{"PathTracingCausticBuf"};
  bool caustic_buf_initialized_ = false;
  float3 caustic_bounds_min_ = float3(1e30f);
  float3 caustic_bounds_max_ = float3(-1e30f);
  bool has_caustic_glass_ = false;

  draw::StorageArrayBuffer<VolumeRecord, 1> volume_buf_{"PathTracingVolumeBuf"};
  Vector<VolumeRecord> volumes_;
  PTVolumeSubsystem pt_volume_;
  Vector<RawVoxelGridCPU> cpu_vdb_grids_;
  Vector<VolumeGridRecord> vdb_meta_records_;
  Vector<LightRecord> vvl_lights_;

  draw::PassSimple caustic_pass_{"PathTracing.Caustics"};

  DeviceStorageBuffer<RestirGIReservoir> restir_curr_buf_{"PathTracingRestirCurrBuf"};
  DeviceStorageBuffer<RestirGIReservoir> restir_hist_buf_[2] = {
      DeviceStorageBuffer<RestirGIReservoir>{"PathTracingRestirHist0Buf"},
      DeviceStorageBuffer<RestirGIReservoir>{"PathTracingRestirHist1Buf"}};
  size_t restir_buf_gpu_size_ = 0;
  int restir_ping_ = 0;
  bool prev_use_restir_gi_ = false;
  bool restir_reset_pending_ = true;
  draw::PassSimple restir_gi_pass_{"PathTracing.RestirGI"};

  /* ReSTIR PT Enhanced (Stage C2: 纯 device_only 缓冲 + 自逆对合配对表) */
  PTDeviceStorageBuffer<PtRestirReservoir> rpte_res_curr_buf_{"PTRpteRes0"};
  std::unique_ptr<PTDeviceStorageBuffer<PtRestirReservoir>> rpte_res_prev_buf_;
  PTDeviceStorageBuffer<uint4> rpte_shift_buf_{"PTRpteShiftBuf"};
  std::unique_ptr<PTDeviceStorageBuffer<uint4>> rpte_temporal_buf_;
  PTDeviceStorageBuffer<uint> rpte_dup_map_buf_{"PTRpteDupMapBuf"};
  draw::StorageArrayBuffer<int32_t, 4> rpte_pairing_buf_{"PTRptePairingBuf"};
  PTDeviceStorageBuffer<uint> rpte_dual_mv_buf_{"PTRpteDualMvBuf"};
  PTDeviceStorageBuffer<PtRestirReservoir> &ensure_rpte_res_prev_buf()
  {
    if (!rpte_res_prev_buf_) {
      rpte_res_prev_buf_ = std::make_unique<PTDeviceStorageBuffer<PtRestirReservoir>>("PTRpteRes1");
    }
    return *rpte_res_prev_buf_;
  }
  PTDeviceStorageBuffer<uint4> &ensure_rpte_temporal_buf()
  {
    if (!rpte_temporal_buf_) {
      rpte_temporal_buf_ = std::make_unique<PTDeviceStorageBuffer<uint4>>("PTRpteTemporalBuf");
    }
    return *rpte_temporal_buf_;
  }
  size_t rpte_px_size_ = 0;
  bool rpte_pairing_uploaded_ = false;
  bool rpte_history_restored_ = false;

  bool prev_composed_valid_ = false;

  /* 仅当网格几何变更/增删时重建并上传 primitive_buf_；纯变换编辑时为 false。 */
  bool primitives_dirty_ = true;
  bool primitives_layout_dirty_ = true;
  bool prim_buf_valid_ = false;
  /* 存稳定 GeometryKey，防止 geometry_ Map 扩容 rehash 或 eval Mesh 换址后失效。 */
  Vector<GeometryKey> active_meshes_;
  Vector<GeometryKey> instance_meshes_;
  Vector<GeometryKey> base_instance_meshes_;
  Vector<draw::ObjectKey> instance_object_keys_;
  Vector<uint> instance_base_vis_masks_;
  uint64_t last_hwrt_scene_signature_ = 0;

  /* Copy of combined_tx (G-Buffer emission) for sampling without a depth read/write hazard. */
  draw::Texture primary_emission_tx_ = {"PathTracingPrimaryEmission"};
  gpu::Texture *refraction_background_tx_ = nullptr;
  bool32_t refraction_background_resolved_ = false;

  /* HDRI world environment used for indirect bounces. Parsed from the World node tree and
   * uploaded to a small GPU texture; cached by image pointer + change-set id. */
  /* 图片均色按 changeset_id 持久缓存，不再每次重同步清空。 */
  ImageAverageCache image_avg_cache_;
  struct SyncedMaterialEntry {
    MaterialRecord record;
    float3 proposal_color;
    std::string name;
    bool is_fallback = false;
    bool has_ray_surface = false;
    bool view_dependent = false;
    bool camera_view_dependent = false;
    bool material_dirty = false;
    bool camera_ray_transparent = false;
    bool shadow_ray_transparent = false;
    bool diffuse_ray_transparent = false;
    bool glossy_ray_transparent = false;
    bool transmission_ray_transparent = false;
    bool instance_dependent = false;
    const bNode *ray_length_map_node = nullptr;
    bool ray_length_invert = false;
  };
  struct PersistentMaterialEntry {
    SyncedMaterialEntry entry;
    uint32_t session_uid = 0;
    uint64_t eval_serial = 0;
    uint64_t last_used_sync = 0;
    bool has_animated_tex = false;
    int sync_frame = 0;
    MatTexSlotEntry base_tex;
    MatTexSlotEntry rough_tex;
    MatTexSlotEntry metal_tex;
    MatTexSlotEntry norm_tex;
    MatTexSlotEntry emis_tex;
    MatTexSlotEntry alpha_tex;
    MatTexSlotEntry trans_tex;
  };
  Map<const blender::Material *, SyncedMaterialEntry> synced_material_cache_;
  Map<uint32_t, PersistentMaterialEntry> persistent_material_cache_;
  struct SharedSurfaceTableKey {
    GeometryKey geom_key;
    Vector<const blender::Material *, 4> materials;
    uint64_t hash() const
    {
      uint64_t h = geom_key.hash();
      for (const blender::Material *m : materials) {
        h = (h * 1099511628211ULL) ^ reinterpret_cast<uintptr_t>(m);
      }
      return h;
    }
    bool operator==(const SharedSurfaceTableKey &o) const
    {
      return geom_key == o.geom_key && materials == o.materials;
    }
  };
  Map<SharedSurfaceTableKey, uint> shared_material_tables_;
  bool mat_textures_dirty_ = true;
  bool has_animated_image_tex_ = false;
  int last_sync_frame_ = INT_MIN;
  int mat_cache_hits_ = 0;
  int mat_cache_misses_ = 0;
  int64_t sync_curve_triangles_ = 0;
  gpu::Texture *world_env_gpu_tx_ = nullptr;
  bool use_captured_world_ = false;
  bool request_world_capture_ = false;
  draw::Texture dummy_world_env_tx_ = {"PathTracingDummyWorldEnv"};
  const blender::Image *world_env_image_ = nullptr;
  int64_t world_env_changeset_ = -1;
  int world_env_frame_ = INT_MIN;
  float3 world_caustic_local_dir_ = float3(0.0f, 0.0f, 1.0f);
  float3 world_caustic_local_flux_ = float3(0.0f);
  /* --- 新增：64x32 HDRI Alias Table 与 SHaRC 自适应尺度跟踪 --- */
  draw::StorageArrayBuffer<EnvAliasRecord, 1> world_env_cdf_buf_{"PathTracingWorldEnvCdf"};
  bool world_env_cdf_valid_ = false;
  int2 world_sun_table_ = int2(0);
  float auto_sharc_scale_ = 1.0f;
  float3 scene_bounds_min_ = float3(1e30f);
  float3 scene_bounds_max_ = float3(-1e30f);
  bool prev_use_sharc_ = false;
  bool taa_history_valid_ = false;
  PathTracingEEVEE_DenoiserBackend resolved_denoiser_ = PATHTRACING_EEVEE_DENOISER_NONE;
  bool reconstruction_pending_ = false;
  bool oidn3_runtime_failed_ = false;
  int compile_done_ = 0;
  int compile_total_ = 0;
  bool denoiser_inputs_pending_ = false;
  bool dlss_rr_runtime_failed_ = false;
  float debug_view_ = 0.0f;
  bool debug_view_was_active_ = false;
  bool camera_moved_ = false;
  int last_pt_spp_ = 1;
  draw::Texture refr_components_tx_ = {"PT.RefractionComponents"};
  bool has_saved_main_components_ = false;
  struct FrameLightingCache {
    draw::Texture comp_tx = {"PTFrameCacheComp"};
    draw::Texture guide_tx = {"PTFrameCacheGuide"};
    draw::Texture rr_beauty_tx = {"PTFrameCacheRRBeauty"};
    draw::Texture fallback_mask_tx = {"PTFrameCacheFallbackMask"};
    int2 extent = int2(0);
    float2 lighting_jitter = float2(0.0f);
    uint lighting_seed = 0u;
    uint lighting_pad0 = 0u;
    uint lighting_vol_pad2 = 0u;
    bool valid = false;
    bool shared_lighting = false;
    bool reconstruct = false;
    bool denoised = false;
  } frame_cache_;
  draw::Texture reuse_dummy_uint_tx_ = {"PTReuseDummyUint"};
  draw::Texture reuse_dummy_uarray_tx_ = {"PTReuseDummyUArray"};
  gpu::Texture *composite_denoised_tx_ = nullptr;
  gpu::Texture *composite_fallback_mask_tx_ = nullptr;

  draw::PassSimple composite_pass_{"PathTracing.Composite"};

  draw::PassSimple validation_pass_{"PathTracing.Validation"};

 public:
  PathTracingModule(Instance &inst) : inst_(inst) {}

  ~PathTracingModule();

  bool init();
  void begin_render_frame(const char *view_name);
  void complete_render_frame();
  void begin_sync();
  void object_sync(draw::ObjectRef &ob_ref);
  /** Add the evaluated strands to the shared acceleration structure. */
  bool curves_sync(const draw::ObjectRef &ob_ref, const HairParticleInfo *hair_particle);
  void end_sync();
  void capture_camera_background();
  void render(draw::View &view,
              draw::View &main_view,
              draw::Framebuffer &combined_fb,
              const float2 &camera_jitter,
              DeferredLayer &layer);
  void render_refraction_layer(draw::View &view,
                               draw::Framebuffer &combined_fb,
                               bool trace_lighting,
                               DeferredLayer &layer);
  void render_sequence_taa(draw::View &view, gpu::Texture *outline_tx = nullptr);
  void set_active_face(int face_id, bool is_first)
  {
    active_face_ = std::clamp(face_id, 0, 5);
    is_first_pano_face_ = is_first;
  }
  bool is_first_panoramic_face() const
  {
    return is_first_pano_face_;
  }

  bool enabled() const
  {
    return enabled_;
  }
  bool needs_vector_pass() const;
  bool uses_world_capture() const
  {
    return enabled_ && use_captured_world_;
  }
  bool needs_world_capture() const
  {
    return uses_world_capture() && request_world_capture_;
  }
  void capture_world(gpu::Texture *cubemap);
  bool sequence_render_active() const;
  bool sequence_unbiased_final() const;
  bool sequence_fast_1spp() const;
  bool should_discard_film_sample() const;
  bool is_first_kept_sequence_sample() const;
  bool validation_overlay_active() const;
  void consume_pending_volume_history(VolumeModule &volume);
  struct PTShadowForwardBindings {
    gpu::TopLevelAS *tlas = nullptr;
    gpu::StorageBuf *instances = nullptr;
    gpu::StorageBuf *primitives = nullptr;
    gpu::StorageBuf *tri_aux = nullptr;
    gpu::StorageBuf *materials = nullptr;
    gpu::StorageBuf *surface_samples = nullptr;
    gpu::StorageBuf *shadow_alpha = nullptr;
    uint32_t shadow_geometry_flags = 0u;
  };
  bool has_pt_hardware_shadow_pipeline() const;
  bool can_use_pt_hardware_shadows() const;
  bool fill_pt_shadow_forward_bindings(PTShadowForwardBindings &r_bindings);
  gpu::StorageBuf *update_raycast_attributes(Span<UString> names, bool geometry_dirty);
  void sync_shadow_shells();
  void ensure_surfaces_evaluated();
  bool render_hardware_shadows(draw::View &view,
                               gpu::Texture *depth_tx,
                               gpu::Texture *visibility_tx,
                               gpu::Texture *overlap_tx,
                               int2 extent,
                               bool from_prepass,
                               gpu::Texture *hit_world_pos_tx,
                               gpu::Texture *hit_normal_tx,
                               gpu::Texture *hit_identity_tx,
                               bool request_overlap,
                               gpu::Texture *receiver_mask_tx = nullptr);

  bool pipeline_pending() const
  {
    return pipeline_pending_;
  }

  bool images_pending() const
  {
    return enabled_ && !image_avg_cache_.pending.is_empty();
  }

  bool realtime_1spp() const;
  GPUMaterial *surface_shader_get(blender::Material *material);
  void sync_surface(const ObjectHandle &handle, int slot, gpu::Batch *batch, GPUMaterial *material);
  bool camera_moved() const
  {
    return enabled_ && camera_moved_;
  }

  /* True while a Debug View is selected, so callers can skip temporal accumulation of the
   * raw single-frame signal. */
  bool debug_view_active() const
  {
    return enabled_ && debug_view_ > 0.5f;
  }

  int2 trace_extent_get(const int2 &full_extent) const;
  void resolve_denoiser(bool preview = false);
  /** Full-resolution temporal reconstruction consumes combined HDR and separate albedos. */
  bool use_reconstruction() const
  {
    return enabled_ && (resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_DLSS_RR ||
                        resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_OIDN3);
  }
  bool denoise_enabled() const;
  bool use_direct_reconstruction() const;
  std::string compile_status_message() const;
  bool wait_render_pipelines(RenderEngine *engine);
  bool ensure_shadow_pipeline(bool wait_ready);
  bool use_shared_lighting() const;
  bool can_decouple_coverage() const;
  bool needs_gpu_froxel_volume() const;
  bool volume_object_rejected(const Object *ob) const
  {
    return enabled_ && rejected_volume_objects_.contains(ob);
  }
  float2 trace_jitter_get() const;

 private:
  void invalidate_all_temporal_history();
  void invalidate_lighting_history();
  void retire_gpu_resources_tick();
  void reject_geometry(ObjectGeometry &geometry);
  void fail_upload(const char *reason);
  bool sync_acceleration_structure();
  void sync_mesh_lights();
  void update_world_alias_table(MutableSpan<float4> pixels, int dst_w, int dst_h);
  void build_mesh_light_records(MeshLightInstance &light);
  void cluster_mesh_lights(uint inst_em_start, uint inst_em_count);
  struct ComputeShader {
    const char *name;
    Span<uint32_t> spv;
    gpu::RTPipeline *&pipeline;
  };
  struct SerShader {
    const char *name;
    Span<uint32_t> raygen_spv;
    gpu::RTPipeline *&pipeline;
  };
  bool use_surface_shader() const;
  bool use_simple_vol_shader() const;
  bool use_ser_pipeline() const;
  ComputeShader trace_compute_shader();
  SerShader trace_ser_shader();
  bool request_viewport_pipelines();
  bool poll_pipelines_ready(int *r_done = nullptr, int *r_total = nullptr, bool wait_aux = true);
  /** Pass r_pending to poll without waiting. A null result with pending false is a failure. */
  gpu::RTPipeline *trace_pipeline_get(bool *r_pending = nullptr);
  bool use_camera_alpha_peel() const;
  void unpack_gbuffer(draw::View &view, int2 trace_extent, gpu::Texture *fallback_mask_tx = nullptr);
  gpu::RTDispatchBindings trace_bindings(bool reconstruct);
  void resolve_components(draw::View &view,
                          bool temporal,
                          DeferredLayer &layer,
                          int reuse_mode = 0,
                          bool write_cache = false,
                          const float2 &reuse_jitter = float2(0.0f));
  void render_coverage_reuse(draw::View &view,
                             draw::Framebuffer &combined_fb,
                             const float2 &camera_jitter,
                             DeferredLayer &layer);
  void allocate_surfaces();
  void evaluate_surfaces(draw::View &view);
  void light_sync(draw::ObjectRef &ob_ref, int instance_index = 0);
  void build_light_bvh(Span<LocalLightBounds> mesh_bounds);
  uint build_light_bvh_recursive(MutableSpan<LocalLightBounds> bounds,
                                 int start,
                                 int end,
                                 int depth = 0);
  void ensure_active_mat_textures();
  void defer_sync(const draw::ObjectRef &ref, ReplayKind kind, int index = 0);
  void replay_sync();
  void begin_full_sync_state(uint64_t deg_update,
                             bool loaded_images,
                             bool surface_compile_finished);
  void dump_materials() const;
  void rebuild_mesh_primitives(ObjectGeometry &geometry,
                               const Mesh &mesh,
                               int material_slot_count,
                               bool mesh_needs_tangents,
                               bool allow_fast_update);
};

}  // namespace blender::eevee
