/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw_engine
 *
 * Volumetric effects rendering using Frostbite's Physically-based & Unified Volumetric Rendering
 * approach.
 * https://www.ea.com/frostbite/news/physically-based-unified-volumetric-rendering-in-frostbite
 *
 * The rendering is separated in 4 stages:
 *
 * - Material Parameters : we collect volume properties of
 *   all participating media in the scene and store them in
 *   a 3D texture aligned with the 3D frustum.
 *   This is done in 2 passes, one that clear the texture
 *   and/or evaluate the world volumes, and the 2nd one that
 *   additively render object volumes.
 *
 * - Light Scattering : the volume properties then are sampled
 *   and light scattering is evaluated for each froxel of the
 *   volume texture. Temporal super-sampling (if enabled) occurs here.
 *
 * - Volume Integration : the scattered light and extinction is
 *   integrated (accumulated) along the view-rays. The result is stored
 *   for every froxel in another texture.
 *
 * - Full-screen Resolve : From the previous stage, we get two
 *   3D textures that contains integrated scattered light and extinction
 *   for "every" positions in the frustum. We only need to sample
 *   them and blend the scene color with those factors. This also
 *   work for alpha blended materials.
 */

#pragma once

#include <memory>

#include "BLI_bounds.hh"
#include "BLI_set.hh"

#include "DRW_gpu_wrapper.hh"
#include "GPU_batch_utils.hh"

#include "eevee_sync.hh"
#include "eevee_volume_shared.hh"

namespace blender::eevee {

class Instance;
class VolumePipeline;
class WorldVolumePipeline;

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

class VolumeModule {
  friend VolumePipeline;
  friend WorldVolumePipeline;

 private:
  Instance &inst_;

  bool enabled_;
  /* Auxiliary views use independent integration textures and never consume main-view history. */
  bool use_history_ = true;
  bool viewport_sampling_is_reset_ = false;
  bool use_reprojection_;
  bool use_lights_;
  bool use_detail_ = false;
  bool has_detail_volume_ = false;
  bool has_sequence_ = false;
  int detail_slab_depth_ = 0;
  std::optional<Bounds<float2>> detail_bounds_;
  int3 detail_size_ = int3(0);
  int4 detail_tiles_ = int4(0);

  /* Track added/removed volume objects to reset the accumulation history. */
  Set<ObjectKey> previous_objects_;
  Set<ObjectKey> current_objects_;

  VolumesInfoData &data_;

  /**
   * Occupancy map that allows to fill froxels that are inside the geometry.
   * It is filled during a pre-pass using atomic operations.
   * Using a 3D bit-field, we only allocate one bit per froxel.
   */
  Texture occupancy_tx_ = {"occupancy_tx"};
  /**
   * List of surface hit for correct occupancy determination.
   * One texture holds the number of hit count and the other the depth and
   * the facing of each hit.
   */
  Texture hit_count_tx_ = {"hit_count_tx"};
  Texture hit_depth_tx_ = {"hit_depth_tx"};
  Texture front_depth_tx_ = {"front_depth_tx"};
  Framebuffer occupancy_fb_ = {"occupancy_fb"};
  Texture detail_occupancy_tx_ = {"detail_occupancy_tx"};
  Texture detail_depth_tx_ = {"detail_depth_tx"};
  Framebuffer detail_fb_ = {"detail_fb"};
  Texture detail_scattering_tx_ = {"detail_scattering_tx"};
  Texture detail_extinction_tx_ = {"detail_extinction_tx"};
  Texture detail_emission_tx_ = {"detail_emission_tx"};
  Texture detail_phase_tx_ = {"detail_phase_tx"};
  Texture detail_phase_weight_tx_ = {"detail_phase_weight_tx"};

  /* Material Parameters */
  Texture prop_scattering_tx_;
  Texture prop_extinction_tx_;
  Texture prop_emission_tx_;
  Texture prop_phase_tx_;
  Texture prop_phase_weight_tx_;

  /* Light Scattering. */
  PassSimple scatter_ps_ = {"Volumes.Scatter"};
  PassSimple scatter_filter_ps_ = {"Volumes.ScatterFilter"};
  Texture scatter_filtered_tx_ = {"volume_scatter_filtered_tx"};
  PassSimple diffusion_ps_ = {"Volumes.Diffusion"};
  Texture diffusion_tx_[2] = {{"volume_diffusion_seed"}, {"volume_diffusion_filtered"}};
  PassSimple detail_scatter_ps_ = {"Volumes.RefinePhase"};
  SwapChain<Texture, 2> scatter_tx_;
  SwapChain<Texture, 2> extinction_tx_;

