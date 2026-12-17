/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#pragma once

#include "DNA_node_types.h"

#include "eevee_filter_material.hh"
#include "eevee_renderbuffers_shared.hh"

namespace blender::eevee {

static constexpr uint32_t FILTER_TEX_HANDLE_NULL = TEX_HANDLE_NULL;
static constexpr uint32_t FILTER_TEX_HANDLE_RP_COLOR = TEX_HANDLE_RP_COLOR;
static constexpr uint32_t FILTER_TEX_HANDLE_RP_VALUE = TEX_HANDLE_RP_VALUE;
static constexpr uint32_t FILTER_TEX_HANDLE_SCENE = TEX_HANDLE_SCENE;
static constexpr uint32_t FILTER_TEX_HANDLE_FILTER_GRAPH_INPUT = TEX_HANDLE_FILTER_GRAPH_INPUT;
static constexpr uint32_t FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE = TEX_HANDLE_FILTER_GRAPH_TEXTURE;

static int filter_graph_scene_alpha_mode(const int index)
{
  if (index == 0) {
    return FILTER_GRAPH_ALPHA_MODE_TRANSMITTANCE;
  }
  if (index == 1) {
    return FILTER_GRAPH_ALPHA_MODE_DEPTH;
  }
  return FILTER_GRAPH_ALPHA_MODE_OPACITY;
}

struct FilterGraphImageHandle {
  uint32_t type = FILTER_TEX_HANDLE_NULL;
  int index = 0;
  gpu::Texture *texture = nullptr;
  int layer = 0;
  int alpha_mode = FILTER_GRAPH_ALPHA_MODE_OPACITY;
  int source_kind = FILTER_GRAPH_SOURCE_COLOR;
  int2 extent = int2(0);
  gpu::TextureFormat format = gpu::TextureFormat::SFLOAT_16_16_16_16;

  static FilterGraphImageHandle null()
  {
    return {};
  }

  static FilterGraphImageHandle scene(const int index,
                                      const int2 extent,
                                      const gpu::TextureFormat format)
  {
    const int source_kind = (index == 0) ? FILTER_GRAPH_SOURCE_COLOR :
                            (index == 1) ? FILTER_GRAPH_SOURCE_DEPTH :
                                           FILTER_GRAPH_SOURCE_DATA;
    return {FILTER_TEX_HANDLE_SCENE,
            index,
            nullptr,
            0,
            filter_graph_scene_alpha_mode(index),
            source_kind,
            extent,
            format};
  }

  static FilterGraphImageHandle render_pass_color(const int index,
                                                  const int2 extent,
                                                  const gpu::TextureFormat format)
  {
    return {FILTER_TEX_HANDLE_RP_COLOR,
            index,
            nullptr,
            0,
            FILTER_GRAPH_ALPHA_MODE_OPACITY,
            FILTER_GRAPH_SOURCE_COLOR,
            extent,
            format};
  }

  static FilterGraphImageHandle render_pass_value(const int index,
                                                  const int2 extent,
                                                  const gpu::TextureFormat format)
  {
    return {FILTER_TEX_HANDLE_RP_VALUE,
            index,
            nullptr,
            0,
            FILTER_GRAPH_ALPHA_MODE_OPACITY,
            FILTER_GRAPH_SOURCE_VALUE,
            extent,
            format};
  }

  static FilterGraphImageHandle graph_texture(
      gpu::Texture *texture,
      const int layer = 0,
      const int source_kind = FILTER_GRAPH_SOURCE_INTERMEDIATE,
      const int alpha_mode = FILTER_GRAPH_ALPHA_MODE_OPACITY)
  {
    const int2 texture_extent = texture != nullptr ?
                                    int2(GPU_texture_width(texture), GPU_texture_height(texture)) :
                                    int2(0);
    const gpu::TextureFormat texture_format = texture != nullptr ?
                                                  GPU_texture_format(texture) :
                                                  gpu::TextureFormat::SFLOAT_16_16_16_16;
    return {FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE,
            0,
            texture,
            layer,
            alpha_mode,
            source_kind,
            texture_extent,
            texture_format};
  }

  bool is_texture() const
  {
    return type == FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE && texture != nullptr;
  }

  /* Used only while checking repeat feedback, before the first GPU allocation. */
  static FilterGraphImageHandle descriptor(const int2 size, const gpu::TextureFormat format)
  {
    FilterGraphImageHandle result;
    result.type = FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE;
    result.extent = size;
    result.format = format;
    return result;
  }
};

bool filter_graph_input_counts_valid(const NodeEeveeFilterGraphFilterMaterial &storage);
int filter_material_output_count(const blender::Material *material);
int filter_material_output_index_from_socket(const blender::Material *material,
                                             const bNodeSocket &socket);
int filter_graph_aov_index_get(const RenderBuffersInfoData &render_pass,
                               const StringRef name,
                               const bool is_value);
bool filter_mask_object_supported(const Object *object);
Vector<Object *> filter_mask_collection_objects(Collection *collection);
bool filter_graph_stage_dependency_order_get(const bNodeTree &filter_graph,
                                             const SceneEEVEEFilterExecutionStage stage,
                                             Vector<const bNode *> &r_order,
                                             FilterChannelUsage *usage = nullptr);

}  // namespace blender::eevee
