/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shading passes contain draw-calls specific to shading pipelines.
 * They are shared across views.
 * This file is only for shading passes. Other passes are declared in their own module.
 */

#pragma once

#include "BLI_math_bits.hh"
#include "BLI_set.hh"

#include "DRW_render.hh"

#include "eevee_defines.hh"
#include "eevee_lut.hh"
#include "eevee_material.hh"
#include "eevee_raytrace.hh"
#include "eevee_subsurface.hh"
#include "eevee_uniform_shared.hh"

#include <chrono>
#include <map>
#include <memory>
#include <optional>

namespace blender {

struct Camera;

namespace eevee {

class Instance;
struct RayTraceBuffer;

inline constexpr DRWState deferred_light_state = DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL;
inline constexpr DRWState deferred_probe_light_state = DRW_STATE_WRITE_COLOR |
                                                        DRW_STATE_BLEND_ADD_FULL |
                                                        DRW_STATE_DEPTH_LESS;

static constexpr uint8_t EEVEE_STENCIL_USER_MASK = 0x0Fu;
static constexpr uint8_t EEVEE_STENCIL_INTERNAL_MASK = 0xF0u;
static constexpr int EEVEE_SURFACE_CULL_METHOD_COUNT = 3;

static inline int material_surface_cull_subpass_index(const blender::Material *material)
{
  return int(material != nullptr ? blender::material_surface_cull_method_get(*material) :
                                  MA_SURFACE_CULL_NONE);
}

struct MaterialStencilState {
  bool enabled = false;
  DRWState test_state = DRW_STATE_STENCIL_ALWAYS;
  GPUStencilTest test = GPU_STENCIL_ALWAYS;
  GPUStencilOpType pass = GPU_STENCIL_OP_KEEP;
  GPUStencilOpType fail = GPU_STENCIL_OP_KEEP;
  GPUStencilOpType zfail = GPU_STENCIL_OP_KEEP;
  uint8_t reference = 0u;
  uint8_t read_mask = 0u;
  uint8_t write_mask = 0u;
};

MaterialStencilState material_stencil_state_get(const blender::Material *material);
bool material_stencil_state_writes(const MaterialStencilState &state);

/* -------------------------------------------------------------------- */
/** \name World Background Pipeline
 *
 * Render world background values.
 * \{ */

class BackgroundPipeline {
 private:
  Instance &inst_;

  PassSimple clear_ps_ = {"World.Background.Clear"};
  PassSimple world_ps_ = {"World.Background"};
  PassSimple surface_sky_ps_ = {"World.Surface.Sky"};

 public:
  BackgroundPipeline(Instance &inst) : inst_(inst) {};