  /* Render Texture captures run before the main view. Keep their output separate so they cannot
   * replace the main-view history or the integrated result consumed by NPR Refraction. */
  Texture capture_scatter_tx_ = {"capture_scatter_tx"};
  Texture capture_extinction_tx_ = {"capture_extinction_tx"};

  /* Volume Integration */
  PassSimple integration_ps_ = {"Volumes.Integration"};
  Texture integrated_scatter_tx_;
  Texture integrated_transmit_tx_;
  Texture capture_integrated_scatter_tx_ = {"capture_integrated_scatter_tx"};
  Texture capture_integrated_transmit_tx_ = {"capture_integrated_transmit_tx"};

  /* Pass bindings point to these references so the same passes can target either the main-view or
   * capture resources without rebuilding them during rendering. */
  gpu::Texture *scatter_history_tx_ = nullptr;
  gpu::Texture *extinction_history_tx_ = nullptr;
  gpu::Texture *scatter_result_tx_ = nullptr;
  gpu::Texture *scatter_integration_tx_ = nullptr;
  gpu::Texture *extinction_result_tx_ = nullptr;
  gpu::Texture *integrated_scatter_result_tx_ = nullptr;
  gpu::Texture *integrated_transmit_result_tx_ = nullptr;

  /* Full-screen Resolve */
  PassSimple resolve_ps_ = {"Volumes.Resolve"};
  Framebuffer resolve_fb_;

  Texture dummy_scatter_tx_;
  Texture dummy_transmit_tx_;

  View volume_view = {"Volume View"};

  float4x4 history_viewmat_ = float4x4::zero();
  /* Number of re-projected frame into the volume history.
   * Allows continuous integration between interactive and static mode. */
  int history_frame_count_ = 0;
  /* Used to detect change in camera projection type. */
  bool history_camera_is_perspective_ = false;
  /* Must be set to false on every event that makes the history invalid to sample. */
  bool valid_history_ = false;
  /* True after draw_compute() ran for the current frame's lighting evaluation. */
  bool frame_compute_valid_ = false;

  gpu::Batch *cube_batch_ = GPU_batch_unit_cube();

 public:
  VolumeModule(Instance &inst, VolumesInfoData &data) : inst_(inst), data_(data)
  {
    dummy_scatter_tx_.ensure_3d(
        gpu::TextureFormat::UNORM_8_8_8_8, int3(1), GPU_TEXTURE_USAGE_SHADER_READ, float4(0.0f));
    dummy_transmit_tx_.ensure_3d(
        gpu::TextureFormat::UNORM_8_8_8_8, int3(1), GPU_TEXTURE_USAGE_SHADER_READ, float4(1.0f));
  };

  ~VolumeModule()
  {
    GPU_BATCH_DISCARD_SAFE(cube_batch_);
  }

  bool needs_shadow_tagging() const
  {
    return enabled_ && use_lights_;
  }

  /* Return the future value of enabled() that will only be available after end_sync(). */
  bool will_enable() const;

  /** Forward and NPR refraction sample the camera segment at multiple depths. */
  bool use_raster_volume() const;
  bool use_hardware_shadows() const;
  bool can_reuse_frame_compute() const;

  /* Returns the state of the module. */
  bool enabled() const
  {
    return enabled_;
  }

  int3 grid_size()
  {
    return data_.lighting_size;
  }

  const VolumesInfoData &data_get() const
  {
    return data_;
  }

  int prop_emission_depth() const
  {
    return prop_emission_tx_.is_valid() ? prop_emission_tx_.depth() : 1;
  }

  gpu::Batch *unit_cube_batch_get()
  {
    return cube_batch_;
  }

  void init();

  void begin_sync();

  void world_sync(const WorldHandle &world_handle);

  void invalidate_lighting_history()
  {
    if (data_.use_hybrid) {
      valid_history_ = false;
    }
  }

  bool uses_scene_time() const
  {
    return data_.use_hybrid && has_sequence_;
  }

  void object_sync(const ObjectHandle &ob_handle, int grid_extent = 0, bool is_sequence = false);

  void end_sync();

  void restore_sequence_history(draw::Texture &scatter_tx,
                                draw::Texture &extinction_tx,
                                const int3 &tex_size,
                                const float4x4 &viewmat,
                                const float4x4 &winmat_stable,
                                float depth_near,
                                float depth_far,
                                float depth_dist,
                                int frame_count,
                                bool is_persp);
  bool export_sequence_history(std::unique_ptr<draw::Texture> &r_scatter_tx,
                               std::unique_ptr<draw::Texture> &r_extinction_tx,
                               int3 &r_tex_size,
                               float4x4 &r_viewmat,
                               float4x4 &r_winmat_stable,
                               float &r_depth_near,
                               float &r_depth_far,
                               float &r_depth_dist,
                               int &r_frame_count,
                               bool &r_is_persp);

