/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BLI_map.hh"
#include "BLI_vector.hh"
#include "DRW_gpu_wrapper.hh"
#include "draw_handle.hh"
#include "draw_pass.hh"
#include "eevee_defines.hh"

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
    float3 size;
    float4 fade;
  };

  Instance &inst_;
  Map<blender::Material *, GPUMaterial *> materials_;
  Vector<Projector> projectors_;
  draw::PassSimple pass_ = {"Decals"};
  draw::Texture channels_tx_ = {"Decal.Channels"};
  draw::Texture normal_tx_ = {"Decal.Normal"};
  draw::Framebuffer fb_ = {"Decals"};
  bool enabled_ = false;

 public:
  explicit DecalModule(Instance &inst) : inst_(inst) {}

  void begin_sync();
  void sync_object(const draw::ObjectRef &ref);
  void end_sync();
  void render(draw::View &view, int2 extent, bool opaque);

  bool enabled() const
  {
    return enabled_;
  }

  bool has_draws() const
  {
    return !projectors_.is_empty();
  }

  void bind_resources(draw::PassMain &pass)
  {
    if (enabled_) {
      pass.bind_texture(DECAL_CHANNELS_TEX_SLOT, &channels_tx_);
      pass.bind_texture(DECAL_NORMAL_TEX_SLOT, &normal_tx_);
    }
  }
};

}  // namespace blender::eevee
