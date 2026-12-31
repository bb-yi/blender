/* SPDX-FileCopyrightText: 2026 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <memory>

#include "BLI_map.hh"
#include "BLI_vector.hh"
#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"
#include "eevee_pathtracing_shared.hh"

struct Depsgraph;
struct GPUFence;
struct Object;
struct bNode;

namespace blender::eevee {

class Instance;
struct CachedVdbSource;

struct RawVoxelGridCPU {
  int3 dims = int3(0);
  int3 brick_dims = int3(0);
  float4x4 world_to_grid = float4x4::identity();
  float4x4 grid_to_prev_world = float4x4::identity();
  float voxel_size = 0.05f;
  bool has_velocity = false;

  /* 稀疏砖块直出（零拷贝引用 CachedVdbSource，调参/切光时无需重抽或拷贝） */
  bool is_sparse_packed = false;
  std::shared_ptr<const CachedVdbSource> cached_src;

  /* 程序化 Mesh 体积 (<=64³) 继续沿用稠密路径 */
  Vector<float> density;
  Vector<float> flame;
  Vector<float> temperature;
  Vector<float> soot;
  Vector<float3> velocity;

  RawVoxelGridCPU();
  ~RawVoxelGridCPU();
  RawVoxelGridCPU(RawVoxelGridCPU &&) noexcept;
  RawVoxelGridCPU &operator=(RawVoxelGridCPU &&) noexcept;
  RawVoxelGridCPU(const RawVoxelGridCPU &);
  RawVoxelGridCPU &operator=(const RawVoxelGridCPU &);
};

struct VolHalf4 {
  uint16_t x, y, z, w;
};

struct VolumeShaderMeta {
  float3 scatter_rgb = float3(0.8f);
  float3 absorb_rgb = float3(0.0f);
  float3 emission_rgb = float3(0.0f);
  float blackbody_intensity = 0.0f;
  float3 blackbody_tint = float3(1.0f);
  float temperature_kelvin = 1000.0f;
  float anisotropy = 0.0f;
};

class PTVolumeSubsystem {
 public:
  static constexpr int kRingSlots = 4;
  static constexpr int kAtlasRingSlots = 2;

  draw::StorageArrayBuffer<VolumeGridRecord, 1> grid_buf_[kRingSlots] = {
      {"PTVolumeGridBuf0"}, {"PTVolumeGridBuf1"}, {"PTVolumeGridBuf2"}, {"PTVolumeGridBuf3"}};
  Vector<VolumeGridRecord> grids_;

  draw::Texture dummy_3d_tx_ = {"PTDummy3D"};
  std::unique_ptr<draw::Texture> brick_atlas_tx_[kAtlasRingSlots];
  std::unique_ptr<draw::Texture> vel_atlas_tx_[kAtlasRingSlots];
  std::unique_ptr<draw::Texture> indirection_tx_[kRingSlots];

  draw::Texture lpv_prop_r_[2] = {{"PTVolLpvPropR0"}, {"PTVolLpvPropR1"}};
  draw::Texture lpv_prop_g_[2] = {{"PTVolLpvPropG0"}, {"PTVolLpvPropG1"}};
  draw::Texture lpv_prop_b_[2] = {{"PTVolLpvPropB0"}, {"PTVolLpvPropB1"}};
  draw::Texture lpv_accum_r_ = {"PTVolLpvAccumR"};
  draw::Texture lpv_accum_g_ = {"PTVolLpvAccumG"};
  draw::Texture lpv_accum_b_ = {"PTVolLpvAccumB"};

  struct RetiredVolTexture {
    std::unique_ptr<draw::Texture> tex;
    int frames_left = 4;
  };

  /* 三层独立 Ring 槽位：Atlas/Vel 用 2 槽容量分桶复用（覆盖前同步 GPU），彻底杜绝幽灵显存翻倍 */
  bool has_vel_atlas_[kAtlasRingSlots] = {false, false};
  int3 atlas_dims_[kAtlasRingSlots] = {int3(0), int3(0)};
  int3 vel_dims_[kAtlasRingSlots] = {int3(0), int3(0)};
  bool atlas_is_r16_[kAtlasRingSlots] = {false, false};
  int3 ind_dims_[kRingSlots] = {int3(0), int3(0), int3(0), int3(0)};
  int atlas_slot_ = 0;
  int ind_slot_ = 0;
  int grid_slot_ = 0;
  uint32_t atlas_small_uploads_[kAtlasRingSlots] = {};
  bool atlas_submitted_ = false;
  bool ind_submitted_ = false;
  bool grid_submitted_ = false;
  bool lpv_dirty_ = true;
  GPUFence *atlas_fence_[kAtlasRingSlots] = {nullptr, nullptr};
  uint64_t atlas_fence_tick_[kAtlasRingSlots] = {0, 0};
  uint64_t render_tick_ = 0;
  Vector<RetiredVolTexture> retired_vol_textures_;

