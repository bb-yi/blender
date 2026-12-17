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

#include <string>
#include <memory>
#include <vector>
#include <array>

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
    Span<gpu::Texture *> region_inputs;
    float4 grid = float4(1, 1, 0, 0);
    Span<gpu::Texture *> additional_inputs;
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
  };
  struct GraphTexturePool {
    std::vector<GraphTexturePoolEntry> entries;
    int2 stage_extent = int2(0);
  };

  Instance &inst_;

  blender::Vector<FilterPassEntry> entries_;
  Framebuffer local_fb_ = {"NPR.Graph.Pass"};
  Framebuffer framebuffer_ = {"FilterMaterial.Framebuffer"};
  Framebuffer geometry_line_input_fb_ = {"FilterMaterial.GeometryLines"};
  Texture ping_tx_ = {"FilterMaterial.Ping"};
  Texture pong_tx_ = {"FilterMaterial.Pong"};
  Texture graph_black_tx_ = {"FilterMaterial.GraphBlack"};
  Vector<std::unique_ptr<Framebuffer>> graph_input_fbs_;
  /* Each execution stage retains only its own current working set. */
  std::array<GraphTexturePool, 4> graph_texture_pools_;
  int active_graph_texture_pool_ = 0;
  FilterObjectInfoBuf filter_object_info_buf_ = {"FilterObjectInfoBuf"};
  FilterGraphInputHandleBuf filter_graph_input_buf_ = {"FilterGraphInputBuf"};
  bool uses_scene_depth_ = false;
  bool uses_scene_normal_ = false;
  bool uses_scene_position_ = false;
  bool uses_cryptomatte_object_ = false;
  bool uses_aov_ = false;
  blender::Vector<std::string> used_aov_names_;
  bool uses_scene_time_ = false;

  void reset_graph_texture_pool(int2 stage_extent, SceneEEVEEFilterExecutionStage stage);
  Texture *acquire_graph_texture(const char *name,
                                 gpu::TextureFormat format,
                                 int2 extent,
                                 int layers);
  void update_filter_object_mask_buffer(GPUMaterial *gpumat);
  bool sync_pass_entry(blender::Material *material, FilterPassEntry &entry,
                       bNodeTree *tree = nullptr, uint32_t stage = 0, int extra_inputs = 0);
  void draw_filter(draw::View &view,
                   const FilterPassEntry &entry,
                   gpu::Texture *scene_color_tx,
                   gpu::Texture *aov_color_tx,
                   gpu::Texture *aov_value_tx,
                   int2 pass_extent,
                   Texture &graph_input_tx,
                   Texture &output_tx,
                   int2 origin,
                   bool local_domain,
                   int2 local_extent = int2(0),
                   gpu::Texture *coverage = nullptr,
                   gpu::Texture *offsets = nullptr,
                   NPRRegionTiles *tiles = nullptr);

 public:
  FilterMaterialModule(Instance &inst) : inst_(inst) {}

  void init();
  void begin_sync();
  void end_sync() {}
  GPUMaterial *sync_local_pass(blender::Material *material, bNodeTree *tree, uint32_t stage,
                               int extra_inputs);
  void render_local_pass(draw::View &view, GPUMaterial *material, gpu::Texture *snapshot,
                         Span<FilterGraphInputHandleData> inputs, Texture &source, Texture &target,
                         gpu::Texture *coverage, gpu::Texture *offsets, int2 origin, int2 size,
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