  void sync(GPUMaterial *gpumat, float background_opacity, float background_blur);
  void surface_sky_sync(GPUMaterial *gpumat);
  bool has_surface_sky() const
  {
    return !surface_sky_ps_.is_empty();
  }
  void clear(View &view);
  void render(View &view, Framebuffer &combined_fb);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name World Probe Pipeline
 *
 * Renders a single side for the world reflection probe.
 * \{ */

class WorldPipeline {
 private:
  Instance &inst_;

  /* Dummy textures: required to reuse background shader and avoid another shader variation. */
  Texture dummy_renderpass_tx_;
  Texture dummy_cryptomatte_tx_;
  Texture dummy_aov_color_tx_;
  Texture dummy_aov_value_tx_;

  PassSimple cubemap_face_ps_ = {"World.Probe"};

  bool use_lightpath_node_ = false;

 public:
  WorldPipeline(Instance &inst) : inst_(inst) {};

  void sync(GPUMaterial *gpumat);
  void render(View &view);

  /* NOTE: Is valid after WorldPipeline::sync. */
  bool use_lightpath_node() const
  {
    return use_lightpath_node_;
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name World Volume Pipeline
 *
 * \{ */

class WorldVolumePipeline {
 private:
  Instance &inst_;
  bool is_valid_;
  bool needs_refinement_ = false;

  PassSimple world_ps_ = {"World.Volume"};

 public:
  WorldVolumePipeline(Instance &inst) : inst_(inst) {};

  bool needs_medium_refinement() const
  {
    return is_valid_ && needs_refinement_;
  }

  void sync(GPUMaterial *gpumat);
  void render(View &view);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shadow Pass
 *
 * \{ */

class ShadowPipeline {
 private:
  Instance &inst_;

  /* Shadow update pass. */
  PassMain render_ps_ = {"Shadow.Surface"};
  /* Reuse the exact same draws and transparency samples to resolve full-depth caster IDs. */
  int caster_id_pass_ = 0;
  /* Shadow surface render sub-passes. */
  PassMain::Sub *surface_double_sided_ps_ = nullptr;
  PassMain::Sub *surface_single_sided_ps_ = nullptr;

 public:
  ShadowPipeline(Instance &inst) : inst_(inst) {};

  PassMain::Sub *surface_material_add(blender::Material *material,
                                      GPUMaterial *gpumat,
                                      bool force_double_sided = false);

  void sync();

  void render(View &view);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Screen Space Shadow Filter
 *
 * Builds a filtered visibility buffer from the raw shadow render pass so NPR can reuse a
 * stable grayscale shadow mask.
 * \{ */

class ScreenSpaceShadowFilter {
 private:
  Instance &inst_;

  PassSimple horizontal_ps_ = {"Shadow.Filter.Horizontal"};
  PassSimple vertical_ps_ = {"Shadow.Filter.Vertical"};
  Framebuffer framebuffer_ = {"Shadow.Filter.Framebuffer"};

  Texture dummy_source_tx_ = {"Shadow.Filter.DummySource"};
  Texture dummy_white_tx_ = {"Shadow.Filter.DummyWhite"};
  Texture scratch_tx_ = {"Shadow.Filter.Scratch"};
  Texture filtered_tx_ = {"Shadow.Filter.Filtered"};

  gpu::Texture *source_tx_ = nullptr;
  gpu::Texture *depth_tx_ = nullptr;
  gpu::Texture *scene_shadow_tx_ = nullptr;
  int source_layer_ = 0;
  bool passes_synced_ = false;

  void init_passes();

 public:
  ScreenSpaceShadowFilter(Instance &inst) : inst_(inst) {}

  void sync();
  void set_source(gpu::Texture *source_tx, int source_layer);
  void render(View &view, int2 extent, gpu::Texture *depth_tx);
  void release();

  gpu::Texture *&texture_ref()
  {
    return scene_shadow_tx_;
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Prepass
 *
 * Helper class for handling prepasses in Forward and Deferred pipelines.
 * \{ */

class Prepass {
  Instance &inst_;

  PassMain pass_{"Prepass"};
  PassMain hidden_pass_{"Prepass.HiddenFromRaycast"};
  PassSimple copy_depth_{"Prepass.CopyRaycastDepth"};
  bool split_visibility_ = false;
  PassMain::Sub
      *subs_[2 /*hide from raycast*/][8 /*ztest*/][EEVEE_SURFACE_CULL_METHOD_COUNT]
             [2 /*moving*/][2 /*write id*/] = {{{{{nullptr}}}}};
  PassMain::Sub
      *setup_subs_[2 /*hide from raycast*/][8 /*ztest*/][EEVEE_SURFACE_CULL_METHOD_COUNT]
                  [2 /*moving*/][2 /*write id*/] = {{{{{nullptr}}}}};

  DRWState common_state_{};
  bool supports_motion_vectors_ = false;
  bool supports_raycast_visibility_ = false;
  bool has_raycast_hidden_draws_ = false;

  /* These are never read in practice,
   * only needed for GPU API correctness without extra shader variants. */
  Texture dummy_raycast_depth_tx_{"prepass.dummy_raycast_depth_tx_"};
  Texture dummy_raycast_id_tx_{"prepass.dummy_raycast_id_tx_"};
  Texture dummy_raycast_normal_tx_{"prepass.dummy_raycast_normal_tx_"};

  /* Copies of UniformDataModule::pipeline with can_raycast overridden.
   * Needed so we can render the whole Prepass in a single PassMain. */
  draw::UniformBuffer<PipelineInfoData> pipeline_buf_copy_{"prepass.pipeline_buf"};
  draw::UniformBuffer<PipelineInfoData> pipeline_buf_copy_hide_from_raycast_{
      "prepass.pipeline_buf_hide_from_raycast"};
  gpu::Texture *fb_depth_tx_;

 public:
  Prepass(Instance &inst) : inst_(inst) {};

  void init(DRWState extra_state = DRW_STATE_NO_DRAW,
            bool supports_motion_vectors = true,
            bool supports_raycast_visibility = true,
            FunctionRef<void(PassMain &pass, bool first)> pass_setup_cb = {},
            bool separate_raycast_pass = false);

  PassMain::Sub *add(const SurfaceDrawState &state,
                     GPUMaterial *gpumat,
                     bool has_motion,
                     bool hide_from_raycast,
                     bool force_write_id = false);

  void end_sync(bool needs_receiver_normals = false, bool write_hwrt_receiver_id = false);

  bool has_raycast_hidden_draws() const
  {
    return has_raycast_hidden_draws_;
  }

  void render(View &view,
              gpu::Texture *fb_depth_tx,
              bool can_raycast,
              gpu::FrameBuffer *raycast_mesh_fb = nullptr);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Forward Pass
 *
 * Handles alpha blended surfaces and NPR materials (using Closure to RGBA).
 * \{ */

struct ForwardShared {
  struct TransparencyBuffer {
    /* Channels are packed separately for technical reason (see eevee_surf_forward_frag.glsl for
     * explanation). In the case of monochromatic transparency, the #r_channel_tx actually
     * contains the whole RGBA and the other textures are dummy texture not attached to the
     * frame-buffer. The #a_channel_tx is only allocated if holdout or film transparency is
     * enabled. */
    TextureFromPool r_channel_tx;
    TextureFromPool g_channel_tx;
    TextureFromPool b_channel_tx;
    TextureFromPool a_channel_tx;

    void acquire(int2 extent, bool use_colored_transparency);
    void release();
  } transp_buffer;
  PassSimple resolve_ps = {"Forward.Resolve"};
  TextureFromPool resolve_input_tx = {"Forward.Resolve.Input"};
  bool32_t accumulate_transparent = false;
};

class ForwardLayer {
 private:
  Instance &inst_;
  ForwardShared &shared_;

  PassSortable stencil_ps_ = {"Stencil"};
  Prepass prepass_{inst_};

  PassMain opaque_ps_ = {"Shading"};
  PassMain::Sub *opaque_subpasses_[2 /*Raycast*/][EEVEE_SURFACE_CULL_METHOD_COUNT] = {
      {nullptr}};

  PassMain::Sub *get_opaque_subpass(const SurfaceDrawState &state, GPUMaterial *gpumat)
  {
    const bool has_raycast = GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);

    return opaque_subpasses_[has_raycast][int(state.cull_method)];
  }
  PassSortable no_depth_ps_ = {"Shading.NoDepth"};

  PassSortable transparent_ps_ = {"Forward.Transparent"};
  float3 camera_forward_;

  PassMain outline_occlusion_ps_ = {"Forward.OutlineOcclusion"};

  bool has_opaque_ = false;
  bool has_transparent_ = false;
  bool has_no_depth_ = false;
  bool has_colored_transparency_ = false;
  bool has_holdout_ = false;
  bool has_outline_occluders_ = false;
  bool has_stencil_ = false;
  bool transparent_depth_can_recede_ = false;



 public:
  ForwardLayer(Instance &inst, ForwardShared &shared) : inst_(inst), shared_(shared) {}
  static void bind_surface_resources(Instance &inst, PassMain::Sub &pass);
  bool rendered = false;

  void sync();
  void end_sync();
  bool is_empty() const
  {
    return !has_opaque_ && !has_transparent_ && !has_no_depth_ && !has_stencil_;
  }

  PassMain::Sub *prepass_opaque_add(const SurfaceDrawState &state,
                                    GPUMaterial *gpumat,
                                    bool has_motion);
  PassMain::Sub *stencil_opaque_add(blender::Material *blender_mat,
                                    GPUMaterial *gpumat,
                                    bool has_motion,
                                    bool force_write_id);
  PassMain::Sub *material_opaque_add(const Object *ob,
                                     const SurfaceDrawState &state,
                                     GPUMaterial *gpumat);
  PassMain::Sub *material_no_depth_add(const Object *ob,
                                       blender::Material *blender_mat,
                                       const SurfaceDrawState &state,
                                       GPUMaterial *gpumat);

  void transparent_add(const Object *ob,
                       const float3 &ob_location,
                       blender::Material *blender_mat,
                       GPUMaterial *gpumat,
                       PassMain::Sub *&r_prepass_subpass,
                       PassMain::Sub *&r_material_subpass,
                       const SurfaceDrawState *state_override = nullptr);
  PassMain::Sub *outline_occlusion_add(blender::Material *blender_mat, GPUMaterial *gpumat);

  bool use_colored_transparency() const;
  bool has_outline_occluders() const;
  bool has_surface_draws() const
  {
    return has_opaque_ || has_transparent_ || has_no_depth_ || has_stencil_ ||
           has_outline_occluders_;
  }
  void render_outline_occlusion(View &view, Framebuffer &outline_occlusion_fb);
  void render_dlss_guides(View &view, Framebuffer &framebuffer);

  void render_prepass_only(View &view, Framebuffer &prepass_fb);

  void render(View &view,
              gpu::Texture *depth_tx,
              Framebuffer &prepass_fb,
              Framebuffer &transparent_fb,
              Framebuffer &combined_fb,
              int2 extent);
};

/** Per-layer draw lists; all layers share the same transient transparency targets. */
class ForwardPipeline {
 private:
  Instance &inst_;
  ForwardShared shared_;
  ForwardLayer final_;
  std::map<short, std::unique_ptr<ForwardLayer>> layers_;
  int max_consumer_layer_ = -32769;
  Map<blender::Material *, bool> background_readers_;
  std::optional<Set<short>> consumer_layers_;
  bool reads_background(blender::Material *material);
  void sync_consumer_layers();
  bool layered_active_ = false;
  bool volume_resolved_ = false;
  bool background_resolved_ = false;
  TextureFromPool coverage_ = {"NPR Layer Coverage"};
  TextureFromPool background_color_ = {"NPR Forward Background"};
  /* Retained through the next Deferred layer's Hi-Z swap, then released after NPR consumption. */
  gpu::Texture *background_depth_ = nullptr;
  TextureFromPool volume_input_ = {"NPR Layer Volume Input"};
  Framebuffer npr_fb_ = {"NPR Covered Layer"};
  Framebuffer covered_gbuffer_fb_ = {"NPR Covered GBuffer"};
  bool profile_enabled_ = false;
  int profile_batches_ = 0;
  int profile_snapshots_ = 0;
  uint64_t profile_peak_texture_bytes_ = 0;
  uint64_t profile_peak_feature_texture_bytes_ = 0;
  std::chrono::steady_clock::time_point profile_start_;
  void profile_memory();
  gpu::Texture *coverage_ref_ = nullptr;
  bool coverage_enabled_ = false;
  void volume_transform(View &view, Framebuffer &fb, int operation);

 public:
  ForwardPipeline(Instance &inst) : inst_(inst), final_(inst, shared_) {}
  ForwardLayer &layer_for(const Object *ob);
  bool is_refraction_layer(blender::Material *material, short index);
  void sync();
  void end_sync();
  bool layered_active() const
  {
    return layered_active_;
  }
  bool is_empty() const
  {
    if (!final_.is_empty()) {
      return false;
    }
    for (const auto &[layer_id, layer] : layers_) {
      if (layer && !layer->is_empty()) {
        return false;
      }
    }
    return true;
  }
  bool coverage_enabled() const
  {
    return coverage_enabled_;
  }
  bool volume_resolved() const
  {
    return volume_resolved_;
  }
  bool background_resolved() const
  {
    return background_resolved_;
  }
  gpu::Texture *background_color() const
  {
    return background_color_;
  }
  gpu::Texture *background_depth() const
  {
    return background_depth_;
  }
  void begin_view();
  void begin_deferred_layer(int2 extent);
  void end_deferred_layer(View &view, Framebuffer &fb);
  Framebuffer &npr_framebuffer(Framebuffer &fallback, gpu::Texture *displacement,
                               gpu::Texture *local_owner);
  Framebuffer &gbuffer_framebuffer(Framebuffer &fallback);
  void resolve_background_volume(View &view, int2 extent, bool &volume_compute_done);
  void snapshot_background();
  void render_before(short layer,
                     View &view,
                     gpu::Texture *depth,
                     Framebuffer &prepass,
                     Framebuffer &transparent,
                     Framebuffer &combined,
                     int2 extent);
  void filter_volume_begin(View &view, Framebuffer &fb);
  void filter_volume_end(View &view, Framebuffer &fb);

  PassMain::Sub *prepass_opaque_add(const Object *ob,
                                    const SurfaceDrawState &state,
                                    GPUMaterial *mat,
                                    bool motion)
  {
    return layer_for(ob).prepass_opaque_add(state, mat, motion);
  }
  PassMain::Sub *stencil_opaque_add(
      const Object *ob, blender::Material *mat, GPUMaterial *gpu, bool motion, bool write_id)
  {
    return layer_for(ob).stencil_opaque_add(mat, gpu, motion, write_id);
  }
  PassMain::Sub *material_opaque_add(const Object *ob,
                                     const SurfaceDrawState &state,
                                     GPUMaterial *gpu)
  {
    return layer_for(ob).material_opaque_add(ob, state, gpu);
  }
  PassMain::Sub *material_no_depth_add(const Object *ob,
                                       blender::Material *mat,
                                       const SurfaceDrawState &state,
                                       GPUMaterial *gpu)
  {
    return layer_for(ob).material_no_depth_add(ob, mat, state, gpu);
  }
  void transparent_add(const Object *ob,
                       const float3 &location,
                       blender::Material *mat,
                       GPUMaterial *gpu,
                       PassMain::Sub *&prepass,
                       PassMain::Sub *&surface,
                       const SurfaceDrawState *state = nullptr)
  {
    layer_for(ob).transparent_add(ob, location, mat, gpu, prepass, surface, state);
  }
  PassMain::Sub *outline_occlusion_add(blender::Material *mat, GPUMaterial *gpu)
  {
    return final_.outline_occlusion_add(mat, gpu);
  }
  bool use_colored_transparency() const
  {
    return true;
  }
  bool has_outline_occluders() const
  {
    return final_.has_outline_occluders();
  }
  bool has_surface_draws() const
  {
    /* Layered forward surfaces can alter the depth/radiance used by the specular resolve. */
    return layered_active_ || final_.has_surface_draws();
  }
  void render_outline_occlusion(View &view, Framebuffer &fb)
  {
    final_.render_outline_occlusion(view, fb);
  }
  void render_dlss_guides(View &view, Framebuffer &fb);
  void render_prepass_only(View &view, Framebuffer &fb);
  void render(View &view,
              gpu::Texture *depth,
              Framebuffer &prepass,
              Framebuffer &transparent,
              Framebuffer &combined,
              int2 extent);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred lighting.
 * \{ */

struct DeferredLayerBase {
  int shader_info_hardware_shadow_layers_ = 0;
  int layer_key_ = 0;
  void set_layer_key(int key)
  {
    layer_key_ = key;
  }
  bool has_hardware_shadow_surface_ = false;
  bool bind_shader_info_hardware_shadow(Instance &inst, PassMain::Sub &pass, gpu::Shader *shader);
  PassSortable stencil_ps_ = {"Stencil"};
  Prepass prepass_;

  PassSimple clear_aovs_ps_{"Clear AOVs"};

  PassMain gbuffer_ps_ = {"Shading"};
  PassMain::Sub
      *gbuffer_subpasses_[2 /*Hybrid*/][2 /*Raycast*/][EEVEE_SURFACE_CULL_METHOD_COUNT] = {
          {{nullptr}}};

  DeferredLayerBase(Instance &inst) : prepass_(inst) {};

  PassMain::Sub *get_gbuffer_subpass(const SurfaceDrawState &state,
                                     GPUMaterial *gpumat,
                                     const bool use_hybrid_resources)
  {
    const bool is_hybrid = GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_TO_RGBA) ||
                           GPU_material_flag_get(gpumat, GPU_MATFLAG_LIGHTING);
    const bool has_raycast = GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);

    return gbuffer_subpasses_[use_hybrid_resources || is_hybrid][has_raycast][int(state.cull_method)];
  }

  PassMain npr_ps_ = {"NPR"};
  PassMain::Sub *npr_single_sided_ps_ = nullptr;
  PassMain::Sub *npr_front_cull_ps_ = nullptr;
  PassMain::Sub *npr_double_sided_ps_ = nullptr;

  gpu::Texture *radiance_behind_tx_ = nullptr;

  /* Closures bits from the materials in this pass. */
  eClosureBits closure_bits_ = CLOSURE_NONE;
  /* Maximum closure count considering all material in this pass. */
  int closure_count_ = 0;
  /* True if any material needs the original, un-offset surface depth for lighting. */
  bool use_depth_offset_lighting_data_ = false;
  /* Only NPR V2 surface shaders write the optional HDR direct-light payload. */
  bool has_principled_npr_v2_ = false;
  bool has_surface_diffusion_ = false;
  /* True if this is a planar probe deferred layer. To be set before sync. */
  bool is_probe_ = false;

  /* Stencil values used during the deferred pipeline. */
  enum class StencilBits : uint8_t {
    /* Bits 4 to 5 are reserved for closure count [0..3]. */
    CLOSURE_COUNT_0 = (1u << 4u),
    CLOSURE_COUNT_1 = (1u << 5u),
    /* Set for pixels have a transmission closure. */
    TRANSMISSION = (1u << 6u),
    /** Bits set by the StencilClassify pass. Set per pixel from gbuffer header data. */
    HEADER_BITS = CLOSURE_COUNT_0 | CLOSURE_COUNT_1 | TRANSMISSION,

    /* Set for materials that uses the shadow amend pass. */
    THICKNESS_FROM_SHADOW = (1u << 7u),
    /** Bits set by the material gbuffer pass. Set per materials. */
    MATERIAL_BITS = THICKNESS_FROM_SHADOW,
  };

  /* Return the amount of gbuffer layer needed. */
  int header_layer_count() const
  {
    if (has_surface_diffusion_) {
      return GBUF_DIFFUSION_HEADER_LAYER_COUNT;
    }
    if (has_principled_npr_v2_) {
      return GBUF_NPR_HEADER_LAYER_COUNT;
    }
    /* Default header. */
    int count = 1;
    /* SSS, light linking, shadow offset all require an additional layer to store the object ID.
     * Since tracking these are not part of the closure bits and are rather common features,
     * always require one layer for it. */
    count += 1;
    return count;
  }

  /* Return the amount of gbuffer layer needed. */
  int closure_layer_count() const
  {
    /* Always allocate 2 layer per closure for interleaved closure data packing in the gbuffer. */
    return 2 * to_gbuffer_bin_count(closure_bits_);
  }

  /* Return the amount of gbuffer layer needed. */
  int normal_layer_count() const
  {
    /* TODO(fclem): We could count the number of different tangent frame in the shader and use
     * min(tangent_frame_count, closure_count) once we have the normal reuse optimization.
     * For now, allocate a custom normal layer for each Closure. */
    int count = to_gbuffer_bin_count(closure_bits_);
    /* Count the additional information layer needed by some closures. */
    const int additional_data_layer_count = count_bits_i(
        closure_bits_ & (CLOSURE_SSS | CLOSURE_TRANSLUCENT | CLOSURE_REFRACTION));
    count += additional_data_layer_count;
    count += (use_depth_offset_lighting_data_ && additional_data_layer_count == 0) ? 1 : 0;
    return count;
  }

  eClosureBits closure_bits_get() const
  {
    return closure_bits_;
  }

  bool has_principled_npr_v2() const
  {
    return has_principled_npr_v2_;
  }

  void gbuffer_pass_sync(Instance &inst);
  template<typename F> void npr_pass_sync(Instance &inst, F callback);

  PassMain::Sub *stencil_add(blender::Material *blender_mat,
                             GPUMaterial *gpumat,
                             Instance &inst,
                             DRWState depth_state,
                             bool has_motion,
                             bool force_write_id);
};

class DeferredPipeline;

class DeferredLayer : DeferredLayerBase {
  friend DeferredPipeline;

 private:
  Instance &inst_;

  static constexpr int max_lighting_tile_count_ = 128 * 128;

  /* Evaluate all light objects contribution. */
  PassSimple eval_light_ps_ = {"EvalLights"};
  PassMain world_surface_prepass_ps_ = {"World.Surface.Depth"};
  /* Combine direct and indirect light contributions and apply BSDF color. */
  PassSimple combine_ps_ = {"Combine"};
  /* Clear render-pass outputs for pixels touched by secondary deferred layers. */
  PassSimple aov_clear_ps_ = {"AOV.Clear"};

  /**
   * Accumulation textures for all stages of lighting evaluation (Light, SSR, SSSS, SSGI ...).
   * These are split and separate from the main radiance buffer in order to accumulate light for
   * the render passes and avoid too much bandwidth waste. Otherwise, we would have to load the
   * BSDF color and do additive blending for each of the lighting step.
   *
   * NOTE: Not to be confused with the render passes.
   */
  TextureFromPool direct_radiance_txs_ = {"direct_radiance"};
  /* Used when there is no indirect radiance buffer. */
  Texture dummy_black = {"dummy_black"};
  Texture dummy_black_array = {"dummy_black_array"};
  /* Reference to ray-tracing results. */
  gpu::Texture *radiance_feedback_tx_ = nullptr;
  gpu::Texture *radiance_back_tx_ = nullptr;
  gpu::Texture *npr_background_depth_tx_ = nullptr;
  bool32_t npr_background_resolved_ = false;
  gpu::Texture *npr_radiance_input_tx_ = nullptr;

  /**
   * Tile texture containing several bool per tile indicating presence of feature.
   * It is used to select specialized shader for each tile.
   */
  Texture tile_mask_tx_ = {"tile_mask_tx_"};

  RayTraceResult indirect_result_;

  bool use_split_radiance_ = true;
  /* Output radiance from the combine shader instead of copy. Allow passing unclamped result. */
  bool use_feedback_output_ = false;
  bool use_raytracing_ = false;
  bool use_screen_transmission_ = false;
  bool use_screen_reflection_ = false;
  bool use_clamp_direct_ = false;
  bool use_clamp_indirect_ = false;
  bool has_outline_ = false;
  bool has_prepass_ = false;
  bool has_stencil_ = false;
  bool has_npr_aov_access_ = false;
  bool has_npr_refraction_ = false;
  bool needs_raster_alpha_ = false;
  bool emission_only_ = true;
  struct LocalPlan;
  struct LocalImageJob {
    uint resource_id;
    uint motion_owner;
    uint tree_id;
    float4x4 model;
    Bounds<float3> bounds;
    std::shared_ptr<LocalPlan> plan;
  };
  Map<const bNodeTree *, std::shared_ptr<LocalPlan>> local_plans_;
  Vector<LocalImageJob> local_images_;
  void render_local_images(View &view, int2 extent, gpu::Texture *owner);
  bool needs_local_owner_ = false;
  int surface_layer_count_ = 0;
  void sync_local_tree(const ObjectHandle &object, const Material &material, uint tree_id, const Bounds<float3> &bounds);
  bool has_screen_displace_ = false;
  void resolve_screen_displace(int2 extent, gpu::Texture *field, gpu::Texture *snapshot);
  bool is_first_pass_ = true;
  bool composite_decals_ = false;
  PassMain classify_ps_{"Decal Classification"};
  void submit_gbuffer(View &view);

 public:
  DeferredLayer(Instance &inst) : DeferredLayerBase(inst), inst_(inst)
  {
    float4 data(0.0f);
    dummy_black.ensure_2d(gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT,
                          int2(1),
                          GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                          data);
  }

  void begin_sync(bool refraction_layer = false);
  void end_sync(bool is_first_pass, bool is_last_pass, bool next_layer_has_transmission);
  void world_surface_sync(blender::Material *material,
                          GPUMaterial *prepass,
                          GPUMaterial *surface,
                          GPUMaterial *npr);

  PassMain::Sub *prepass_add(const SurfaceDrawState &state,
                             GPUMaterial *gpumat,
                             bool has_motion,
                             bool hide_from_raycast,
                             bool force_write_id = false);
  PassMain::Sub *stencil_add(blender::Material *blender_mat,
                             GPUMaterial *gpumat,
                             bool has_motion,
                             bool force_write_id);
  PassMain::Sub *material_add(blender::Material *blender_mat,
                              const SurfaceDrawState &state,
                              GPUMaterial *gpumat);
  PassMain::Sub *npr_add(blender::Material *blender_mat, GPUMaterial *gpumat);

  bool is_empty() const
  {
    return !has_prepass_ && !has_stencil_ && closure_count_ == 0;
  }

  bool has_transmission() const
  {
    return (closure_bits_ & CLOSURE_TRANSMISSION) ||
           ((closure_bits_ & CLOSURE_TRANSPARENCY) && (closure_bits_ & CLOSURE_SHADER_TO_RGBA));
  }

  /* Do we compute indirect lighting inside the light eval pass. */
  static bool do_merge_direct_indirect_eval(const Instance &inst);
  /* Do the clamp or light intensity settings change the radiance in the combine pass.
   * If so, the radiance cannot be fed back to the next layer as-is. */
  static bool do_modify_radiance(const Instance &inst);
  /* Is the radiance split for the lighting pass. */
  static bool do_split_direct_indirect_radiance(const Instance &inst);

  void render_dlss_guides(View &view, Framebuffer &framebuffer);
  void render_prepass_only(View &render_view, Framebuffer &prepass_fb);
  void render_gbuffer_only(View &render_view, Framebuffer &prepass_fb, Framebuffer &gbuffer_fb);

  /* Returns the radiance buffer to feed the next layer. */
  gpu::Texture *render(View &main_view,
                       View &render_view,
                       Framebuffer &prepass_fb,
                       Framebuffer &combined_fb,
                       Framebuffer &gbuffer_fb,
                       int2 extent,
                       RayTraceBuffer &rt_buffer,
                       gpu::Texture *radiance_behind_tx,
                       bool &volume_compute_done,
              bool early_stencil_stage = false);

  bool render_surface_diffusion(View &render_view);
  void render_npr(View &render_view, Framebuffer &combined_fb, int2 extent);
};

class DeferredPipeline {
  friend DeferredLayer;

 private:
  Instance &inst_;
  /* Gbuffer filling passes. We could have an arbitrary number of them but for now we just have
   * a hardcoded number of them. */
  DeferredLayer opaque_layer_;
  std::map<short, std::unique_ptr<DeferredLayer>> refraction_layers_;
  DeferredLayer volumetric_layer_;

  PassSimple debug_draw_ps_ = {"debug_gbuffer"};

  PassSortable early_stencil_ps_ = {"Stencil.EarlyMarkers"};
  PassSimple stencil_snapshot_ps_ = {"Stencil.Snapshot"};
  PassMain stencil_surface_ps_ = {"Stencil.WriterSurface"};
  Framebuffer early_stencil_fb_ = {"Stencil.EarlyMarkers"};
  Framebuffer stencil_snapshot_fb_ = {"Stencil.Snapshot"};
  Framebuffer stencil_surface_fb_ = {"Stencil.WriterSurface"};
  int2 stencil_surface_extent_ = int2(1);
  bool has_stencil_surface_writers_ = false;
  bool has_stencil_surface_readers_ = false;
  gpu::Texture *stencil_source_tx_ = nullptr;
  bool has_early_stencil_ = false;
  bool has_stencil_readers_ = false;

  DeferredLayer &layer_for(blender::Material *material, short index);

 public:
  DeferredPipeline(Instance &inst)
      : inst_(inst), opaque_layer_(inst), volumetric_layer_(inst) {};

  void begin_sync();
  void end_sync();
  bool uses_hardware_shadow_prepass() const;
  Span<const GPUMaterialAttribute *> prepare_capture(blender::Material &material, bNodeTree &graph);
  int local_surface_layers() const
  {
    return opaque_layer_.surface_layer_count_;
  }
  void sync_local_images(const ObjectHandle &object, const MaterialArray &materials);
  void bind_local_lighting(PassSimple &pass);
  bool uses_local_images() const
  {
    return !opaque_layer_.local_images_.is_empty();
  }
  bool uses_screen_displace() const
  {
    for (const auto &[index, layer] : refraction_layers_) {
      if (layer->has_screen_displace_) {
        return true;
      }
    }
    return opaque_layer_.has_screen_displace_;
  }
  bool has_world_surface() const
  {
    return !opaque_layer_.world_surface_prepass_ps_.is_empty();
  }
  bool has_raycast_hidden_prepass() const
  {
    if (opaque_layer_.prepass_.has_raycast_hidden_draws()) {
      return true;
    }
    for (const auto &[index, layer] : refraction_layers_) {
      if (layer->prepass_.has_raycast_hidden_draws()) {
        return true;
      }
    }
    return false;
  }
  void world_surface_sync(blender::Material *material,
                          GPUMaterial *prepass,
                          GPUMaterial *surface,
                          GPUMaterial *npr)
  {
    opaque_layer_.world_surface_sync(material, prepass, surface, npr);
  }

  PassMain::Sub *early_stencil_add(blender::Material *material, GPUMaterial *gpumat);
  PassMain::Sub *stencil_surface_add(blender::Material *material, GPUMaterial *gpumat);
  void bind_stencil_read_resources(PassMain::Sub &pass, GPUMaterial *gpumat);

  PassMain::Sub *prepass_add(blender::Material *blender_mat,
                             const SurfaceDrawState &state,
                             GPUMaterial *gpumat,
                             bool has_motion,
                             short refraction_layer,
                             bool hide_from_raycast,
                             bool force_write_id = false);
  PassMain::Sub *material_add(blender::Material *blender_mat,
                              const SurfaceDrawState &state,
                              GPUMaterial *gpumat,
                              short refraction_layer);
  PassMain::Sub *stencil_add(blender::Material *blender_mat,
                             GPUMaterial *gpumat,
                             short refraction_layer,
                             bool has_motion,
                             bool force_write_id);
  PassMain::Sub *npr_add(blender::Material *blender_mat, GPUMaterial *gpumat, short refraction_layer);

  void render(View &main_view,
              View &render_view,
              Framebuffer &prepass_fb,
              Framebuffer &combined_fb,
              Framebuffer &gbuffer_fb,
              int2 extent,
              RayTraceBuffer &rt_buffer_opaque_layer,
              RayTraceBuffer &rt_buffer_refract_layer,
              bool &volume_compute_done,
              float2 camera_jitter = float2(0.0f));

  bool has_refraction_layers() const
  {
    return !refraction_layers_.empty();
  }

  void render_prepass_only(View &render_view, Framebuffer &prepass_fb);
  void render_gbuffer_only(View &render_view, Framebuffer &prepass_fb, Framebuffer &gbuffer_fb);

  void render_dlss_guides(View &view, Framebuffer &framebuffer);

  /* Return the maximum amount of gbuffer layer needed. */
  int header_layer_count() const;

  bool needs_raster_alpha() const
  {
    return opaque_layer_.needs_raster_alpha_;
  }

  bool has_npr_payload() const
  {
    return header_layer_count() >= GBUF_NPR_HEADER_LAYER_COUNT;
  }

  bool has_npr_pass() const
  {
    return !opaque_layer_.npr_ps_.is_empty();
  }

  /* Return the maximum amount of gbuffer layer needed. */
  int closure_layer_count() const
  {
    int max_count = opaque_layer_.closure_layer_count();
    for (const auto &[index, layer] : refraction_layers_) {
      max_count = max_ii(max_count, layer->closure_layer_count());
    }
    return max_count;
  }

  /* Return the maximum amount of gbuffer layer needed. */
  int normal_layer_count() const
  {
    int max_count = opaque_layer_.normal_layer_count();
    for (const auto &[index, layer] : refraction_layers_) {
      max_count = max_ii(max_count, layer->normal_layer_count());
    }
    return max_count;
  }

  void debug_draw(draw::View &view, gpu::FrameBuffer *combined_fb);

  bool is_empty() const
  {
    return opaque_layer_.is_empty() && refraction_layers_.empty();
  }

  eClosureBits closure_bits_get() const
  {
    eClosureBits closure_bits = opaque_layer_.closure_bits_get();
    for (const auto &[index, layer] : refraction_layers_) {
      closure_bits |= layer->closure_bits_get();
    }
    return closure_bits;
  }

 private:
  void debug_pass_sync();
  void render_early_stencil(View &view, Framebuffer &prepass_fb);
  DeferredLayer &get_refraction_layer(short index);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume Pass
 *
 * \{ */

struct VolumeObjectBounds {
  std::array<float3, 8> world_corners;
  /* Screen 2D bounds for layer intersection check. */
  std::optional<Bounds<float2>> screen_bounds;
  /* Combined bounds in Z. Allow tighter integration bounds. */
  std::optional<Bounds<float>> z_range;

  VolumeObjectBounds(const Camera &camera, const ObjectHandle &ob_handle, int instance_index);
};

/**
 * A volume layer contains a list of non-overlapping volume objects.
 */
class VolumeLayer {
 public:
  bool use_hit_list = false;
  bool is_empty = true;
  bool finalized = false;
  bool has_scatter = false;
  bool needs_refinement = false;
  bool has_absorption = false;

 private:
  Instance &inst_;

  PassMain volume_layer_ps_ = {"Volume.Layer"};
  /* Sub-passes of volume_layer_ps. */
  PassMain::Sub *occupancy_ps_;
  PassMain::Sub *material_ps_;
  /* List of bounds from all objects contained inside this pass. */
  Vector<std::optional<Bounds<float2>>> object_bounds_;
  /* Combined bounds from object_bounds_. */
  std::optional<Bounds<float2>> combined_screen_bounds_;

 public:
  VolumeLayer(Instance &inst) : inst_(inst)
  {
    this->sync();
  }

  PassMain::Sub *occupancy_add(const Object *ob,
                               const blender::Material *blender_mat,
                               GPUMaterial *gpumat);
  PassMain::Sub *material_add(const Object *ob,
                              const blender::Material *blender_mat,
                              GPUMaterial *gpumat);

  /* Return true if the given bounds overlaps any of the contained object in this layer. */
  bool bounds_overlaps(const VolumeObjectBounds &object_bounds) const;

  void add_object_bound(const VolumeObjectBounds &object_bounds);

  void sync();
  void render(View &view, Texture &occupancy_tx);
};

class VolumePipeline {
 private:
  Instance &inst_;

  Vector<std::unique_ptr<VolumeLayer>> layers_;

  /* Combined bounds in Z. Allow tighter integration bounds. */
  std::optional<Bounds<float>> object_integration_range_;
  Vector<float3> capture_corners_;
  /* Aggregated properties of all volume objects. */
  bool has_scatter_ = false;
  bool has_absorption_ = false;

 public:
  VolumePipeline(Instance &inst) : inst_(inst) {};

  void sync();
  void render(View &view, Texture &occupancy_tx);

  VolumeLayer *register_and_get_layer(const VolumeObjectBounds &object_bounds);

  std::optional<Bounds<float>> object_integration_range(const float4x4 *capture_view) const;

  bool needs_medium_refinement(bool has_scatter, bool has_extinction) const
  {
    for (const auto &layer : layers_) {
      if (layer->needs_refinement || (layer->has_scatter && has_extinction) ||
          (layer->has_absorption && has_scatter))
      {
        return true;
      }
      has_scatter |= layer->has_scatter;
      has_extinction |= layer->has_absorption || layer->has_scatter;
    }
    return false;
  }

  bool has_scatter() const
  {
    for (const auto &layer : layers_) {
      if (layer->has_scatter) {
        return true;
      }
    }
    return false;
  }
  bool has_absorption() const
  {
    for (const auto &layer : layers_) {
      if (layer->has_absorption) {
        return true;
      }
    }
    return false;
  }

  /* Returns true if any volume layer uses the hist list. */
  bool use_hit_list() const;
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Probe Capture.
 * \{ */

class DeferredProbePipeline {
 private:
  Instance &inst_;

  DeferredLayerBase opaque_layer_;

  PassSimple eval_light_ps_ = {"EvalLights"};

  TextureFromPool direct_radiance_txs_[3] = {
      {"probe_direct_radiance_1"}, {"probe_direct_radiance_2"}, {"probe_direct_radiance_3"}};
  TextureFromPool indirect_radiance_txs_[3] = {{"probe_indirect_radiance_1"},
                                               {"probe_indirect_radiance_2"},
                                               {"probe_indirect_radiance_3"}};

  /* Used when there is no feedback radiance buffer. */
  Texture dummy_black = {"dummy_black"};
  gpu::Texture *npr_radiance_input_tx_ = nullptr;

 public:
  DeferredProbePipeline(Instance &inst) : inst_(inst), opaque_layer_(inst)
  {
    float4 data(0.0f);
    dummy_black.ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), GPU_TEXTURE_USAGE_SHADER_READ, data);
    opaque_layer_.is_probe_ = true;
  }

  void begin_sync();
  void end_sync();

  PassMain::Sub *prepass_add(blender::Material *blender_mat,
                             GPUMaterial *gpumat,
                             bool hide_from_raycast,
                             bool force_write_id = false);
  PassMain::Sub *material_add(blender::Material *blender_mat, GPUMaterial *gpumat);
  PassMain::Sub *npr_add(blender::Material *blender_mat, GPUMaterial *gpumat);

  void render(View &view,
              Framebuffer &prepass_fb,
              Framebuffer &combined_fb,
              Framebuffer &gbuffer_fb,
              int2 extent,
              gpu::Texture *combined_tx);

  /* Return the maximum amount of gbuffer layer needed. */
  int header_layer_count() const
  {
    return opaque_layer_.header_layer_count();
  }

  /* Return the maximum amount of gbuffer layer needed. */
  int closure_layer_count() const
  {
    return opaque_layer_.closure_layer_count();
  }

  /* Return the maximum amount of gbuffer layer needed. */
  int normal_layer_count() const
  {
    return opaque_layer_.normal_layer_count();
  }

  bool has_hardware_shadow_surface() const
  {
    return opaque_layer_.has_hardware_shadow_surface_;
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Planar Probe Capture.
 * \{ */

class PlanarProbePipeline : DeferredLayerBase {
  friend DeferredPipeline;
 private:
  Instance &inst_;

  PassSimple eval_light_ps_ = {"EvalLights"};

  TextureFromPool direct_radiance_txs_[3] = {
      {"planar_direct_radiance_1"}, {"planar_direct_radiance_2"}, {"planar_direct_radiance_3"}};
  TextureFromPool indirect_radiance_txs_[3] = {{"planar_indirect_radiance_1"},
                                               {"planar_indirect_radiance_2"},
                                               {"planar_indirect_radiance_3"}};

  /* Used when there is no indirect radiance buffer. */
  Texture dummy_black_ = {"dummy_black"};
  gpu::Texture *npr_radiance_input_tx_ = nullptr;

 public:
  PlanarProbePipeline(Instance &inst) : DeferredLayerBase(inst), inst_(inst)
  {
    float4 data(0.0f);
    dummy_black_.ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), GPU_TEXTURE_USAGE_SHADER_READ, data);
    is_probe_ = true;
  };

  void begin_sync();
  void end_sync();

  PassMain::Sub *prepass_add(blender::Material *blender_mat,
                             GPUMaterial *gpumat,
                             bool hide_from_raycast,
                             bool force_write_id = false);
  PassMain::Sub *material_add(blender::Material *blender_mat, GPUMaterial *gpumat);
  PassMain::Sub *npr_add(blender::Material *blender_mat, GPUMaterial *gpumat);

  void render(View &view,
              gpu::Texture *depth_layer_tx,
              Framebuffer &prepass_fb,
              Framebuffer &gbuffer,
              Framebuffer &combined_fb,
              int2 extent,
              gpu::Texture *combined_tx);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Capture Pipeline
 *
 * \{ */

class CapturePipeline {
 private:
  Instance &inst_;

  PassMain surface_ps_ = {"Capture.Surface"};

 public:
  CapturePipeline(Instance &inst) : inst_(inst) {};

  PassMain::Sub *surface_material_add(Object *ob,
                                      blender::Material *blender_mat,
                                      GPUMaterial *gpumat);

  void sync();
  void render(View &view);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Utility texture
 *
 * 64x64 2D array texture containing LUT tables and blue noises.
 * \{ */

class UtilityTexture : public Texture {
  struct Layer {
    float4 data[UTIL_TEX_SIZE][UTIL_TEX_SIZE];
  };

  static constexpr int lut_size = UTIL_TEX_SIZE;
  static constexpr int lut_size_sqr = lut_size * lut_size;
  static constexpr int layer_count = UTIL_BSDF_LAYER + UTIL_BSDF_LAYER_COUNT;

 public:
  UtilityTexture()
      : Texture("UtilityTx",
                gpu::TextureFormat::SFLOAT_16_16_16_16,
                GPU_TEXTURE_USAGE_SHADER_READ,
                int2(lut_size),
                layer_count,
                nullptr)
  {
    Vector<Layer> data(layer_count);
    {
      Layer &layer = data[UTIL_BLUE_NOISE_LAYER];
      memcpy(layer.data, lut::blue_noise, sizeof(layer));
    }
    {
      Layer &layer = data[UTIL_SSS_TRANSMITTANCE_PROFILE_LAYER];
      for (auto y : IndexRange(lut_size)) {
        for (auto x : IndexRange(lut_size)) {
          /* Repeatedly stored on every row for correct interpolation. */
          layer.data[y][x][0] = lut::burley_sss_profile[x][0];
          layer.data[y][x][1] = lut::random_walk_sss_profile[x][0];
          layer.data[y][x][2] = 0.0f;
          layer.data[y][x][UTIL_DISK_INTEGRAL_COMP] = lut::ltc_disk_integral[y][x][0];
        }
      }
      BLI_assert(UTIL_SSS_TRANSMITTANCE_PROFILE_LAYER == UTIL_DISK_INTEGRAL_LAYER);
    }
    {
      Layer &layer = data[UTIL_LTC_MAT_LAYER];
      memcpy(layer.data, lut::ltc_mat_ggx, sizeof(layer));
    }
    {
      Layer &layer = data[UTIL_BRDF_LAYER];
      for (auto x : IndexRange(lut_size)) {
        for (auto y : IndexRange(lut_size)) {
          layer.data[y][x][0] = lut::brdf_ggx[y][x][0];
          layer.data[y][x][1] = lut::brdf_ggx[y][x][1];
          layer.data[y][x][2] = lut::brdf_ggx[y][x][2];
          layer.data[y][x][3] = 0.0f;
        }
      }
    }
    {
      for (auto layer_id : IndexRange(16)) {
        Layer &layer = data[UTIL_BSDF_LAYER + layer_id];
        for (auto x : IndexRange(lut_size)) {
          for (auto y : IndexRange(lut_size)) {
            layer.data[y][x][0] = lut::bsdf_ggx[layer_id][y][x][0];
            layer.data[y][x][1] = lut::bsdf_ggx[layer_id][y][x][1];
            layer.data[y][x][2] = lut::bsdf_ggx[layer_id][y][x][2];
            layer.data[y][x][3] = lut::btdf_ggx[layer_id][y][x][0];
          }
        }
      }
    }
    GPU_texture_update_mipmap(*this, 0, GPU_DATA_FLOAT, data.data());
  }

  ~UtilityTexture() = default;
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Pipelines
 *
 * Contains Shading passes. Shared between views. Objects will subscribe to at least one of them.
 * \{ */

class PipelineModule {
 private:
  Instance &inst_;

 public:
  BackgroundPipeline background;
  WorldPipeline world;
  WorldVolumePipeline world_volume;
  DeferredProbePipeline probe;
  PlanarProbePipeline planar;
  DeferredPipeline deferred;
  ForwardPipeline forward;
  ShadowPipeline shadow;
  ScreenSpaceShadowFilter shadow_filter;
  VolumePipeline volume;
  CapturePipeline capture;

  UtilityTexture utility_tx;
  PipelineInfoData &data;

  bool has_raycast = false;
  bool needs_npr_emission = false;
  /* Late-bound push constant. PassBase accepts a 32-bit integer pointer for GLSL bool. */
  bool32_t needs_pt_colors = false;
  bool needs_pt_components = false;
  bool needs_pt_global_components = false;
  bool needs_npr_normal = false;
  bool has_hardware_shadow_classification = false;
  bool has_hardware_receiver_depth = false;
  bool has_hardware_cast_shadow_overlap = false;
  const char *native_shadow_requirement = nullptr;
  const char *native_shadow_subject = nullptr;

  PipelineModule(Instance &inst, PipelineInfoData &data)
      : inst_(inst),
        background(inst),
        world(inst),
        world_volume(inst),
        probe(inst),
        planar(inst),
        deferred(inst),
        forward(inst),
        shadow(inst),
        shadow_filter(inst),
        volume(inst),
        capture(inst),
        data(data) {};

  void begin_sync()
  {
    native_shadow_requirement = nullptr;
    native_shadow_subject = nullptr;
    data.ray_type = RAY_TYPE_CAMERA;
    data.can_raycast = true;
    probe.begin_sync();
    planar.begin_sync();
    deferred.begin_sync();
    forward.sync();
    shadow.sync();
    shadow_filter.sync();
    volume.sync();
    capture.sync();

    has_raycast = false;
    needs_npr_emission = false;
    needs_pt_colors = false;
    needs_pt_components = false;
    needs_pt_global_components = false;
    needs_npr_normal = false;
    has_hardware_shadow_classification = false;
    has_hardware_receiver_depth = false;
    has_hardware_cast_shadow_overlap = false;
  }

  void register_pt_npr_inputs(const GPUMaterial *material);
  bool hardware_shadow_classifies_receivers() const;
  bool needs_hardware_receiver_data() const;
  bool needs_prepass_instance_id() const
  {
    return deferred.uses_local_images() || deferred.uses_screen_displace() ||
           needs_hardware_receiver_data();
  }

  void require_native_shadows(const char *reason, const char *subject = nullptr)
  {
    if (native_shadow_requirement == nullptr) {
      native_shadow_requirement = reason;
      native_shadow_subject = subject;
    }
  }

  void end_sync()
  {
    probe.end_sync();
    planar.end_sync();
    deferred.end_sync();
    forward.end_sync();
  }

  PassMain::Sub *material_add(Object *ob,
                              blender::Material *blender_mat,
                              GPUMaterial *gpumat,
                              eMaterialPipeline pipeline_type,
                              eMaterialProbe probe_capture,
                              const SurfaceDrawState &state);
};

/** \} */

}  // namespace eevee
}  // namespace blender
