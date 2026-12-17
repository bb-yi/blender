/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#pragma once

#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include "DRW_gpu_wrapper.hh"
#include "DRW_render.hh"
#include "draw_pass.hh"

#include "BLI_map.hh"
#include "BLI_vector.hh"

#include "GPU_material.hh"

#include "eevee_filter_material_shared.hh"

#include <array>
#include <memory>
#include <string>
#include <vector>

struct bNode;

namespace blender::draw {
class View;
}

namespace blender::eevee {

using namespace draw;
using FilterObjectInfoBuf = draw::UniformArrayBuffer<FilterObjectInfoData, FILTER_OBJECT_INFO_MAX>;
using FilterGraphInputHandleBuf =
    draw::UniformArrayBuffer<FilterGraphInputHandleData, FILTER_GRAPH_INPUT_MAX>;
class Instance;
struct FilterGraphImageHandle;

struct FilterChannelUsage {
  int read = 0;
  int write = 0;
  int split = 0;
  bool writes_outline = false;
};

struct NPRRegionTiles {
  uint resource_id = 0;
  draw::StorageArrayBuffer<uint, 4, true> active{"NPR.Region.ActiveTiles"};
  DrawIndirectBuf command{"NPR.Region.Draw"};
};

class FilterMaterialModule {
 private:
  struct FilterPassEntry {
    const bNode *graph_node = nullptr;
    blender::Material *material = nullptr;
    GPUMaterial *gpumat = nullptr;
    bool uses_aov_input = false;
    bool uses_aov_output = false;
    bool uses_filter_object_mask = false;
    blender::Vector<std::string> conflicting_aov_names;
  };

  struct GraphTexturePoolEntry {
    std::unique_ptr<Texture> texture;
    gpu::TextureFormat format = gpu::TextureFormat::SFLOAT_16_16_16_16;
    int2 extent = int2(0);
    int layers = 0;
    bool used = false;
    bool live = false;
  };
  struct GraphTexturePool {
    std::vector<GraphTexturePoolEntry> entries;
    int2 stage_extent = int2(0);
    int allocations = 0;
    int copies = 0;
    int resamples = 0;
    int dispatches = 0;
    uint64_t peak_live_bytes = 0;
    bool profiling = false;

    void record_peak(uint64_t scratch_bytes = 0);
  };

  Instance &inst_;

  blender::Vector<FilterPassEntry> entries_;
  Framebuffer local_fb_ = {"NPR.Graph.Pass"};
  Framebuffer framebuffer_ = {"FilterMaterial.Framebuffer"};
  Framebuffer channel_fb_ = {"FilterMaterial.Channel"};
  FilterGraphImageHandle read_channel(int source, int2 extent, draw::View &view);
  void write_channel(int source, const FilterGraphImageHandle &image, draw::View &view);
  Texture ping_tx_ = {"FilterMaterial.Ping"};
  Texture pong_tx_ = {"FilterMaterial.Pong"};
  Texture graph_black_tx_ = {"FilterMaterial.GraphBlack"};
  Vector<std::unique_ptr<Framebuffer>> graph_input_fbs_;
  /* Each execution stage retains only its own current working set. */
  std::array<GraphTexturePool, 4> graph_texture_pools_;
  int active_graph_texture_pool_ = 0;
  uint64_t previous_shader_timestamp_ = 0;
  FilterObjectInfoBuf filter_object_info_buf_ = {"FilterObjectInfoBuf"};
  FilterGraphInputHandleBuf filter_graph_input_buf_ = {"FilterGraphInputBuf"};
  bool uses_scene_depth_ = false;
  bool uses_scene_normal_ = false;
  bool uses_scene_position_ = false;
  bool uses_cryptomatte_object_ = false;
  bool needs_object_mask_ = false;
  bool uses_aov_ = false;
  blender::Vector<std::string> used_aov_names_;
  bool uses_scene_time_ = false;
  uint64_t image_revision_ = 0;

  void reset_graph_texture_pool(int2 stage_extent, SceneEEVEEFilterExecutionStage stage);
  Texture *acquire_graph_texture(const char *name,
                                 gpu::TextureFormat format,
                                 int2 extent,
                                 int layers);
  void flood_boundary(
      gpu::Texture *mask, int layer, float threshold, int2 size, TextureFromPool &nearest);
  void compute_sdf(const FilterGraphImageHandle &mask, Texture &result);
  void extend_image(const FilterGraphImageHandle &image,
                    const FilterGraphImageHandle &mask,
                    float threshold,
                    float distance,
                    Texture &result);
  void render_filter_entry(const FilterPassEntry &entry,
                           gpu::Texture *scene_color_tx,
                           int2 extent,
                           int2 pass_extent,
                           Texture &graph_input_tx,
                           Texture &output_tx,
                           int layer,
                           int output_index,
                           const std::array<gpu::Texture *, 4> &direct_inputs,
                           draw::View &view);
  void update_filter_object_mask_buffer(GPUMaterial *gpumat);
  bool sync_pass_entry(blender::Material *material, FilterPassEntry &entry,
                       bNodeTree *tree = nullptr, uint32_t stage = 0, int extra_inputs = 0);
  void bind_filter_resources(PassSimple &pass);

 public:
  FilterMaterialModule(Instance &inst) : inst_(inst) {}

  FilterChannelUsage channels;
  /* Current outline, including camera effects already applied at the selected stage. */
  gpu::Texture *outline_input = nullptr;
  int written_data = 0;

  void init();
  void begin_sync();
  void end_sync() {}
  GPUMaterial *sync_local_pass(blender::Material *material, bNodeTree *tree, uint32_t stage,
                               int extra_inputs);
  void render_local_pass(draw::View &view, GPUMaterial *material, gpu::Texture *snapshot,
                         Span<FilterGraphInputHandleData> inputs, Texture &source, Texture &target,
                         gpu::Texture *coverage, gpu::Texture *offsets, int2 origin,
                         int2 resolution, float4 grid, NPRRegionTiles &tiles, Span<gpu::Texture *> region_inputs,
                         Span<gpu::Texture *> additional_inputs);

  bool uses_aov() const;
  bool uses_aov_name(const char *name) const;
  bool uses_scene_depth() const
  {
    return uses_scene_depth_;
  }
  bool uses_scene_normal() const
  {
    return uses_scene_normal_;
  }
  bool uses_scene_position() const
  {
    return uses_scene_position_;
  }
  bool uses_scene_time() const
  {
    return uses_scene_time_;
  }
  bool needs_object_mask() const
  {
    return needs_object_mask_;
  }
  bool uses_cryptomatte_object() const
  {
    return uses_cryptomatte_object_;
  }
  int material_count() const
  {
    return int(entries_.size());
  }

  bool has_stage_entries(SceneEEVEEFilterExecutionStage stage) const;
  gpu::Texture *render_stage(draw::View &view,
                             gpu::Texture *input_tx,
                             int2 extent,
                             SceneEEVEEFilterExecutionStage stage);
};

}  // namespace blender::eevee
