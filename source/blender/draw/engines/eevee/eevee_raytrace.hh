/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * The ray-tracing module class handles ray generation, scheduling, tracing and denoising.
 */

#pragma once

#include <memory>

#include "DNA_scene_types.h"
#include "GPU_capabilities.hh"

#include "DRW_gpu_wrapper.hh"
#include "DRW_render.hh"

#include "eevee_raytrace_shared.hh"
#include "eevee_sync.hh"

namespace blender::eevee {

class Instance;

using RayTraceTileBuf = draw::StorageArrayBuffer<uint, 1024, true>;

/* -------------------------------------------------------------------- */
/** \name Ray-tracing Buffers
 *
 * Contain persistent data used for temporal denoising. Similar to \class GBuffer but only contains
 * persistent data.
 * \{ */

/**
 * Contain persistent buffer that need to be stored per view, per deferred layer.
 */
struct RayTraceBuffer {
  /** Set of buffers that need to be allocated for each ray type. */
  struct DenoiseBuffer {
    /* Persistent history buffers. */
    TextureFromPool radiance_history_tx = {"radiance_tx"};
    TextureFromPool variance_history_tx = {"variance_tx"};
    TextureFromPool signature_history_tx = {"anisotropy_history_tx"};
    TextureFromPool denoised_signature_tx = {"anisotropy_signature_tx"};
    /* Map of tiles that were processed inside the history buffer. */
    Texture tilemask_history_tx = {"tilemask_tx"};
    /** Perspective matrix for which the history buffers were recorded. */
    float4x4 history_persmat = float4x4::identity();
    /** True if history buffer was used last frame and can be re-projected. */
    bool valid_history = false;
    /**
     * Textures containing the ray hit radiance denoised (full-res). One of them is result_tx.
     * One might become result buffer so it need instantiation by closure type to avoid reuse.
     */
    TextureFromPool denoised_spatial_tx = {"denoised_spatial_tx"};
    TextureFromPool denoised_temporal_tx = {"denoised_temporal_tx"};
    TextureFromPool denoised_bilateral_tx = {"denoised_bilateral_tx"};
  };
  /**
   * One for each closure. Not to be mistaken with deferred layer type.
   */
  DenoiseBuffer closures[3];
  /** Last viewport sampling reset applied to this deferred layer's NPR history. */
  uint64_t npr_history_reset_generation = 0;

  /**
   * Radiance feedback of the deferred layer for next sample's reflection or next layer's
   * transmission.
   */
  Texture radiance_feedback_tx = {"radiance_feedback_tx"};
  /**
   * Perspective matrix for which the radiance feedback buffer was recorded.
   * Can be different from de-noise buffer's history matrix.
   */
  float4x4 history_persmat = float4x4::zero();
  /** Snapshot of the previous output frame's opaque depth buffer for sequence disocclusion checks. */
  Texture prev_depth_tx = {"rt_prev_depth_tx"};
  /** Subpixel jitter of the previous output frame (in render pixels). */
  float2 history_jitter = float2(0.0f);
  /** True when cross-frame history has been staged into this buffer for the current frame. */
  bool cross_frame_history_active = false;
  /** Per-closure import flags consumed on the first sample after acquire_2d(). */
  bool pending_closure_import[3] = {false, false, false};
  /** Persistent Fast GI L1 SH history for Screen Tracing sequences. */
  Texture fast_gi_history_tx[4] = {
      {"fast_gi_hist_0"}, {"fast_gi_hist_1"}, {"fast_gi_hist_2"}, {"fast_gi_hist_3"}};
  int2 fast_gi_history_extent = int2(0);
  int2 fast_gi_history_bias = int2(0);
  float4x4 fast_gi_history_persmat = float4x4::identity();
  float4x4 fast_gi_history_viewinv = float4x4::identity();
  bool fast_gi_history_valid = false;

