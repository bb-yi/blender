/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "eevee_filter_material.hh"
#include "CLG_log.h"

namespace blender::eevee {

static CLG_LogRef LOG = {"eevee.filter_graph"};

void FilterMaterialModule::reset_graph_texture_pool(const int2 stage_extent,
                                                    const SceneEEVEEFilterExecutionStage stage)
{
  active_graph_texture_pool_ = int(stage);
  BLI_assert(active_graph_texture_pool_ >= 0 &&
             active_graph_texture_pool_ < graph_texture_pools_.size());
  GraphTexturePool &pool = graph_texture_pools_[active_graph_texture_pool_];
  if (pool.stage_extent != stage_extent) {
    pool.entries.clear();
    pool.stage_extent = stage_extent;
  }
  /* Drop entries that were not needed by the previous stage execution. Stage results are
   * resolved into ping/pong textures, so no graph-local handles escape render_stage(). */
  std::erase_if(pool.entries, [](const GraphTexturePoolEntry &entry) { return !entry.used; });
  for (GraphTexturePoolEntry &entry : pool.entries) {
    entry.used = false;
    entry.live = false;
  }
}

Texture *FilterMaterialModule::acquire_graph_texture(const char *name,
                                                     const gpu::TextureFormat format,
                                                     const int2 extent,
                                                     const int layers)
{
  const int layer_count = math::max(1, layers);
  std::vector<GraphTexturePoolEntry> &entries =
      graph_texture_pools_[active_graph_texture_pool_].entries;
  for (GraphTexturePoolEntry &entry : entries) {
    if (!entry.live && entry.format == format && entry.extent == extent &&
        entry.layers == layer_count)
    {
      entry.used = entry.live = true;
      entry.texture->ensure_2d_array(format, extent, layer_count, GPU_TEXTURE_USAGE_GENERAL);
      return entry.texture.get();
    }
  }

  /* A continuously edited scale produces a new extent on almost every redraw. Reconfigure an
   * unused slot instead of retaining a texture for every historical size. Never reuse a slot
   * already referenced by the current graph's handles or resampling caches. */
  for (GraphTexturePoolEntry &entry : entries) {
    if (!entry.used) {
      entry.format = format;
      entry.extent = extent;
      entry.layers = layer_count;
      entry.used = entry.live = true;
      entry.texture->ensure_2d_array(format, extent, layer_count, GPU_TEXTURE_USAGE_GENERAL);
      CLOG_DEBUG(&LOG,
                 "Texture allocation: stage=%d size=%dx%d layers=%d",
                 active_graph_texture_pool_,
                 extent.x,
                 extent.y,
                 layer_count);
      return entry.texture.get();
    }
  }

  GraphTexturePoolEntry entry;
  entry.texture = std::make_unique<Texture>(name);
  entry.format = format;
  entry.extent = extent;
  entry.layers = layer_count;
  entry.used = entry.live = true;
  entry.texture->ensure_2d_array(format, extent, layer_count, GPU_TEXTURE_USAGE_GENERAL);
  CLOG_DEBUG(&LOG,
             "Texture allocation: stage=%d size=%dx%d layers=%d",
             active_graph_texture_pool_,
             extent.x,
             extent.y,
             layer_count);
  entries.push_back(std::move(entry));
  return entries.back().texture.get();
}

}  // namespace blender::eevee
