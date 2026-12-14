/* SPDX-FileCopyrightText: 2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * The shadow module manages shadow update tagging & shadow rendering.
 */

#pragma once

#include <string>

#include "BLI_pool.hh"
#include "BLI_vector.hh"

#include "GPU_batch.hh"
#include "GPU_shader.hh"

#include "eevee_camera.hh"
#include "eevee_material.hh"
#include "eevee_shadow_shared.hh"
#include "eevee_sync.hh"
#include "eevee_telemetry.hh"
#include "eevee_uniform_shared.hh"

namespace blender::eevee {

class Instance;
class ShadowModule;
class ShadowPipeline;
struct Light;

/* To be applied after view matrix. Follow same order as eCubeFace. */
constexpr static const float shadow_face_mat[6][3][3] = {
    {{+1, +0, +0}, {+0, +1, +0}, {+0, +0, +1}}, /* Z_NEG */
    {{+0, +0, -1}, {-1, +0, +0}, {+0, +1, +0}}, /* X_POS */
    {{+0, +0, +1}, {+1, +0, +0}, {+0, +1, +0}}, /* X_NEG */
    {{+1, +0, +0}, {+0, +0, -1}, {+0, +1, +0}}, /* Y_POS */
    {{-1, +0, +0}, {+0, +0, +1}, {+0, +1, +0}}, /* Y_NEG */
    {{+1, +0, +0}, {+0, -1, +0}, {+0, +0, -1}}, /* Z_POS */
};

/* Converts to [-SHADOW_TILEMAP_RES / 2..SHADOW_TILEMAP_RES / 2] for XY and [0..1] for Z. */
constexpr static const float shadow_clipmap_scale_mat[4][4] = {{SHADOW_TILEMAP_RES / 2, 0, 0, 0},
                                                               {0, SHADOW_TILEMAP_RES / 2, 0, 0},
                                                               {0, 0, 0.5, 0},
                                                               {0, 0, 0.5, 1}};

/* Technique used for updating the virtual shadow map contents. */
enum class ShadowTechnique {
  ATOMIC_RASTER = 0,
  TILE_COPY = 1,
};

using ShadowStatisticsBuf = draw::StorageBuffer<ShadowStatistics>;
using ShadowPagesInfoDataBuf = draw::StorageBuffer<ShadowPagesInfoData>;
using ShadowPageHeapBuf = draw::StorageVectorBuffer<uint, SHADOW_MAX_PAGE>;
using ShadowPageCacheBuf = draw::StorageArrayBuffer<uint2, SHADOW_MAX_PAGE, true>;
using ShadowTileMapDataBuf = draw::StorageVectorBuffer<ShadowTileMapData, SHADOW_MAX_TILEMAP>;
using ShadowTileMapClipBuf = draw::StorageArrayBuffer<ShadowTileMapClip, SHADOW_MAX_TILEMAP, true>;
using ShadowTileDataBuf = draw::StorageArrayBuffer<ShadowTileDataPacked, SHADOW_MAX_TILE, true>;
using ShadowRenderViewBuf = draw::StorageArrayBuffer<ShadowRenderView, SHADOW_VIEW_MAX, true>;

/* -------------------------------------------------------------------- */
/** \name Tile-Map
 *
 * Stores indirection table and states of each tile of a virtual shadow-map.
 * One tile-map has the effective resolution of `pagesize * tile_map_resolution`.
 * Each tile-map overhead is quite small if they do not have any pages allocated.
 *
 * \{ */

struct ShadowTileMap : public ShadowTileMapData {
  static constexpr int64_t tile_map_resolution = SHADOW_TILEMAP_RES;
  static constexpr int64_t tiles_count = tile_map_resolution * tile_map_resolution;

  /** Level of detail for clipmap. */
  int level = INT_MAX;
  /** Cube face index. */
  eCubeFace cubeface = Z_NEG;
  /** Cached, used for detecting updates. */
  float4x4 object_mat = float4x4::identity();
  float shadow_map_scale = 1.0f;

 public:
  ShadowTileMap(int tiles_index_) : ShadowTileMapData{}
  {
    tiles_index = tiles_index_;
    /* For now just the same index. */
    clip_data_index = tiles_index_ / SHADOW_TILEDATA_PER_TILEMAP;
    /* Avoid uninitialized data. */
    this->grid_offset = int2(0);
    this->grid_shift = int2(0);
    this->set_dirty();
  }