  /** Invalidate temporal data when an auxiliary view changes identity or camera. */
  void invalidate_history()
  {
    for (DenoiseBuffer &buffer : closures) {
      buffer.valid_history = false;
      buffer.history_persmat = float4x4::identity();
    }
    history_persmat = float4x4::zero();
    fast_gi_history_valid = false;
    if (radiance_feedback_tx.is_valid()) {
      radiance_feedback_tx.clear(float4(0.0f));
    }
  }

  gpu::Texture *feedback_ensure(bool is_dummy, int2 extent)
  {
    eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
    if (radiance_feedback_tx.ensure_2d(
            gpu::TextureFormat::SFLOAT_16_16_16_16, is_dummy ? int2(1) : extent, usage_rw))
    {
      radiance_feedback_tx.clear(float4(0.0f));
    }
    return radiance_feedback_tx;
  }
};

/**
 * Contains the result texture.
 * The result buffer is usually short lived and is kept in a TextureFromPool managed by the mode.
 * This structure contains a reference to it so that it can be freed after use by the caller.
 */
class RayTraceResultTexture {
 private:
  /** Result is in a temporary texture that needs to be released. */
  TextureFromPool *result_ = nullptr;
  /** Value of `result_->tx_` that can be referenced in advance. */
  gpu::Texture *tx_ = nullptr;
  /** History buffer to swap the temporary texture that does not need to be released. */
  TextureFromPool *history_ = nullptr;

 public:
  RayTraceResultTexture() = default;
  RayTraceResultTexture(TextureFromPool &result) : result_(result.ptr()), tx_(result) {};
  RayTraceResultTexture(TextureFromPool &result, TextureFromPool &history)
      : result_(result.ptr()), tx_(result), history_(history.ptr()) {};

  operator gpu::Texture *() const
  {
    BLI_assert(tx_ != nullptr);
    return tx_;
  }

  gpu::Texture **operator&()
  {
    return &tx_;
  }

  void release()
  {
    if (history_) {
      /* Swap after last use, retain history until next cycle. */
      TextureFromPool::swap(*result_, *history_);
      history_->retain();
    }
    /* Release previous history. */
    result_->release();
  }
};

struct RayTraceResult {
  RayTraceResultTexture closures[3];

