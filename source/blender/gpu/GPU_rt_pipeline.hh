/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <iterator>

#include "BLI_span.hh"
#include "BLI_vector.hh"
#include "GPU_ray_tracing.hh"
#include "GPU_storage_buffer.hh"
#include "GPU_texture.hh"
#include "GPU_uniform_buffer.hh"

namespace blender::gpu {

struct RTDispatchBindings {
  TopLevelAS *tlas = nullptr;
  UniformBuf *pathtracing_data = nullptr;
  /* ABI order shared by the descriptor layout, dispatch validation and descriptor writes.
   * Slots 20..26 are RPTE buffers, slot 27 holds the compact curve segments. */
  static constexpr uint32_t ssbo_bindings[] = {
      2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
      32, 33, 34, 35, 36, 37, 49, 50, 51, 52, 53, 54, 55, 56};
  /* 用带内联存储的 Vector 持有内存：Span 是非持有视图，从 {…} 临时数组构造会悬垂。 */
  Vector<StorageBuf *, std::size(ssbo_bindings)> ssbos;
  /* Bindings 16..23: unpacked GBuffer and environment. Binding 48: front light shader array. */
  Vector<Texture *, 9> samplers;
  /* 按顺序对应 binding 24..30 和 44..47: NRD images followed by PT-NPR diffuse/specular
   * direct/indirect。31/32 保留给材质纹理和 ReSTIR。 */
  Vector<Texture *, 12> storage_images;
  /* binding 31: 原生分辨率 Mipmap 材质纹理数组 (最多 256 张，空槽用 dummy_texture 填充) */
  Vector<Texture *> bindless_textures;
  Texture *dummy_texture = nullptr;
  /* binding 38..43: 3D 体积采样器 (atlas, indirection, lpv_r, lpv_g, lpv_b, vel_atlas) */
  Vector<Texture *, 6> volume_samplers;
  Texture *dummy_3d_texture = nullptr;
  /* Inline read-only SSBO slices allocated from the submission-scoped upload pool.
   * When present for an ssbo_index, overrides the corresponding ssbos[] slot cleanly. */
  struct RTInlineBuffer {
    uint32_t ssbo_index = 0;
    const void *data = nullptr;
    size_t size_in_bytes = 0;
  };
  Vector<RTInlineBuffer, 4> inline_ssbos;
  /* Writable descriptor bindings for PT tracing. An explicit zero means read-only SSBOs. */
  uint64_t rw_ssbo_binding_mask = (1ULL << 6u) | (1ULL << 7u) | (1ULL << 9u) | (1ULL << 13u) |
                                  (1ULL << 15u) | (1ULL << 32u) | (1ULL << 49u) | (1ULL << 50u) |
                                  (1ULL << 51u) | (1ULL << 52u) | (1ULL << 53u) | (1ULL << 55u);
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t depth = 1;
  uint32_t wg_x = 8;
  uint32_t wg_y = 8;
};

class RTPipeline {
 public:
  virtual ~RTPipeline() = default;
  virtual bool is_valid() const = 0;
  virtual bool dispatch(const RTDispatchBindings &bindings) = 0;
};

/**
 * Request a built-in ray-tracing pipeline or poll a previous request. Both request() and create()
 * require immutable SPIR-V with static storage. Returns false while compiling. Use create() and check
 * is_valid() for the result. A synchronous create() can also wait for an outstanding request.
 */
bool GPU_rt_pipeline_request(const char *name,
                             Span<uint32_t> raygen_spv,
                             Span<uint32_t> miss_spv,
                             Span<uint32_t> closesthit_spv);
RTPipeline *GPU_rt_pipeline_create(const char *name,
                                   Span<uint32_t> raygen_spv,
                                   Span<uint32_t> miss_spv,
                                   Span<uint32_t> closesthit_spv);
/**
 * Request a built-in compute pipeline or poll a previous request. Both request() and create()
 * require immutable SPIR-V with static storage. Returns false while compiling. Use create() and check
 * is_valid() for the result. A synchronous create() can also wait for an outstanding request.
 */
bool GPU_rt_compute_pipeline_request(const char *name, Span<uint32_t> compute_spv);
RTPipeline *GPU_rt_compute_pipeline_create(const char *name, Span<uint32_t> compute_spv);
void GPU_rt_pipeline_free(RTPipeline *pipeline);

}  // namespace blender::gpu
