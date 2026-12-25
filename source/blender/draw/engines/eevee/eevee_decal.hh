/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BLI_map.hh"
#include "BLI_vector.hh"
#include "DRW_gpu_wrapper.hh"
#include "draw_handle.hh"
#include "draw_pass.hh"
#include "eevee_material.hh"

struct GPUMaterial;

namespace blender::eevee {

class Instance;

class DecalModule {
  struct Projector {
    draw::ObjectKey key;
    GPUMaterial *material;
    uint resource;
    int order;
    int channels;
    bool linked;
    float3 size;
    float max_distance;
    int projection_axis;
    float3 projection_limits;
    float4 influence;
    float2 opacity;
    int modes;
    float3 center;
    float3 radius;
    Span<gpu::Batch *> mesh_batches;
  };

  Instance &inst_;
  Map<blender::Material *, GPUMaterial *> materials_;
  Map<blender::Material *, GPUMaterial *> mesh_materials_;
  Map<blender::Material *, GPUMaterial *> ortho_materials_;
  Vector<Projector> projectors_;
  Vector<Projector> final_color_projectors_;
  draw::StorageArrayBuffer<uint, 128> sorted_ids_{"DecalResourceIDs"};
  draw::StorageArrayBuffer<uint, 128> final_color_sorted_ids_{"DecalFinalColorResourceIDs"};
  draw::StorageArrayBuffer<uint, 4> link_words_{"DecalReceiverLinks"};
  uint64_t link_revision_ = 0;
  uint link_stride_ = 0;
  draw::PassSimple pass_ = {"Decals"};
  draw::PassSimple final_color_pass_ = {"DecalsFinalColor"};
  eClosureBits closure_bits_ = CLOSURE_NONE;
  draw::Framebuffer fb_ = {"Decals"};
  bool enabled_ = false;
  int draw_count_ = 0;
  int final_color_draw_count_ = 0;

  void build_pass(draw::PassSimple &pass,
                  Vector<Projector> &projectors,
                  draw::StorageArrayBuffer<uint, 128> &sorted_ids,
                  int &draw_count);

 public:
  explicit DecalModule(Instance &inst) : inst_(inst) {}

  void begin_sync();
  void sync_object(const draw::ObjectRef &ref);
  void end_sync();
  void render(draw::View &view, int2 extent);
  void render_final_color(draw::View &view, int2 extent);

  bool enabled() const
  {
    return enabled_;
  }

  bool has_gbuffer_draws() const
  {
    return !projectors_.is_empty();
  }

  bool has_final_color_draws() const
  {
    return !final_color_projectors_.is_empty();
  }

  bool has_draws() const
  {
    return !projectors_.is_empty() || !final_color_projectors_.is_empty();
  }

  eClosureBits closure_bits() const
  {
    return closure_bits_;
  }
};

}  // namespace blender::eevee