  void release()
  {
    for (int i = 0; i < 3; i++) {
      closures[i].release();
    }
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Ray-tracing
 * \{ */

class RayTraceModule {
 private:
  Instance &inst_;

  draw::PassSimple tile_classify_ps_ = {"TileClassify"};
  draw::PassSimple tile_compact_ps_ = {"TileCompact"};
  draw::PassSimple generate_ps_ = {"RayGenerate"};
  draw::PassSimple trace_planar_ps_ = {"Trace.Planar"};
  draw::PassSimple trace_screen_ps_ = {"Trace.Screen"};
  draw::PassSimple trace_fallback_ps_ = {"Trace.Fallback"};
  draw::PassSimple denoise_spatial_ps_ = {"DenoiseSpatial"};
  draw::PassSimple denoise_temporal_ps_ = {"DenoiseTemporal"};
  draw::PassSimple denoise_bilateral_ps_ = {"DenoiseBilateral"};
  draw::PassSimple fast_gi_schedule_ps_ = {"FastGI.Schedule"};
  draw::PassSimple fast_gi_setup_ps_ = {"FastGI.Setup"};
  draw::PassSimple fast_gi_scan_ps_ = {"FastGI.Trace"};
  draw::PassSimple fast_gi_denoise_ps_ = {"FastGI.Denoise"};
  draw::PassSimple fast_gi_temporal_ps_ = {"FastGI.Temporal"};
  draw::PassSimple fast_gi_resolve_ps_ = {"FastGI.Resolve"};

  /** Dispatch with enough tiles for the whole screen. */
  int3 tile_classify_dispatch_size_ = int3(1);
  /** Dispatch with enough tiles for the tile mask. */
  int3 tile_compact_dispatch_size_ = int3(1);
  int3 fast_gi_schedule_dispatch_size_ = int3(1);
  /** Dispatch with enough tiles for the tracing resolution. */
  int3 tracing_dispatch_size_ = int3(1);
  int3 fast_gi_tracing_dispatch_size_ = int3(1);
  /**
   * 2D tile mask to check which unused adjacent tile we need to clear and which tile we need to
   * dispatch for each work type.
   */
  Texture tile_raytrace_denoise_tx_ = {"tile_raytrace_denoise_tx_"};
  Texture tile_raytrace_tracing_tx_ = {"tile_raytrace_tracing_tx_"};
  Texture tile_fast_gi_denoise_tx_ = {"tile_fast_gi_denoise_tx_"};
  Texture tile_fast_gi_tracing_tx_ = {"tile_fast_gi_tracing_tx_"};
  /** Indirect dispatch rays. Avoid dispatching work-groups that will not trace anything. */
  DispatchIndirectBuf raytrace_tracing_dispatch_buf_ = {"raytrace_tracing_dispatch_buf_"};
  /** Indirect dispatch denoise full-resolution tiles. */
  DispatchIndirectBuf raytrace_denoise_dispatch_buf_ = {"raytrace_denoise_dispatch_buf_"};
  /** Indirect dispatch fast GI scan. Avoid dispatching work-groups that will not scan anything. */
  DispatchIndirectBuf fast_gi_tracing_dispatch_buf_ = {"fast_gi_tracing_dispatch_buf_"};
  /** Indirect dispatch denoise full-resolution tiles. */
  DispatchIndirectBuf fast_gi_denoise_dispatch_buf_ = {"fast_gi_denoise_dispatch_buf_"};
  /** Pointer to the texture to store the result of fast GI scan in. */
  gpu::Texture *fast_gi_scan_output_tx_[3] = {nullptr};
  /** Tile buffer that contains tile coordinates. */
  RayTraceTileBuf raytrace_tracing_tiles_buf_ = {"raytrace_tracing_tiles_buf_"};
  RayTraceTileBuf raytrace_denoise_tiles_buf_ = {"raytrace_denoise_tiles_buf_"};
  RayTraceTileBuf fast_gi_tracing_tiles_buf_ = {"fast_gi_tracing_tiles_buf_"};
  RayTraceTileBuf fast_gi_denoise_tiles_buf_ = {"fast_gi_denoise_tiles_buf_"};
  /** Texture containing the ray direction and PDF. */
  TextureFromPool ray_data_tx_ = {"ray_data_tx"};
  /** Texture containing the ray hit time. */
  TextureFromPool ray_time_tx_ = {"ray_data_tx"};
  /** Texture containing the ray hit radiance (tracing-res). */
  TextureFromPool ray_radiance_tx_ = {"ray_radiance_tx"};
  /** Texture containing the fast GI local radiance. */
  TextureFromPool fast_gi_radiance_tx_[4] = {{"fast_gi_radiance_tx_"}};
  TextureFromPool fast_gi_radiance_denoised_tx_[4] = {{"fast_gi_radiance_denoised_tx_"}};
  /** Texture containing the input screen radiance but re-projected. */
  Texture downsampled_in_radiance_tx_ = {"downsampled_in_radiance_tx_"};
  /** Texture containing the view space normal. The BSDF normal is arbitrarily chosen. */
  Texture downsampled_in_normal_tx_ = {"downsampled_in_normal_tx_"};
  /** Pointers to the mip view of the above textures. Available after sync. */
  gpu::Texture *downsampled_in_radiance_tx_ptr_[4] = {nullptr};
  gpu::Texture *downsampled_in_normal_tx_ptr_[4] = {nullptr};
  /** Textures containing the ray hit radiance denoised (full-res). One of them is result_tx. */
  gpu::Texture *denoised_spatial_tx_ = nullptr;
  gpu::Texture *denoised_temporal_tx_ = nullptr;
  gpu::Texture *denoised_bilateral_tx_ = nullptr;
  /** Ray hit depth for temporal denoising. Output of spatial denoise. */
  TextureFromPool hit_depth_tx_ = {"hit_depth_tx_"};
  /** Ray hit variance for temporal denoising. Output of spatial denoise. */
  TextureFromPool hit_variance_tx_ = {"hit_variance_tx_"};
  /** Temporally stable variance for temporal denoising. Output of temporal denoise. */
  TextureFromPool denoise_variance_tx_ = {"denoise_variance_tx_"};
  /** Persistent texture reference for temporal denoising input. */
  gpu::Texture *radiance_history_tx_ = nullptr;
  gpu::Texture *variance_history_tx_ = nullptr;
  gpu::Texture *signature_history_tx_ = nullptr;
  gpu::Texture *denoised_signature_tx_ = nullptr;
  bool use_npr_history_ = false;
  bool use_sequence_reproj_ = false;
  uint64_t npr_history_reset_generation_ = 0;
  gpu::Texture *tilemask_history_tx_ = nullptr;
  gpu::Texture *history_depth_tx_ = nullptr;
  Texture history_depth_dummy_tx_ = {"history_depth_dummy_tx"};
  gpu::Texture *fast_gi_history_bind_tx_[4] = {nullptr};
  float4 fast_gi_rot_x_ = float4(1.0f, 0.0f, 0.0f, 0.0f);
  float4 fast_gi_rot_y_ = float4(0.0f, 1.0f, 0.0f, 0.0f);
  float4 fast_gi_rot_z_ = float4(0.0f, 0.0f, 1.0f, 0.0f);
  float2 fast_gi_jitter_delta_ = float2(0.0f);
  int2 fast_gi_prev_bias_ = int2(0);
  float fast_gi_max_blend_ = 0.0f;
  int fast_gi_temporal_flags_ = 0;
  /** Radiance input for screen space tracing. */
  gpu::Texture *screen_radiance_front_tx_ = nullptr;
  gpu::Texture *screen_radiance_back_tx_ = nullptr;

  Texture radiance_dummy_black_tx_ = {"radiance_dummy_black_tx"};
  /** Dummy texture when the tracing is disabled. */
  TextureFromPool dummy_result_tx_ = {"dummy_result_tx"};

  /** Copy of the scene options to avoid changing parameters during motion blur. */
  RaytraceEEVEE ray_tracing_options_;
  int fast_gi_ray_count_ = 0;
  int fast_gi_step_count_ = 0;
  bool fast_gi_ao_only_ = false;

  bool use_raytracing_ = false;

  RaytraceEEVEE_Method tracing_method_ = RAYTRACE_EEVEE_METHOD_PROBE;

  RayTraceData &data_;

  bool hardware_shadows_requested_ = false;
  std::string hardware_shadow_error_;
  struct HardwareMaterialPass {
    const PassMain::Sub *pass;
    bool uses_raycast;
    bool uses_shadows;
    bool uses_cast_shadow;
    Span<UString> raycast_attributes;
  };
  Vector<HardwareMaterialPass> hardware_material_passes_;
  Vector<UString> hardware_raycast_attribute_names_;
  gpu::StorageBuf *hardware_raycast_attributes_ = nullptr;
  int hardware_raycast_attributes_ready_ = 0;
  uint64_t hardware_raycast_attribute_generation_ = 0;
  bool has_hardware_raycast_ = false;
  bool has_forward_hardware_shadows_ = false;
  Set<gpu::Shader *> material_shadow_shaders_;
  PassMain shell_geometry_ps_{"Shadow.ShellGeometry"};
  Framebuffer shell_geometry_fb_{"Shadow.ShellGeometry"};
  static constexpr int kForwardHeaderAsyncSlots = 6;
  draw::StorageArrayBuffer<uint, 4, true> forward_header_async_ring_[kForwardHeaderAsyncSlots] = {
      {"Forward.HeaderAsync0"},
      {"Forward.HeaderAsync1"},
      {"Forward.HeaderAsync2"},
      {"Forward.HeaderAsync3"},
      {"Forward.HeaderAsync4"},
      {"Forward.HeaderAsync5"}};
  bool forward_header_async_in_flight_[kForwardHeaderAsyncSlots] = {};
  bool forward_header_async_pending_flush_[kForwardHeaderAsyncSlots] = {};
  int forward_header_async_cursor_ = 0;
  int64_t forward_receiver_peak_ = 0;
  void poll_async_forward_headers();
  struct PTForwardBindings {
    gpu::TopLevelAS *tlas = nullptr;
    gpu::StorageBuf *instances = nullptr;
    gpu::StorageBuf *primitives = nullptr;
    gpu::StorageBuf *tri_aux = nullptr;
    gpu::StorageBuf *materials = nullptr;
    gpu::StorageBuf *surface_samples = nullptr;
    gpu::StorageBuf *shadow_alpha = nullptr;
    uint32_t shadow_geometry_flags = 0u;
  } pt_forward_bindings_;
  float4 hardware_forward_shadow_options_ = float4(0);
  int hardware_forward_shadow_samples_ = 1;
  uint hardware_forward_shadow_frame_ = 0;
  draw::StorageScratchBuffer<uint, 4> forward_receiver_words_{"Forward.ShadowReceivers"};
  draw::StorageArrayBuffer<uint, 8> forward_receiver_header_{"Forward.ShadowReceiverHeader"};
  Texture forward_visibility_dummy_{"Forward.ShadowDummy"};
  gpu::Texture *forward_visibility_ref_ = nullptr;
  gpu::Texture *forward_overlap_ref_ = nullptr;
  Texture forward_overlap_tx_{"Forward.ShadowOverlap"};
  bool forward_cast_overlap_ = false;
  bool forward_material_replay_ = false;
  PassMain forward_receivers_ps_{"Forward.ShadowReceivers"};
  Set<gpu::Shader *> forward_receiver_shaders_;
  Framebuffer forward_receivers_fb_{"Forward.ShadowReceivers"};
  Texture hardware_shadow_visibility_tx_ = {"hardware_shadow_visibility_tx"};
  Texture hardware_shadow_overlap_tx_ = {"hardware_shadow_overlap_tx"};
  bool hardware_shadow_ready_ = false;
  bool prev_hwrt_nav_throttled_ = false;
  struct ForwardShadowReceivers {
    TextureFromPool normal = {"hwrt_hit_normal"};
    TextureFromPool world_position = {"hwrt_hit_world_position"};
    TextureFromPool identity = {"hwrt_hit_identity"};
    TextureFromPool shadow_visibility = {"hwrt_hit_shadow_visibility"};
    bool shadows_valid = false;
  };
  ForwardShadowReceivers forward_hit_;

 public:
  RayTraceModule(Instance &inst, RayTraceData &data) : inst_(inst), data_(data) {};
  ~RayTraceModule();

  bool use_hardware_scene() const
  {
    return has_hardware_raycast_ || use_hardware_shadows();
  }
  bool use_hardware_raycast() const
  {
    return has_hardware_raycast_;
  }
  bool has_material_shadow_shaders() const
  {
    return !material_shadow_shaders_.is_empty();
  }
  bool hardware_shadows_requested() const { return hardware_shadows_requested_; }
  const std::string &hardware_shadow_error() const { return hardware_shadow_error_; }
  void report_hardware_shadow_error(const char *reason);
  bool use_hardware_shadows() const
  {
    return use_raytracing_ && hardware_shadows_requested_ && GPU_viewport_hardware_raytracing_support();
  }
  bool material_hardware_shadows_supported() const;
  void resolve_shadow_backend();
  bool consume_hardware_nav_throttle_reset();
  void add_shadow_shell_geometry(GPUMaterial *material, gpu::Batch *batch,
                                 gpu::VertBuf *positions, ResourceHandle handle);
  template<typename Pass>
  void submit_material_pass(Pass &pass, View &view, bool depth_test = true, uint64_t pass_key = 0);
  void bind_hardware_material_scene(PassMain::Sub &pass, GPUMaterial *material);
  void flush_async_readbacks();
  void submit_volume_scatter_pass(View &view, PassSimple &pass, int3 grid_size, int depth_start = 0);
  template<typename Pass> void bind_hardware_scene(Pass &pass, bool use_shadows)
  {
    pass.bind_tlas("hardware_scene_as", &pt_forward_bindings_.tlas);
    pass.bind_ssbo("pt_instance_buf", &pt_forward_bindings_.instances);
    pass.bind_ssbo("pt_primitive_buf", &pt_forward_bindings_.primitives);
    pass.bind_ssbo("pt_tri_aux_buf", &pt_forward_bindings_.tri_aux);
    pass.bind_ssbo("pt_material_buf", &pt_forward_bindings_.materials);
    pass.bind_ssbo("pt_surface_samples", &pt_forward_bindings_.surface_samples);
    pass.bind_ssbo("pt_shadow_alpha_buf", &pt_forward_bindings_.shadow_alpha);
    if (use_shadows) {
      pass.push_constant("forward_shadow_options", &hardware_forward_shadow_options_);
      pass.push_constant("forward_shadow_samples", &hardware_forward_shadow_samples_);
      pass.push_constant("forward_shadow_frame", &hardware_forward_shadow_frame_);
    }
  }
  void resolve_hardware_material_demand();
  void prepare_hardware_material_scene();
  void add_forward_receiver(GPUMaterial *material, gpu::Batch *batch, ResourceHandleRange range);
  bool prepare_forward_shadows(
      View &view, gpu::Texture *depth, int2 extent, int4 tile, bool depth_test);
  void finish_forward_shadows(View &view);
  const bool *hardware_shadow_ready() const
  {
    return &hardware_shadow_ready_;
  }
  gpu::Texture **hardware_shadow_visibility_tx()
  {
    return &hardware_shadow_visibility_tx_;
  }
  gpu::Texture **hardware_shadow_overlap_tx()
  {
    return &hardware_shadow_overlap_tx_;
  }
  void render_hardware_shadows(View &view,
                               gpu::Texture *depth_tx,
                               int2 extent,
                               bool from_prepass = false,
                               ForwardShadowReceivers *hit = nullptr,
                               bool batch_deferred_tiles = false,
                               gpu::Texture *receiver_mask_tx = nullptr);
  void init();

  void sync();

  /** Invalidate only NPR history after all scene/view updates, before sampling.step(). */
  void reset_npr_history()
  {
    npr_history_reset_generation_++;
  }

  /**
   * RayTrace the scene and resolve radiance buffer for the corresponding `closure_bit`.
   *
   * IMPORTANT: Should not be conditionally executed as it manages the RayTraceResult.
   * IMPORTANT: The screen tracing will be using the front and back Hierarchical-Z Buffer in its
   * current state.
   *
   * \arg rt_buffer is the layer's permanent storage.
   * \arg active_closures is a mask of all active closures in a deferred layer.
   * \arg render_view is the TAA jittered view.
   * \arg force_no_tracing will run the pipeline without any tracing, relying only on local probes.
   */
  RayTraceResult render(RayTraceBuffer &rt_buffer,
                        gpu::Texture *screen_radiance_back_tx,
                        eClosureBits active_closures,
                        View &render_view);

  /**
   * Only allocate the RayTraceResult results buffers to be used by other passes.
   */
  RayTraceResult alloc_only(RayTraceBuffer &rt_buffer);

  /**
   * Only allocate the RayTraceResult results buffers as dummy texture to ensure correct bindings.
   */
  RayTraceResult alloc_dummy(RayTraceBuffer &rt_buffer);

  void debug_pass_sync();
  void debug_draw(View &view, gpu::FrameBuffer *view_fb);

  bool use_raytracing() const
  {
    return use_raytracing_;
  }

  bool use_fast_gi() const
  {
    return use_raytracing() && ray_tracing_options_.trace_max_roughness < 1.0f;
  }

  /**
   * Update screen space thickness parameters.
   * Needs to be called early in the frame to allow ray-cast node usage.
   * Needs uniform_data.push_update() to be called afterward to take effect.
   */
  void thickness_parameters_setup(const float4x4 &winmat, const int2 extent);

 private:
  RayTraceResultTexture trace(int closure_index,
                              bool active_layer,
                              RaytraceEEVEE options,
                              RayTraceBuffer &rt_buffer,
                              View &render_view);
};

/** \} */

}  // namespace blender::eevee