  void sync_orthographic(const float4x4 &object_mat_,
                         int2 origin_offset,
                         int clipmap_level,
                         float shadow_map_scale,
                         eShadowProjectionType projection_type_,
                         uint2 shadow_set_membership_ = ~uint2(0));

  void sync_cubeface(eLightType light_type_,
                     const float4x4 &object_mat,
                     float near,
                     float far,
                     eCubeFace face,
                     uint2 shadow_set_membership_ = ~uint2(0));

  void debug_draw() const;

  void set_dirty()
  {
    is_dirty = true;
  }

  void set_updated()
  {
    is_dirty = false;
  }
};

/**
 * The tile-maps are managed on CPU and associated with each light shadow object.
 *
 * The number of tile-maps & tiles is unbounded (to the limit of SSBOs), but the actual number
 * used for rendering is caped to 4096. This is to simplify tile-maps management on CPU.
 *
 * At sync end, all tile-maps are grouped by light inside the ShadowTileMapDataBuf so that each
 * light has a contiguous range of tile-maps to refer to.
 */
struct ShadowTileMapPool {
 public:
  /** Limit the width of the texture. */
  static constexpr int64_t maps_per_row = SHADOW_TILEMAP_PER_ROW;

  /** Vector containing available offset to tile range in the ShadowTileDataBuf. */
  Vector<uint> free_indices;
  /** Pool containing shadow tile structure on CPU. */
  Pool<ShadowTileMap> tilemap_pool;
  /** Sorted descriptions for each tile-map in the pool. Updated each frame. */
  ShadowTileMapDataBuf tilemaps_data = {"tilemaps_data"};
  /** Previously used tile-maps that needs to release their tiles/pages. Updated each frame. */
  ShadowTileMapDataBuf tilemaps_unused = {"tilemaps_unused"};
  /** All possible tiles. A range of tiles tile is referenced by a tile-map. */
  ShadowTileDataBuf tiles_data = {"tiles_data"};
  /** Clip range for directional shadows. Updated on GPU. Persistent. */
  ShadowTileMapClipBuf tilemaps_clip = {"tilemaps_clip"};
  /** Texture equivalent of ShadowTileDataBuf but grouped by light. */
  Texture tilemap_tx = {"tilemap_tx"};
  /** Number of free tile-maps at the end of the previous sync. */
  int64_t last_free_len = 0;

 public:
  ShadowTileMapPool();
  void ensure_texture();

  ShadowTileMap *acquire();

  /**
   * Push the given list of ShadowTileMap onto the free stack. Their pages will be free.
   */
  void release(Span<ShadowTileMap *> free_list);