  void set_view(View &main_view, int2 render_extent);
  /* Configure an auxiliary view with its own extent and without temporal history. */
  void set_view(View &main_view, int2 extent, bool use_history);

  /* Render material properties. Needs to be called after `set_view`. */
  void draw_prepass(View &main_view);
  /* Compute scattering and integration. */
  void draw_compute(View &main_view, int2 extent);
  /* Final image compositing. */
  void draw_resolve(View &view);

  /* Final occupancy after resolve. Used by object volume material evaluation. */
  struct {
    /** References to the textures in the module. */
    gpu::Texture *scattering_tx_ = nullptr;
    gpu::Texture *transmittance_tx_ = nullptr;

    template<typename PassType> void bind_resources(PassType &pass)
    {
      pass.bind_texture(VOLUME_SCATTERING_TEX_SLOT, &scattering_tx_);
      pass.bind_texture(VOLUME_TRANSMITTANCE_TEX_SLOT, &transmittance_tx_);
    }
  } result;

  /* Volume property buffers that are populated by objects or world volume shaders. */
  struct {
    /** References to the textures in the module. */
    gpu::Texture *scattering_tx_ = nullptr;
    gpu::Texture *extinction_tx_ = nullptr;
    gpu::Texture *emission_tx_ = nullptr;
    gpu::Texture *phase_tx_ = nullptr;
    gpu::Texture *phase_weight_tx_ = nullptr;
    gpu::Texture *occupancy_tx_ = nullptr;
    gpu::Texture *direct_tx_ = nullptr;
    gpu::Texture *indirect_tx_ = nullptr;
    gpu::Texture *light_weight_tx_ = nullptr;
    gpu::Texture *multiple_tx_ = nullptr;
    gpu::Texture *diffusion_tx_ = nullptr;

    template<typename PassType> void bind_lighting(PassType &pass)
    {
      const GPUSamplerState sampler = {GPU_SAMPLER_FILTERING_LINEAR,
                                       GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                       GPU_SAMPLER_EXTEND_MODE_EXTEND};
      pass.bind_texture(VOLUME_SCATTERING_TEX_SLOT, &direct_tx_, sampler);
      pass.bind_texture(VOLUME_TRANSMITTANCE_TEX_SLOT, &indirect_tx_, sampler);
      pass.bind_texture(VOLUME_LIGHT_WEIGHT_TEX_SLOT, &light_weight_tx_, sampler);
      pass.bind_texture(VOLUME_MULTIPLE_TEX_SLOT, &multiple_tx_, sampler);
      pass.bind_texture(VOLUME_DIFFUSION_TEX_SLOT, &diffusion_tx_, sampler);
    }

    template<typename PassType> void bind_resources(PassType &pass)
    {
      pass.bind_image(VOLUME_PROP_SCATTERING_IMG_SLOT, &scattering_tx_);
      pass.bind_image(VOLUME_PROP_EXTINCTION_IMG_SLOT, &extinction_tx_);
      pass.bind_image(VOLUME_PROP_EMISSION_IMG_SLOT, &emission_tx_);
      pass.bind_image(VOLUME_PROP_PHASE_IMG_SLOT, &phase_tx_);
      pass.bind_image(VOLUME_PROP_PHASE_WEIGHT_IMG_SLOT, &phase_weight_tx_);
      pass.bind_image(VOLUME_OCCUPANCY_SLOT, &occupancy_tx_);
    }
  } properties;

  /* Textures used for object volume occupancy computation. */
  struct {
    /** References to the textures in the module. */
    gpu::Texture *occupancy_tx_ = nullptr;
    gpu::Texture *hit_depth_tx_ = nullptr;
    gpu::Texture *hit_count_tx_ = nullptr;

    template<typename PassType> void bind_resources(PassType &pass)
    {
      pass.bind_image(VOLUME_OCCUPANCY_SLOT, &occupancy_tx_);
      pass.bind_image(VOLUME_HIT_DEPTH_SLOT, &hit_depth_tx_);
      pass.bind_image(VOLUME_HIT_COUNT_SLOT, &hit_count_tx_);
    }
  } occupancy;

 private:
  void compute_resources_select(bool use_history);
  void draw_detail(View &main_view);
};
}  // namespace blender::eevee
