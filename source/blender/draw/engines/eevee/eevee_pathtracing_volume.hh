/* SPDX-FileCopyrightText: 2026 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "BLI_vector.hh"
#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"
#include "eevee_pathtracing_shared.hh"

struct Depsgraph;
struct Object;
struct bNode;

namespace blender::eevee {

class Instance;

struct RawVoxelGridCPU {
  int3 dims = int3(0);
  float4x4 world_to_grid = float4x4::identity();
  float4x4 grid_to_prev_world = float4x4::identity();
  float voxel_size = 0.05f;
  bool has_velocity = false;
  Vector<float> density;
  Vector<float> flame;
  Vector<float> temperature;
  Vector<float> soot;
  Vector<float3> velocity;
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
  draw::StorageArrayBuffer<VolumeGridRecord, 1> grid_buf_{"PTVolumeGridBuf"};
  Vector<VolumeGridRecord> grids_;

  draw::Texture dummy_3d_tx_ = {"PTDummy3D"};
  draw::Texture brick_atlas_tx_ = {"PTVolBrickAtlas"};
  draw::Texture vel_atlas_tx_ = {"PTVolVelAtlas"};
  draw::Texture indirection_tx_ = {"PTVolIndirection"};

  draw::Texture lpv_prop_r_[2] = {{"PTVolLpvPropR0"}, {"PTVolLpvPropR1"}};
  draw::Texture lpv_prop_g_[2] = {{"PTVolLpvPropG0"}, {"PTVolLpvPropG1"}};
  draw::Texture lpv_prop_b_[2] = {{"PTVolLpvPropB0"}, {"PTVolLpvPropB1"}};
  draw::Texture lpv_accum_r_ = {"PTVolLpvAccumR"};
  draw::Texture lpv_accum_g_ = {"PTVolLpvAccumG"};
  draw::Texture lpv_accum_b_ = {"PTVolLpvAccumB"};

  bool has_vel_atlas_ = false;
  bool lpv_dirty_ = true;

  void ensure_dummy_3d();
  void reset_sync();

  /* 基于真实 BKE_volume API 从 OB_VOLUME 提取 density/flame/temperature/velocity */
  static bool extract_blender_volume_grids(Object *ob,
                                           Depsgraph *depsgraph,
                                           const float4x4 &object_to_world,
                                           const float4x4 &prev_object_to_world,
                                           const VolumeShaderMeta &shader_meta,
                                           RawVoxelGridCPU &out_cpu,
                                           VolumeGridRecord &out_rec);

  /* 将 OB_MESH 上带有程序化节点 (TexNoise / ColorRamp / MapRange / Math) 的体积材质体素化 */
  static bool extract_procedural_volume_grid(const bNode *volume_node,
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