  void end_sync(ShadowModule &module);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shadow Casters & Receivers
 *
 * \{ */

/* Can be either a shadow caster or a shadow receiver. */
struct ShadowObject {
  ResourceHandleRange resource_handle = {};
  bool used = true;
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name ShadowModule
 *
 * Manages shadow atlas and shadow region data.
 * \{ */

class ShadowPunctual;
class ShadowDirectional;

class ShadowModule {
  friend ShadowPunctual;
  friend ShadowDirectional;
  friend ShadowPipeline;
  friend ShadowTileMapPool;

 public:
  /* Shadowing technique. */
  static ShadowTechnique shadow_technique;

  /** Need to be first because of destructor order. */
  ShadowTileMapPool tilemap_pool;

  Pool<ShadowPunctual> punctual_pool;
  Pool<ShadowDirectional> directional_pool;

 private:
  Instance &inst_;

  ShadowSceneData &data_;

  /** Map of shadow casters to track deletion & update of intersected shadows. */
  Map<ObjectKey, ShadowObject> objects_;
  Map<uint64_t, ShadowObject> instance_batches_;

  /* Used to call caster_update_ps_ only once per sync (Initialized on begin_sync). */
  bool update_casters_ = false;

  /* When rendering shadows in a loop, we only tag for usage once and setup multiple times.
   * In this case `run_tagging_` is set to false after the first iteration. */
  bool32_t run_tagging_ = false;

  /* Number of shadow view needed until we have finished the shadow updates. Render only. */
  int needed_views_ = 0;

  /* -------------------------------------------------------------------- */
  /** \name Tile-map Management
   * \{ */

  PassSimple tilemap_setup_ps_ = {"TilemapSetup"};
  PassMain tilemap_usage_ps_ = {"TagUsage"};
  PassSimple tilemap_usage_bake_receiver_ps_ = {"TagBakeReceiverUsage"};
  PassSimple tilemap_update_ps_ = {"TilemapUpdate"};

  PassMain::Sub *tilemap_usage_transparent_ps_ = nullptr;
  gpu::Batch *box_batch_ = nullptr;
  /* Source texture for depth buffer analysis. */
  gpu::Texture *src_depth_tx_ = nullptr;

  Framebuffer usage_tag_fb;

  PassSimple caster_update_ps_ = {"CasterUpdate"};
  PassSimple jittered_transparent_caster_update_ps_ = {"TransparentCasterUpdate"};
  PassSimple update_propagate_ps_ = {"CasterUpdatePropagate"};
  /** List of Resource IDs (to get bounds) for tagging passes. */
  StorageVectorBuffer<uint, 128> past_casters_updated_ = {"PastCastersUpdated"};
  StorageVectorBuffer<uint, 128> curr_casters_updated_ = {"CurrCastersUpdated"};
  StorageVectorBuffer<uint, 128> jittered_transparent_casters_ = {"JitteredTransparentCasters"};
  StorageVectorBuffer<uint, 128> bake_receivers_ = {"BakeReceivers"};
  /** List of Resource IDs (to get bounds) for getting minimum clip-maps bounds. */
  StorageVectorBuffer<uint, 128> curr_casters_ = {"CurrCasters"};
  /** Empty framebuffer to rasterize bounding boxes for update tagging. */
  Framebuffer update_tag_fb_ = {"update_tag_fb"};

  /** Indirect arguments for page clearing. */
  DispatchIndirectBuf clear_dispatch_buf_ = {"clear_dispatch_buf"};
  /** Indirect arguments for TBDR Tile Page passes. */
  DrawIndirectBuf tile_draw_buf_ = {"tile_draw_buf"};
  /** A compact stream of rendered tile coordinates in the shadow atlas. */
  StorageArrayBuffer<uint, SHADOW_RENDER_MAP_SIZE, true> dst_coord_buf_ = {"dst_coord_buf"};
  /** A compact stream of rendered tile coordinates in the framebuffer. */
  StorageArrayBuffer<uint, SHADOW_RENDER_MAP_SIZE, true> src_coord_buf_ = {"src_coord_buf"};
  /** Same as dst_coord_buf_ but is not compact. More like a linear texture. */
  StorageArrayBuffer<uint, SHADOW_RENDER_MAP_SIZE, true> render_map_buf_ = {"render_map_buf"};
  /** View to viewport index mapping and other render-only related data. */
  ShadowRenderViewBuf render_view_buf_ = {"render_view_buf"};

  int3 dispatch_depth_scan_size_;
  int2 usage_tag_fb_resolution_;
  int usage_tag_fb_lod_ = 5;
  int max_view_per_tilemap_ = 1;
  int2 input_depth_extent_;

  /* Statistics that are read back to CPU after a few frame (to avoid stall). */
  SwapChain<ShadowStatisticsBuf, 5> statistics_buf_;
  /** The Vulkan viewport keeps one readback in flight and displays the last completed result. */
  enum class StatisticsReadbackState { Idle, Pending, Stale };
  StatisticsReadbackState statistics_readback_state_ = StatisticsReadbackState::Idle;
  ShadowStatistics viewport_statistics_ = {};
  bool use_nonblocking_statistics_ = false;

  /** \} */

  /* -------------------------------------------------------------------- */
  /** \name Page Management
   * \{ */

  static constexpr gpu::TextureFormat atlas_type = gpu::TextureFormat::UINT_32;
  /** Atlas containing all physical pages. */
  Texture atlas_tx_ = {"shadow_atlas_tx_"};
  gpu::Texture *depth_atlas_ref_ = nullptr;
  gpu::Texture *tilemap_ref_ = nullptr;
  Texture moment_sat_tx_ = {"Shadow.MomentSAT"};
  PassSimple moment_sat_ps_ = {"Shadow.MomentSAT.Update"};
  bool moment_sat_requested_ = false;
  bool moment_sat_enabled_ = false;
  /** Optional atlas containing packed shadow caster identifiers for Shader Info classification. */
  Texture caster_atlas_tx_ = {"shadow_caster_atlas_tx_"};
  Texture caster_atlas_dummy_tx_ = {"shadow_caster_atlas_dummy_tx_"};
  gpu::Texture *caster_atlas_ref_ = nullptr;
  bool use_caster_atlas_ = false;
  bool use_caster_atlas_next_ = false;
  bool node_soft_shadow_next_ = false;
  int node_soft_shadow_enabled_ = 0;
  bool node_cache_needed_next_ = false;
  bool node_cache_needed_ = false;
  int node_cache_quality_next_ = 0;
  int node_cache_quality_ = 8;
  Texture node_cache_result_tx_ = {"Shadow.NodeCache.Result"};
  Texture node_cache_history_tx_ = {"Shadow.NodeCache.History"};
  Texture node_cache_surface_tx_ = {"Shadow.NodeCache.Surface"};
  Texture node_cache_surface_history_tx_ = {"Shadow.NodeCache.SurfaceHistory"};
  uint64_t node_cache_history_sample_ = 0;
  int node_cache_history_quality_ = 0;
  int2 node_cache_history_extent_ = int2(0);
  int node_cache_history_layers_ = 0;
  bool node_cache_history_classify_ = false;
  Texture node_cache_dummy_tx_ = {"Shadow.NodeCache.Dummy"};
  gpu::Texture *node_cache_ref_ = nullptr;
  bool caster_atlas_allocation_failed_ = false;
  int use_caster_atlas_push_ = 0;

  /** Pool of unallocated pages waiting to be assigned to specific tiles in the tile-map atlas. */
  ShadowPageHeapBuf pages_free_data_ = {"PagesFreeBuf"};
  /** Pool of cached tiles waiting to be reused. */
  ShadowPageCacheBuf pages_cached_data_ = {"PagesCachedBuf"};
  /** Information for book keeping and debug. */
  ShadowPagesInfoDataBuf pages_infos_data_ = {"PagesInfosBuf"};

  int3 copy_dispatch_size_;
  int3 scan_dispatch_size_;
  int rendering_tilemap_;
  int rendering_lod_;
  bool do_full_update_ = true;

  /** \} */

  /* -------------------------------------------------------------------- */
  /** \name Rendering
   * \{ */

  class ShadowView : public View {
    Instance &inst_;
    ShadowRenderViewBuf &render_view_buf_;

   public:
    ShadowView(const char *name, Instance &inst, ShadowRenderViewBuf &render_view_buf)
        : View(name, SHADOW_VIEW_MAX, true), inst_(inst), render_view_buf_(render_view_buf)
    {
    }

   protected:
    /** Special culling pass to take shadow linking into consideration. */
    void compute_visibility(ObjectBoundsBuf &bounds,
                            ObjectInfosBuf &infos,
                            uint resource_len,
                            bool debug_freeze) override;
  };

  /** Multi-View containing a maximum of 64 view to be rendered with the shadow pipeline. */
  ShadowView shadow_multi_view_ = {"ShadowMultiView", inst_, render_view_buf_};
  /** Framebuffer with the atlas_tx attached. */
  Framebuffer render_fb_ = {"shadow_write_framebuffer"};

  /* NOTE(Metal): Metal requires memoryless textures to be created which represent attachments in
   * the shadow write frame-buffer. These textures do not occupy any physical memory, but require a
   * Texture object containing its parameters. */
  Texture shadow_depth_fb_tx_ = {"shadow_depth_fb_tx_"};
  Texture shadow_depth_accum_tx_ = {"shadow_depth_accum_tx_"};

  /** Arrays of viewports to rendering each tile to. */
  std::array<int4, 16> multi_viewports_;

  /** \} */

  /* -------------------------------------------------------------------- */
  /** \name Debugging
   * \{ */

  /** Display information about the virtual shadows. */
  PassSimple debug_draw_ps_ = {"Shadow.Debug"};
  int debug_draw_mode_ = 0;
  bool debug_draw_ready_ = false;
  ObjectKey debug_light_key_;
  bool has_debug_light_key_ = false;
  std::string debug_light_name_;

  /** \} */

  /** Scene immutable parameters. */

  /* Render setting that reduces the LOD for every light. */
  float global_lod_bias_ = 0.0f;
  /** For now, needs to be hardcoded. */
  int shadow_page_size_ = SHADOW_PAGE_RES;
  /** Maximum number of allocated pages. Maximum value is SHADOW_MAX_PAGE. */
  int shadow_page_len_ = SHADOW_MAX_PAGE;
  /** Requested and effectively allocated pool size in megabytes. */
  int shadow_pool_size_requested_ = 0;
  int shadow_pool_size_allocated_ = 0;
  int shadow_pool_retry_countdown_ = 0;
  uint64_t atlas_draw_submissions_ = 0;
  /** Global switch. */
  bool enabled_ = true;
  bool viewport_history_invalidated_ = false;
  bool viewport_jitter_disabled_by_transform_ = false;
  TelemetryShadowContext active_shadow_context_ = TelemetryShadowContext::MainView;

 public:
  ShadowModule(Instance &inst, ShadowSceneData &data);

  ~ShadowModule()
  {
    GPU_BATCH_DISCARD_SAFE(box_batch_);
  }

  void init();
  bool has_casters() const
  {
    return enabled_ && curr_casters_.size() > 0;
  }
  void log_consumer(const View &view, const char *stage, const char *source) const;

  void begin_sync();
  /**
   * Register a shadow caster or receiver.
   * \param has_view_dependent_shadows: The caster shape changes with projection/resolution.
   * \param has_position_dependent_shadows: The caster shape only depends on camera position.
   */
  void sync_object(const ObjectHandle &ob_handle,
                   bool is_alpha_blend_or_has_offset_shadow,
                   bool has_transparent_shadows,
                   bool has_time_dependent_shadows,
                   bool has_view_dependent_shadows,
                   bool has_position_dependent_shadows,
                   bool has_offset_shadows);
  /** Conservatively tag shadow pages needed by a color-bake receiver bounds. */
  void sync_bake_receiver_bounds(const ResourceHandleRange &resource_handle);
  void end_sync();

  void set_lights_data();

  void set_view(View &view,
                int2 extent,
                TelemetryShadowContext context = TelemetryShadowContext::MainView);

  /* Update all shadow regions visible inside the view.
   * If called multiple time for the same view, it will only do the depth buffer scanning
   * to check any new opaque surfaces.
   * Needs to be called after `LightModule::set_view();` and after `ShadowModule::set_view();`. */
  void render(View &view, int2 extent);

  void render_node_cache(View &view, int2 extent);
  void tag_moment_sat_needed()
  {
    moment_sat_requested_ = true;
  }
  void invalidate_node_cache();
  void tag_node_cache_needed(int quality)
  {
    node_cache_needed_next_ = true;
    node_cache_quality_next_ = node_cache_quality_next_ == 0 ?
                                   quality :
                                   std::min(node_cache_quality_next_, quality);
  }
  template<typename PassType> void bind_node_cache(PassType &pass, GPUMaterial *material)
  {
    gpu::Shader *shader = GPU_pass_shader_get(GPU_material_get_pass(material));
    if (shader != nullptr) {
      int slot = GPU_shader_get_sampler_binding(shader, "node_shadow_cache_tx");
      if (slot >= 0) {
        pass.bind_texture(slot, &node_cache_ref_);
      }
    }
  }

  void debug_end_sync();
  void debug_draw(View &view, gpu::FrameBuffer *view_fb);

  void tag_caster_atlas_needed()
  {
    use_caster_atlas_next_ = true;
  }

  void tag_node_soft_shadow_needed()
  {
    node_soft_shadow_next_ = true;
  }

  bool use_caster_atlas() const
  {
    return use_caster_atlas_;
  }

  const int *use_caster_atlas_push_ref() const
  {
    return &use_caster_atlas_push_;
  }

  void update_caster_atlas_ref()
  {
    caster_atlas_ref_ = use_caster_atlas_ ? caster_atlas_tx_.gpu_texture() :
                                            caster_atlas_dummy_tx_.gpu_texture();
  }

  gpu::Texture **caster_atlas_ref()
  {
    return &caster_atlas_ref_;
  }

  void ensure_shadow_atlas(bool enabled_changed);
  void ensure_caster_atlas();

  template<typename PassType> void bind_resources(PassType &pass)
  {
    pass.bind_texture(SHADOW_ATLAS_TEX_SLOT, &depth_atlas_ref_);
    pass.bind_texture(SHADOW_TILEMAPS_TEX_SLOT, &tilemap_ref_);
    pass.bind_texture(SHADOW_CASTER_ATLAS_TEX_SLOT, &caster_atlas_ref_);
    pass.bind_texture(SHADOW_MOMENT_SAT_TEX_SLOT, &moment_sat_tx_);
  }

  const ShadowSceneData &get_data()
  {
    return data_;
  }

  float global_lod_bias() const
  {
    return global_lod_bias_;
  }

  bool viewport_history_invalidated() const
  {
    return viewport_history_invalidated_;
  }

  /* Set all shadows to update. To be called before `end_sync`. */
  void reset()
  {
    do_full_update_ = true;
  }

 private:
  void remove_unused();
  void free_node_cache_history();
  bool shadow_update_finished(int loop_count);

  /** Compute approximate punctual shadow pixel world space radius, 1 unit away of the light. */
  float tilemap_pixel_radius();

  /* Returns the maximum number of view per shadow projection for a single update loop. */
  int max_view_per_tilemap();
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shadow
 *
 * A shadow component is associated to a `eevee::Light` and manages its associated Tile-maps.
 * \{ */

class ShadowPunctual : public NonCopyable, NonMovable {
 private:
  ShadowModule &shadows_;
  /** Tile-map for each cube-face needed (in eCubeFace order). */
  Vector<ShadowTileMap *> tilemaps_;

 public:
  ShadowPunctual(ShadowModule &module) : shadows_(module) {};
  ShadowPunctual(ShadowPunctual &&other)
      : shadows_(other.shadows_), tilemaps_(std::move(other.tilemaps_)) {};

  ~ShadowPunctual()
  {
    shadows_.tilemap_pool.release(tilemaps_);
  }

  /**
   * Release the tile-maps that will not be used in the current frame.
   */
  void release_excess_tilemaps(const Light &light);

  /**
   * Allocate shadow tile-maps and setup views for rendering.
   */
  void end_sync(Light &light);
};

class ShadowDirectional : public NonCopyable, NonMovable {
 private:
  struct LevelSpan {
    int lod_min = 0;
    int lod_max = -1;

    int size() const
    {
      return (lod_max >= lod_min) ? (lod_max - lod_min + 1) : 0;
    }

    bool operator==(const LevelSpan &other) const
    {
      return lod_min == other.lod_min && lod_max == other.lod_max;
    }

    bool operator!=(const LevelSpan &other) const
    {
      return !(*this == other);
    }
  };

  ShadowModule &shadows_;
  /** Tile-map for each clip-map level. */
  Vector<ShadowTileMap *> tilemaps_;
  /** Current signed LOD span for clip-map / cascades levels covered by this shadow. */
  LevelSpan levels_;

 public:
  ShadowDirectional(ShadowModule &module) : shadows_(module) {};
  ShadowDirectional(ShadowDirectional &&other)
      : shadows_(other.shadows_), tilemaps_(std::move(other.tilemaps_)) {};

  ~ShadowDirectional()
  {
    shadows_.tilemap_pool.release(tilemaps_);
  }

  /**
   * Release the tile-maps that will not be used in the current frame.
   */
  void release_excess_tilemaps(const Light &light, const Camera &camera);

  /**
   * Allocate shadow tile-maps and setup views for rendering.
   */
  void end_sync(Light &light, const Camera &camera);

  /* Return coverage of the whole tile-map in world unit. */
  static float coverage_get(int lvl)
  {
    /* This function should be kept in sync with shadow_directional_level(). */
    return exp2(lvl);
  }

  /* Return coverage of a single tile for a tile-map of this LOD in world unit. */
  static float tile_size_get(int lvl)
  {
    return coverage_get(lvl) / SHADOW_TILEMAP_RES;
  }

 private:
  LevelSpan clipmap_level_range(const Camera &camera);
  LevelSpan cascade_level_range(const Light &light, const Camera &camera);

  /**
   * Distribute tile-maps in a linear pattern along camera forward vector instead of a clipmap
   * centered on camera position.
   */
  void cascade_tilemaps_distribution(Light &light, const Camera &camera);
  void clipmap_tilemaps_distribution(Light &light, const Camera &camera);

  void cascade_tilemaps_distribution_near_far_points(const Camera &camera,
                                                     const Light &light,
                                                     float3 &near_point,
                                                     float3 &far_point);

  /* Choose between clip-map and cascade distribution of shadow-map precision depending on the
   * camera projection type and bounds. */
  static eShadowProjectionType directional_distribution_type_get(const Camera &camera);
};

/** \} */

}  // namespace blender::eevee