  /* 源缓存与三层脏标记追踪 */
  uint64_t sync_counter_ = 0;
  uint64_t next_source_uid_ = 1;
  Map<uint64_t, std::shared_ptr<CachedVdbSource>> vdb_source_cache_;

  bool valid_atlas_uploaded_ = false;
  bool valid_ind_uploaded_ = false;
  bool valid_grid_uploaded_ = false;
  uint64_t last_atlas_hash_ = 0;
  uint64_t last_ind_hash_ = 0;
  uint32_t last_grid_count_ = 0;
  int3 last_atlas_dims_ = int3(1, 1, 1);
  float3 last_lpv_wmin_ = float3(0.0f);
  float3 last_lpv_wmax_ = float3(0.5f);
  Vector<VolumeGridRecord> last_uploaded_grids_;

  /* 跨帧复用紧凑上传缓冲（FP16 / R16F / UBYTE，彻底消灭 float4 16B/体素暂存） */
  Vector<VolHalf4> scratch_atlas_px_;
  Vector<uint16_t> scratch_atlas_r16_;
  Vector<uint8_t> scratch_vel_px_;
  Vector<float4> scratch_ind_px_;

  PTVolumeSubsystem() = default;
  ~PTVolumeSubsystem();

  void on_render_tick();

  draw::StorageArrayBuffer<VolumeGridRecord, 1> &current_grid_buf()
  {
    return grid_buf_[grid_slot_];
  }
  gpu::Texture *current_brick_atlas()
  {
    gpu::Texture *tx = brick_atlas_tx_[atlas_slot_] ? brick_atlas_tx_[atlas_slot_]->gpu_texture() :
                                                      nullptr;
    return tx ? tx : dummy_3d_tx_.gpu_texture();
  }
  gpu::Texture *current_vel_atlas()
  {
    gpu::Texture *tx = vel_atlas_tx_[atlas_slot_] ? vel_atlas_tx_[atlas_slot_]->gpu_texture() :
                                                    nullptr;
    return tx ? tx : dummy_3d_tx_.gpu_texture();
  }
  gpu::Texture *current_indirection()
  {
    gpu::Texture *tx = indirection_tx_[ind_slot_] ? indirection_tx_[ind_slot_]->gpu_texture() :
                                                    nullptr;
    return tx ? tx : dummy_3d_tx_.gpu_texture();
  }
  bool current_has_vel_atlas() const
  {
    return has_vel_atlas_[atlas_slot_] && vel_atlas_tx_[atlas_slot_] &&
           (vel_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr);
  }

  void ensure_dummy_3d();
  void reset_sync();

  static bool has_procedural_field(const bNode *volume_node);
  static bool uses_camera_ray_emission(const bNode *volume_node);

  /* 基于真实 BKE_volume API 从 OB_VOLUME 提取（带源缓存，材质/灯光/物体改动时 0 ms 命中） */
  bool extract_blender_volume_grids(Object *ob,
                                    Depsgraph *depsgraph,
                                    const float4x4 &object_to_world,
                                    const float4x4 &prev_object_to_world,
                                    const VolumeShaderMeta &shader_meta,
                                    RawVoxelGridCPU &out_cpu,
                                    VolumeGridRecord &out_rec,
                                    float scene_fps = 24.0f);

  /* 将 OB_MESH 上带有程序化节点 (TexNoise / ColorRamp / MapRange / Math) 的体积材质体素化 */
  static bool extract_procedural_volume_grid(const bNode *volume_node,
                                             const float3 &local_min,
                                             const float3 &local_max,
                                             const float4x4 &object_to_world,
                                             const float4x4 &prev_object_to_world,
                                             const VolumeShaderMeta &shader_meta,
                                             RawVoxelGridCPU &out_cpu,
                                             VolumeGridRecord &out_rec);

  /* 将仅连接 Volume 输出的任意 OB_MESH 用 OpenVDB 体素化（轴对齐立方体且无程序化节点时返回 false 走 OBB 快路径） */
  bool extract_mesh_volume_grid(const Object *ob,
                                bool geometry_dirty,
                                Span<float3> positions,
                                Span<int> corner_verts,
                                Span<int3> corner_tris,
                                const bNode *volume_node,
                                const float3 &local_min,
                                const float3 &local_max,
                                const float4x4 &object_to_world,
                                const float4x4 &prev_object_to_world,
                                const VolumeShaderMeta &shader_meta,
                                RawVoxelGridCPU &out_cpu,
                                VolumeGridRecord &out_rec);

  void build_and_upload(Vector<RawVoxelGridCPU> &cpu_grids,
                        Vector<VolumeGridRecord> &meta_records,
                        Vector<LightRecord> &out_vvl_lights,
                        bool emit_vvl,
                        PathTracingData &data_buf);

  void dispatch_lpv(Instance &inst,
                    draw::View &view,
                    draw::UniformBuffer<PathTracingData> &data_buf,
                    draw::StorageArrayBuffer<LightRecord, 1> &light_buf,
                    draw::StorageArrayBuffer<uint, 4> &sun_indices_buf,
                    gpu::Texture *world_env_tx);
};

}  // namespace blender::eevee
