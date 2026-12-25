/* SPDX-FileCopyrightText: 2026 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

#include "BLI_task.hh"

#include "BKE_object_types.hh"
#include "BKE_volume.hh"
#include "BKE_volume_grid.hh"
#include "BKE_volume_openvdb.hh"
#include "DEG_depsgraph_query.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "DNA_color_types.h"
#include "DNA_colorband_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_volume_types.h"

#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "eevee_instance.hh"
#include "eevee_pathtracing_volume.hh"
#include "eevee_shader.hh"

#ifdef WITH_OPENVDB
#  include <openvdb/openvdb.h>
#  include <openvdb/tools/LevelSetUtil.h>
#  include <openvdb/tools/MeshToVolume.h>
#endif

namespace blender::eevee {

/* 使用 eevee_pathtracing_volume.hh 中定义的 VolHalf4 */

static inline uint16_t vdb_float_to_half(float val)
{
  uint32_t f;
  std::memcpy(&f, &val, sizeof(f));
  const uint32_t sign = (f >> 16) & 0x8000u;
  const uint32_t abs_f = f & 0x7FFFFFFFu;
  if (abs_f >= 0x477FE000u) {
    return (abs_f > 0x7F800000u) ? 0u : uint16_t(sign | 0x7BFFu);
  }
  if (abs_f < 0x38800000u) {
    const uint32_t shift = 113u - (abs_f >> 23);
    if (shift >= 24u) {
      return uint16_t(sign);
    }
    const uint32_t mant = (abs_f & 0x007FFFFFu) | 0x00800000u;
    return uint16_t(sign | ((mant + (1u << (shift - 1u))) >> shift));
  }
  const uint32_t exp = ((abs_f >> 23) - 112u) << 10;
  const uint32_t mant = (abs_f & 0x007FFFFFu) >> 13;
  return uint16_t(sign | exp | mant);
}

static inline float vdb_half_to_float(uint16_t h)
{
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x03FFu;
  uint32_t f;
  if (exp == 0u) {
    if (mant == 0u) {
      f = sign;
    }
    else {
      uint32_t m = mant;
      uint32_t e = 127u - 14u;
      while ((m & 0x0400u) == 0u) {
        m <<= 1;
        e--;
      }
      f = sign | (e << 23) | ((m & 0x03FFu) << 13);
    }
  }
  else if (exp == 31u) {
    f = sign | 0x7F800000u | (mant << 13);
  }
  else {
    f = sign | ((exp + 112u) << 23) | (mant << 13);
  }
  float out;
  std::memcpy(&out, &f, sizeof(out));
  return out;
}

struct CachedVdbSource {
  uint64_t source_uid = 0;
  uint64_t last_sync_id = 0;

  const void *d_ptr = nullptr;
  const void *f_ptr = nullptr;
  const void *t_ptr = nullptr;
  const void *v_ptr = nullptr;
  const void *vx_ptr = nullptr;
  const void *vy_ptr = nullptr;
  const void *vz_ptr = nullptr;
  size_t d_leaves = 0;
  size_t f_leaves = 0;
  size_t t_leaves = 0;
  size_t v_leaves = 0;
  uint64_t d_voxels = 0;
  uint64_t f_voxels = 0;
  uint64_t t_voxels = 0;
  uint64_t v_voxels = 0;
  float4x4 ref_idx_to_obj = float4x4::identity();
  float4x4 grid_to_obj = float4x4::identity();

  int3 dims = int3(0);
  int3 brick_dims = int3(0);
  float voxel_size = 0.05f;
  float max_t = 0.0f;
  float max_vel = 0.0f;
  bool smoke_only = false;
  bool has_velocity = false;
  float3 tight_min_g = float3(0.0f);
  float3 tight_max_g = float3(1.0f);

  bool is_mesh_volume = false;
  const void *mesh_pos_ptr = nullptr;
  const void *mesh_tris_ptr = nullptr;
  size_t mesh_vert_count = 0;
  size_t mesh_tri_count = 0;
  float3 mesh_lmin = float3(0.0f);
  float3 mesh_lmax = float3(0.0f);
  uint64_t proc_hash = 0;
  bool proc_em_linked = false;

  Vector<int3> active_brick_coords;
  Vector<float3> active_brick_max_dft;
  Vector<float> active_brick_sum_f;
  Vector<VolHalf4> sparse_atlas;
  Vector<uint16_t> sparse_atlas_r16;
  Vector<VolHalf4> sparse_vel; /* 6^3 半分辨率 (216 体素/砖) */
};

RawVoxelGridCPU::RawVoxelGridCPU() = default;
RawVoxelGridCPU::~RawVoxelGridCPU() = default;
RawVoxelGridCPU::RawVoxelGridCPU(RawVoxelGridCPU &&) noexcept = default;
RawVoxelGridCPU &RawVoxelGridCPU::operator=(RawVoxelGridCPU &&) noexcept = default;
RawVoxelGridCPU::RawVoxelGridCPU(const RawVoxelGridCPU &) = default;
RawVoxelGridCPU &RawVoxelGridCPU::operator=(const RawVoxelGridCPU &) = default;

PTVolumeSubsystem::~PTVolumeSubsystem()
{
  bool has_gpu_res = !retired_vol_textures_.is_empty() || dummy_3d_tx_.gpu_texture() != nullptr;
  for (int i = 0; i < kAtlasRingSlots && !has_gpu_res; i++) {
    has_gpu_res |=
        (brick_atlas_tx_[i] && brick_atlas_tx_[i]->gpu_texture() != nullptr) ||
        (vel_atlas_tx_[i] && vel_atlas_tx_[i]->gpu_texture() != nullptr);
  }
  for (int i = 0; i < kRingSlots && !has_gpu_res; i++) {
    has_gpu_res |= (indirection_tx_[i] && indirection_tx_[i]->gpu_texture() != nullptr);
  }
  if (has_gpu_res) {
    GPU_finish();
  }
  retired_vol_textures_.clear();
  for (int i = 0; i < kAtlasRingSlots; i++) {
    brick_atlas_tx_[i].reset();
    vel_atlas_tx_[i].reset();
  }
  for (int i = 0; i < kRingSlots; i++) {
    indirection_tx_[i].reset();
  }
}

void PTVolumeSubsystem::on_render_tick()
{
  atlas_submitted_ = true;
  ind_submitted_ = true;
  grid_submitted_ = true;

  for (int64_t i = retired_vol_textures_.size() - 1; i >= 0; i--) {
    if (--retired_vol_textures_[i].frames_left <= 0) {
      retired_vol_textures_.remove_and_reorder(i);
    }
  }
}

void PTVolumeSubsystem::ensure_dummy_3d()
{
  const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  dummy_3d_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                         int3(1, 1, 1),
                         GPU_TEXTURE_USAGE_SHADER_READ,
                         zero);
}

void PTVolumeSubsystem::reset_sync()
{
  grids_.clear();
  sync_counter_++;
}

bool PTVolumeSubsystem::extract_blender_volume_grids(Object *ob,
                                                     Depsgraph *depsgraph,
                                                     const float4x4 &object_to_world,
                                                     const float4x4 &prev_object_to_world,
                                                     const VolumeShaderMeta &shader_meta,
                                                     RawVoxelGridCPU &out_cpu,
                                                     VolumeGridRecord &out_rec)
{
#ifndef WITH_OPENVDB
  UNUSED_VARS(ob, depsgraph, object_to_world, prev_object_to_world, shader_meta, out_cpu, out_rec);
  return false;
#else
  if (ob == nullptr || ob->type != OB_VOLUME || ob->data == nullptr || depsgraph == nullptr) {
    return false;
  }
  Volume *volume = id_cast<Volume *>(ob->data);
  if (!BKE_volume_load(volume, DEG_get_bmain(depsgraph))) {
    return false;
  }

  const bke::VolumeGridData *dens_gd = BKE_volume_grid_find(volume, "density");
  if (dens_gd == nullptr) {
    dens_gd = BKE_volume_grid_active_get_for_read(volume);
  }
  const bke::VolumeGridData *flame_gd = BKE_volume_grid_find(volume, "flame");
  if (flame_gd == nullptr) {
    flame_gd = BKE_volume_grid_find(volume, "flames");
  }
  if (flame_gd == nullptr) {
    flame_gd = BKE_volume_grid_find(volume, "heat");
  }
  const bke::VolumeGridData *temp_gd = BKE_volume_grid_find(volume, "temperature");
  if (temp_gd == nullptr) {
    temp_gd = BKE_volume_grid_find(volume, "temp");
  }
  if (dens_gd == nullptr && flame_gd == nullptr && temp_gd == nullptr) {
    return false;
  }
  const bke::VolumeGridData *ref_gd = dens_gd ? dens_gd : (flame_gd ? flame_gd : temp_gd);

  bke::VolumeTreeAccessToken ref_tok, dens_tok, flame_tok, temp_tok, vel_tok, vx_tok, vy_tok, vz_tok;
  openvdb::GridBase::ConstPtr ref_base = ref_gd->grid_ptr(ref_tok);
  if (!ref_base) {
    return false;
  }

  openvdb::GridBase::ConstPtr gb_d = dens_gd ? ((dens_gd == ref_gd) ? ref_base : dens_gd->grid_ptr(dens_tok)) : nullptr;
  openvdb::GridBase::ConstPtr gb_f = flame_gd ? ((flame_gd == ref_gd) ? ref_base : flame_gd->grid_ptr(flame_tok)) : nullptr;
  openvdb::GridBase::ConstPtr gb_t = temp_gd ? ((temp_gd == ref_gd) ? ref_base : temp_gd->grid_ptr(temp_tok)) : nullptr;
  auto fg_d = openvdb::gridConstPtrCast<openvdb::FloatGrid>(gb_d);
  auto fg_f = openvdb::gridConstPtrCast<openvdb::FloatGrid>(gb_f);
  auto fg_t = openvdb::gridConstPtrCast<openvdb::FloatGrid>(gb_t);

  openvdb::Vec3SGrid::ConstPtr vg_vel;
  openvdb::FloatGrid::ConstPtr fg_vx, fg_vy, fg_vz;
  const bke::VolumeGridData *vel_gd =
      (volume->velocity_grid[0] != '\0') ? BKE_volume_grid_find(volume, volume->velocity_grid) :
                                           nullptr;
  if (vel_gd != nullptr) {
    vg_vel = openvdb::gridConstPtrCast<openvdb::Vec3SGrid>(vel_gd->grid_ptr(vel_tok));
  }
  if (!vg_vel && volume->runtime != nullptr && volume->runtime->velocity_x_grid[0] != '\0') {
    const bke::VolumeGridData *vx = BKE_volume_grid_find(volume, volume->runtime->velocity_x_grid);
    const bke::VolumeGridData *vy = BKE_volume_grid_find(volume, volume->runtime->velocity_y_grid);
    const bke::VolumeGridData *vz = BKE_volume_grid_find(volume, volume->runtime->velocity_z_grid);
    if (vx && vy && vz) {
      fg_vx = openvdb::gridConstPtrCast<openvdb::FloatGrid>(vx->grid_ptr(vx_tok));
      fg_vy = openvdb::gridConstPtrCast<openvdb::FloatGrid>(vy->grid_ptr(vy_tok));
      fg_vz = openvdb::gridConstPtrCast<openvdb::FloatGrid>(vz->grid_ptr(vz_tok));
    }
  }

  const float4x4 ref_idx_to_obj = BKE_volume_transform_to_blender(ref_base->transform());
  const size_t d_leaves = fg_d ? fg_d->tree().leafCount() : 0u;
  const size_t f_leaves = fg_f ? fg_f->tree().leafCount() : 0u;
  const size_t t_leaves = fg_t ? fg_t->tree().leafCount() : 0u;
  const size_t v_leaves = vg_vel ? vg_vel->tree().leafCount() :
                          (fg_vx ? fg_vx->tree().leafCount() : 0u);
  const uint64_t d_voxels = fg_d ? uint64_t(fg_d->tree().activeVoxelCount()) : 0u;
  const uint64_t f_voxels = fg_f ? uint64_t(fg_f->tree().activeVoxelCount()) : 0u;
  const uint64_t t_voxels = fg_t ? uint64_t(fg_t->tree().activeVoxelCount()) : 0u;
  const uint64_t v_voxels = vg_vel ? uint64_t(vg_vel->tree().activeVoxelCount()) :
                            (fg_vx ? uint64_t(fg_vx->tree().activeVoxelCount()) : 0u);

  /* 查源缓存：不锁原始 OpenVDB 指针，改用指针+叶数+活跃体素数指纹防 ABA */
  const uint64_t vol_cache_key = uint64_t(volume->id.session_uid);
  std::shared_ptr<CachedVdbSource> cached_entry =
      vdb_source_cache_.lookup_default(vol_cache_key, nullptr);

  const bool cache_hit =
      (cached_entry != nullptr) &&
      (cached_entry->d_ptr == fg_d.get()) &&
      (cached_entry->f_ptr == fg_f.get()) &&
      (cached_entry->t_ptr == fg_t.get()) &&
      (cached_entry->v_ptr == vg_vel.get()) &&
      (cached_entry->vx_ptr == fg_vx.get()) &&
      (cached_entry->vy_ptr == fg_vy.get()) &&
      (cached_entry->vz_ptr == fg_vz.get()) &&
      (cached_entry->d_leaves == d_leaves) &&
      (cached_entry->f_leaves == f_leaves) &&
      (cached_entry->t_leaves == t_leaves) &&
      (cached_entry->v_leaves == v_leaves) &&
      (cached_entry->d_voxels == d_voxels) &&
      (cached_entry->f_voxels == f_voxels) &&
      (cached_entry->t_voxels == t_voxels) &&
      (cached_entry->v_voxels == v_voxels) &&
      (cached_entry->ref_idx_to_obj == ref_idx_to_obj);

  if (!cache_hit) {
    cached_entry.reset();
    vdb_source_cache_.remove(vol_cache_key);

    openvdb::CoordBBox coordbbox;
    ref_base->baseTree().evalLeafBoundingBox(coordbbox);
    /* TreeBase 无 hasActiveTiles()，evalActiveVoxelBoundingBox 自身会判空，空则保持 coordbbox 不变 */
    if (coordbbox.empty()) {
      ref_base->baseTree().evalActiveVoxelBoundingBox(coordbbox);
    }

    auto merge_bbox = [&](const bke::VolumeGridData *gd, const openvdb::GridBase::ConstPtr &gb) {
      if (gd == nullptr || gd == ref_gd || !gb) return;
      openvdb::CoordBBox cb;
      if ((gb->baseTree().evalLeafBoundingBox(cb) || gb->baseTree().evalActiveVoxelBoundingBox(cb)) &&
          !cb.empty())
      {
        const openvdb::BBoxd wb = gb->transform().indexToWorld(
            openvdb::BBoxd(cb.min().asVec3d(), cb.max().asVec3d()));
        const openvdb::BBoxd ib = ref_base->transform().worldToIndex(wb);
        coordbbox.expand(openvdb::Coord::floor(ib.min()));
        coordbbox.expand(openvdb::Coord::ceil(ib.max()));
      }
    };
    merge_bbox(flame_gd, gb_f);
    merge_bbox(temp_gd, gb_t);
    if (coordbbox.empty()) {
      return false;
    }

    auto floor_div8 = [](int v) { return (v >= 0) ? (v >> 3) : -(((-v) + 7) >> 3); };

    openvdb::Coord min_c = coordbbox.min();
    const openvdb::Coord max_c = coordbbox.max();
    const int raw_max_axis = std::max(
        max_c.x() - min_c.x() + 1, std::max(max_c.y() - min_c.y() + 1, max_c.z() - min_c.z() + 1));
    const int stride = std::max(1, (raw_max_axis + 1023) / 1024);
    if (stride == 1) {
      min_c = openvdb::Coord(floor_div8(min_c.x()) * 8,
                             floor_div8(min_c.y()) * 8,
                             floor_div8(min_c.z()) * 8);
    }
    const openvdb::Coord raw_dim(
        max_c.x() - min_c.x() + 1, max_c.y() - min_c.y() + 1, max_c.z() - min_c.z() + 1);
    const int3 dims(std::max(1, (raw_dim.x() + stride - 1) / stride),
                    std::max(1, (raw_dim.y() + stride - 1) / stride),
                    std::max(1, (raw_dim.z() + stride - 1) / stride));
    const int3 bd((dims.x + 7) / 8, (dims.y + 7) / 8, (dims.z + 7) / 8);

    const float3 obj_vox_sz = float3(
        math::length(ref_idx_to_obj.x.xyz()),
        math::length(ref_idx_to_obj.y.xyz()),
        math::length(ref_idx_to_obj.z.xyz()));

    const bool smoke_only = (!fg_f && !fg_t);
    auto src = std::make_shared<CachedVdbSource>();
    src->source_uid = next_source_uid_++;
    src->d_ptr = fg_d.get();
    src->f_ptr = fg_f.get();
    src->t_ptr = fg_t.get();
    src->v_ptr = vg_vel.get();
    src->vx_ptr = fg_vx.get();
    src->vy_ptr = fg_vy.get();
    src->vz_ptr = fg_vz.get();
    src->d_leaves = d_leaves;
    src->f_leaves = f_leaves;
    src->t_leaves = t_leaves;
    src->v_leaves = v_leaves;
    src->d_voxels = d_voxels;
    src->f_voxels = f_voxels;
    src->t_voxels = t_voxels;
    src->v_voxels = v_voxels;
    src->ref_idx_to_obj = ref_idx_to_obj;
    src->dims = dims;
    src->brick_dims = bd;
    src->voxel_size = std::max(
        (obj_vox_sz.x + obj_vox_sz.y + obj_vox_sz.z) * (float(stride) / 3.0f), 1e-4f);
    src->smoke_only = smoke_only;
    src->has_velocity = bool(vg_vel) || (bool(fg_vx) && bool(fg_vy) && bool(fg_vz));

    const size_t total_bricks = size_t(bd.x) * size_t(bd.y) * size_t(bd.z);
    Vector<uint8_t> brick_mask(total_bricks, 0);

    auto mark_grid_sparse = [&](const openvdb::FloatGrid::ConstPtr &fg) {
      if (!fg) return;
      const bool same_xf = (fg->transform() == ref_base->transform());
      const float4x4 other_to_ref =
          same_xf ? float4x4::identity() :
                    (math::invert(ref_idx_to_obj) * BKE_volume_transform_to_blender(fg->transform()));
      auto mark_bbox = [&](const openvdb::CoordBBox &lbb) {
        int3 bmin, bmax;
        if (same_xf) {
          bmin = int3((lbb.min().x() - min_c.x()) / stride - 2,
                      (lbb.min().y() - min_c.y()) / stride - 2,
                      (lbb.min().z() - min_c.z()) / stride - 2);
          bmax = int3((lbb.max().x() - min_c.x()) / stride + 2,
                      (lbb.max().y() - min_c.y()) / stride + 2,
                      (lbb.max().z() - min_c.z()) / stride + 2);
        }
        else {
          float3 rmin(1e30f), rmax(-1e30f);
          for (int c = 0; c < 8; c++) {
            const float3 oc(float((c & 1) ? lbb.max().x() : lbb.min().x()),
                            float((c & 2) ? lbb.max().y() : lbb.min().y()),
                            float((c & 4) ? lbb.max().z() : lbb.min().z()));
            const float3 rc = math::transform_point(other_to_ref, oc);
            rmin = math::min(rmin, rc);
            rmax = math::max(rmax, rc);
          }
          bmin = int3(int(floorf(rmin.x) - min_c.x()) / stride - 2,
                      int(floorf(rmin.y) - min_c.y()) / stride - 2,
                      int(floorf(rmin.z) - min_c.z()) / stride - 2);
          bmax = int3(int(ceilf(rmax.x) - min_c.x()) / stride + 2,
                      int(ceilf(rmax.y) - min_c.y()) / stride + 2,
                      int(ceilf(rmax.z) - min_c.z()) / stride + 2);
        }
        const int bx0 = std::clamp(floor_div8(bmin.x), 0, bd.x - 1);
        const int by0 = std::clamp(floor_div8(bmin.y), 0, bd.y - 1);
        const int bz0 = std::clamp(floor_div8(bmin.z), 0, bd.z - 1);
        const int bx1 = std::clamp(floor_div8(bmax.x), 0, bd.x - 1);
        const int by1 = std::clamp(floor_div8(bmax.y), 0, bd.y - 1);
        const int bz1 = std::clamp(floor_div8(bmax.z), 0, bd.z - 1);
        for (int bz = bz0; bz <= bz1; bz++) {
          for (int by = by0; by <= by1; by++) {
            for (int bx = bx0; bx <= bx1; bx++) {
              brick_mask[(size_t(bz) * size_t(bd.y) + size_t(by)) * size_t(bd.x) + size_t(bx)] = 1;
            }
          }
        }
      };

      for (auto lit = fg->tree().cbeginLeaf(); lit; ++lit) {
        mark_bbox(lit->getNodeBoundingBox());
      }
      if (fg->tree().hasActiveTiles()) {
        /* 仅额外标记非零 Active Tile，绝不退化成全包围盒稠密遍历 */
        auto vit = fg->tree().cbeginValueOn();
        vit.setMaxDepth(openvdb::FloatTree::ValueOnCIter::LEAF_DEPTH - 1);
        for (; vit; ++vit) {
          if (vit.isTileValue() && vit.getValue() > 1e-6f) {
            openvdb::CoordBBox tb;
            vit.getBoundingBox(tb);
            mark_bbox(tb);
          }
        }
      }
    };
    mark_grid_sparse(fg_d);
    mark_grid_sparse(fg_f);
    mark_grid_sparse(fg_t);

    Vector<int3> cand_bricks;
    cand_bricks.reserve(total_bricks / 8 + 64);
    for (int bz = 0; bz < bd.z; bz++) {
      for (int by = 0; by < bd.y; by++) {
        for (int bx = 0; bx < bd.x; bx++) {
          if (brick_mask[(size_t(bz) * size_t(bd.y) + size_t(by)) * size_t(bd.x) + size_t(bx)]) {
            cand_bricks.append(int3(bx, by, bz));
          }
        }
      }
    }

    const int cand_cnt = int(cand_bricks.size());
    src->active_brick_coords = std::move(cand_bricks);
    src->active_brick_max_dft.resize(cand_cnt, float3(0.0f));
    src->active_brick_sum_f.resize(cand_cnt, 0.0f);
    Vector<float> brick_max_vel(cand_cnt, 0.0f);

    if (smoke_only) {
      src->sparse_atlas_r16.resize(size_t(cand_cnt) * 1728u);
      if (cand_cnt > 0 &&
          (src->sparse_atlas_r16.data() == nullptr ||
           src->active_brick_max_dft.data() == nullptr || src->active_brick_sum_f.data() == nullptr))
      {
        return false;
      }
    }
    else {
      src->sparse_atlas.resize(size_t(cand_cnt) * 1728u);
      if (cand_cnt > 0 &&
          (src->sparse_atlas.data() == nullptr || src->active_brick_max_dft.data() == nullptr ||
           src->active_brick_sum_f.data() == nullptr))
      {
        return false;
      }
    }
    if (src->has_velocity) {
      src->sparse_vel.resize(size_t(cand_cnt) * 216u);
      if (cand_cnt > 0 && src->sparse_vel.data() == nullptr) {
        src->has_velocity = false;
        src->sparse_vel.clear_and_shrink();
      }
    }

    const bool same_xf_d = fg_d && (fg_d->transform() == ref_base->transform());
    const bool same_xf_f = fg_f && (fg_f->transform() == ref_base->transform());
    const bool same_xf_t = fg_t && (fg_t->transform() == ref_base->transform());
    const bool same_xf_v = vg_vel && (vg_vel->transform() == ref_base->transform());
    const bool same_xf_v3 =
        (fg_vx && fg_vy && fg_vz) &&
        (fg_vx->transform() == ref_base->transform()) &&
        (fg_vy->transform() == ref_base->transform()) &&
        (fg_vz->transform() == ref_base->transform());
    const float4x4 ref_to_f =
        (fg_f && !same_xf_f) ?
            (math::invert(BKE_volume_transform_to_blender(fg_f->transform())) * ref_idx_to_obj) :
            float4x4::identity();
    const float4x4 ref_to_t =
        (fg_t && !same_xf_t) ?
            (math::invert(BKE_volume_transform_to_blender(fg_t->transform())) * ref_idx_to_obj) :
            float4x4::identity();
    const float4x4 ref_to_v =
        (vg_vel && !same_xf_v) ?
            (math::invert(BKE_volume_transform_to_blender(vg_vel->transform())) * ref_idx_to_obj) :
            float4x4::identity();
    const float4x4 ref_to_vx =
        (fg_vx && !same_xf_v3) ?
            (math::invert(BKE_volume_transform_to_blender(fg_vx->transform())) * ref_idx_to_obj) :
            float4x4::identity();
    const float4x4 ref_to_vy =
        (fg_vy && !same_xf_v3) ?
            (math::invert(BKE_volume_transform_to_blender(fg_vy->transform())) * ref_idx_to_obj) :
            float4x4::identity();
    const float4x4 ref_to_vz =
        (fg_vz && !same_xf_v3) ?
            (math::invert(BKE_volume_transform_to_blender(fg_vz->transform())) * ref_idx_to_obj) :
            float4x4::identity();

    threading::parallel_for(IndexRange(cand_cnt), 64, [&](const IndexRange range) {
      std::optional<openvdb::FloatGrid::ConstAccessor> acc_d, acc_f, acc_t, acc_vx, acc_vy, acc_vz;
      std::optional<openvdb::Vec3SGrid::ConstAccessor> acc_v;
      if (fg_d) acc_d.emplace(fg_d->getConstAccessor());
      if (fg_f) acc_f.emplace(fg_f->getConstAccessor());
      if (fg_t) acc_t.emplace(fg_t->getConstAccessor());
      if (vg_vel) acc_v.emplace(vg_vel->getConstAccessor());
      if (fg_vx && fg_vy && fg_vz) {
        acc_vx.emplace(fg_vx->getConstAccessor());
        acc_vy.emplace(fg_vy->getConstAccessor());
        acc_vz.emplace(fg_vz->getConstAccessor());
      }

      const bool fast_d = fg_d && (stride == 1) && same_xf_d && !fg_d->tree().hasActiveTiles();
      const bool fast_f = fg_f && (stride == 1) && same_xf_f && !fg_f->tree().hasActiveTiles();
      const bool fast_t = fg_t && (stride == 1) && same_xf_t && !fg_t->tree().hasActiveTiles();
      const bool fast_v = vg_vel && (stride == 1) && same_xf_v && !vg_vel->tree().hasActiveTiles();
      const bool fast_v3 =
          (fg_vx && fg_vy && fg_vz) && (stride == 1) && same_xf_v3 &&
          !fg_vx->tree().hasActiveTiles() && !fg_vy->tree().hasActiveTiles() &&
          !fg_vz->tree().hasActiveTiles();

      for (const int ci : range) {
        const int3 bc = src->active_brick_coords[ci];
        using LeafPtr = const openvdb::FloatTree::LeafNodeType *;
        using VecLeafPtr = const openvdb::Vec3STree::LeafNodeType *;
        LeafPtr ld[27] = {}, lf[27] = {}, lt[27] = {};
        LeafPtr lvx[27] = {}, lvy[27] = {}, lvz[27] = {};
        VecLeafPtr lv[27] = {};
        if (fast_d || fast_f || fast_t || fast_v || fast_v3) {
          const int ox0 = min_c.x() + bc.x * 8;
          const int oy0 = min_c.y() + bc.y * 8;
          const int oz0 = min_c.z() + bc.z * 8;
          for (int dz = -1; dz <= 1; dz++) {
            for (int dy = -1; dy <= 1; dy++) {
              for (int dx = -1; dx <= 1; dx++) {
                const int ni = (dz + 1) * 9 + (dy + 1) * 3 + (dx + 1);
                const openvdb::Coord nc(ox0 + dx * 8, oy0 + dy * 8, oz0 + dz * 8);
                if (fast_d) ld[ni] = acc_d->probeConstLeaf(nc);
                if (fast_f) lf[ni] = acc_f->probeConstLeaf(nc);
                if (fast_t) lt[ni] = acc_t->probeConstLeaf(nc);
                if (fast_v) lv[ni] = acc_v->probeConstLeaf(nc);
                if (fast_v3) {
                  lvx[ni] = acc_vx->probeConstLeaf(nc);
                  lvy[ni] = acc_vy->probeConstLeaf(nc);
                  lvz[ni] = acc_vz->probeConstLeaf(nc);
                }
              }
            }
          }
        }

        uint16_t *dst_r16 = smoke_only ? (src->sparse_atlas_r16.data() + size_t(ci) * 1728u) : nullptr;
        VolHalf4 *dst = smoke_only ? nullptr : (src->sparse_atlas.data() + size_t(ci) * 1728u);
        VolHalf4 *dst_v = src->has_velocity ? (src->sparse_vel.data() + size_t(ci) * 216u) : nullptr;
        float md = 0.0f, mf = 0.0f, mt = 0.0f, sum_f = 0.0f;

        for (int lz = -2; lz <= 9; lz++) {
          const int gz = std::clamp(bc.z * 8 + lz, 0, dims.z - 1);
          const int cz = min_c.z() + gz * stride;
          const int nz = (stride == 1) ? ((gz >> 3) - bc.z + 1) : 1;
          for (int ly = -2; ly <= 9; ly++) {
            const int gy = std::clamp(bc.y * 8 + ly, 0, dims.y - 1);
            const int cy = min_c.y() + gy * stride;
            const int ny = (stride == 1) ? ((gy >> 3) - bc.y + 1) : 1;
            for (int lx = -2; lx <= 9; lx++) {
              const int gx = std::clamp(bc.x * 8 + lx, 0, dims.x - 1);
              const int cx = min_c.x() + gx * stride;
              const int nx = (stride == 1) ? ((gx >> 3) - bc.x + 1) : 1;
              const int ni = nz * 9 + ny * 3 + nx;
              const openvdb::Coord c(cx, cy, cz);

              float d = 0.0f;
              if (fg_d) {
                d = fast_d ? (ld[ni] ? std::max(ld[ni]->getValue(c), 0.0f) : 0.0f) :
                             std::max(acc_d->getValue(c), 0.0f);
              }
              md = std::max(md, d);

              const size_t didx = (size_t(lz + 2) * 12u + size_t(ly + 2)) * 12u + size_t(lx + 2);
              if (smoke_only) {
                dst_r16[didx] = vdb_float_to_half(d);
              }
              else {
                float f = 0.0f, t = 0.0f;
                if (fg_f) {
                  if (fast_f) {
                    f = lf[ni] ? std::max(lf[ni]->getValue(c), 0.0f) : 0.0f;
                  }
                  else {
                    const openvdb::Coord cf = same_xf_f ? c : [&]() {
                      const float3 oc = math::transform_point(ref_to_f, float3(cx, cy, cz));
                      return openvdb::Coord(int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z)));
                    }();
                    f = std::max(acc_f->getValue(cf), 0.0f);
                  }
                }
                if (fg_t) {
                  if (fast_t) {
                    t = lt[ni] ? std::max(lt[ni]->getValue(c), 0.0f) : 0.0f;
                  }
                  else {
                    const openvdb::Coord ct = same_xf_t ? c : [&]() {
                      const float3 oc = math::transform_point(ref_to_t, float3(cx, cy, cz));
                      return openvdb::Coord(int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z)));
                    }();
                    t = std::max(acc_t->getValue(ct), 0.0f);
                  }
                }
                mf = std::max(mf, f);
                mt = std::max(mt, t);
                if (lx >= 0 && lx < 8 && ly >= 0 && ly < 8 && lz >= 0 && lz < 8) {
                  sum_f += f;
                }
                dst[didx] = VolHalf4{
                    vdb_float_to_half(d), vdb_float_to_half(f), vdb_float_to_half(t), 0u};
              }
            }
          }
        }
        src->active_brick_max_dft[ci] = float3(md, mf, mt);
        src->active_brick_sum_f[ci] = sum_f;

        /* 半分辨率 6³ 速度场采样 (中心对应 lz,ly,lx = -1, 1, 3, 5, 7, 9)，查询数降为 1/8 */
        if (dst_v != nullptr && (md > 1e-6f || mf > 1e-6f || mt > 1e-6f)) {
          float mvel = 0.0f;
          for (int vz = 0; vz < 6; vz++) {
            const int lz = vz * 2 - 1;
            const int gz = std::clamp(bc.z * 8 + lz, 0, dims.z - 1);
            const int cz = min_c.z() + gz * stride;
            const int nz = (stride == 1) ? ((gz >> 3) - bc.z + 1) : 1;
            for (int vy = 0; vy < 6; vy++) {
              const int ly = vy * 2 - 1;
              const int gy = std::clamp(bc.y * 8 + ly, 0, dims.y - 1);
              const int cy = min_c.y() + gy * stride;
              const int ny = (stride == 1) ? ((gy >> 3) - bc.y + 1) : 1;
              for (int vx = 0; vx < 6; vx++) {
                const int lx = vx * 2 - 1;
                const int gx = std::clamp(bc.x * 8 + lx, 0, dims.x - 1);
                const int cx = min_c.x() + gx * stride;
                const int nx = (stride == 1) ? ((gx >> 3) - bc.x + 1) : 1;
                const int ni = nz * 9 + ny * 3 + nx;
                const openvdb::Coord c(cx, cy, cz);

                float3 vel(0.0f);
                if (acc_v) {
                  if (fast_v) {
                    if (lv[ni]) {
                      const openvdb::Vec3f v = lv[ni]->getValue(c);
                      vel = float3(v.x(), v.y(), v.z());
                    }
                  }
                  else {
                    const openvdb::Coord cv = same_xf_v ? c : [&]() {
                      const float3 oc = math::transform_point(ref_to_v, float3(cx, cy, cz));
                      return openvdb::Coord(int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z)));
                    }();
                    const openvdb::Vec3f v = acc_v->getValue(cv);
                    vel = float3(v.x(), v.y(), v.z());
                  }
                }
                else if (acc_vx && acc_vy && acc_vz) {
                  if (fast_v3) {
                    vel = float3(lvx[ni] ? lvx[ni]->getValue(c) : 0.0f,
                                 lvy[ni] ? lvy[ni]->getValue(c) : 0.0f,
                                 lvz[ni] ? lvz[ni]->getValue(c) : 0.0f);
                  }
                  else {
                    auto sample_v = [&](auto &acc, const float4x4 &m) {
                      const float3 oc = math::transform_point(m, float3(cx, cy, cz));
                      return acc.getValue(openvdb::Coord(
                          int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z))));
                    };
                    vel = float3(sample_v(*acc_vx, ref_to_vx),
                                 sample_v(*acc_vy, ref_to_vy),
                                 sample_v(*acc_vz, ref_to_vz));
                  }
                }
                mvel = std::max(mvel, std::max(std::fabs(vel.x), std::max(std::fabs(vel.y), std::fabs(vel.z))));
                const size_t vidx = (size_t(vz) * 6u + size_t(vy)) * 6u + size_t(vx);
                dst_v[vidx] = VolHalf4{
                    vdb_float_to_half(vel.x), vdb_float_to_half(vel.y), vdb_float_to_half(vel.z), 0u};
              }
            }
          }
          brick_max_vel[ci] = mvel;
        }
      }
    });

    /* 与材质参数彻底解耦：只剔除绝对全 0 的空砖块，保证调 Density/Color 时 bid 永久不变 */
    int write_idx = 0;
    float max_t = 0.0f;
    float max_vel = 0.0f;
    float3 tmin_g(1e30f), tmax_g(-1e30f);
    for (int ci = 0; ci < cand_cnt; ci++) {
      const float3 dft = src->active_brick_max_dft[ci];
      if (dft.x <= 1e-6f && dft.y <= 1e-6f && dft.z <= 1e-6f) {
        continue;
      }
      max_t = std::max(max_t, dft.z);
      max_vel = std::max(max_vel, brick_max_vel[ci]);
      const int3 bc = src->active_brick_coords[ci];
      tmin_g = math::min(tmin_g, float3(float(bc.x * 8), float(bc.y * 8), float(bc.z * 8)));
      tmax_g = math::max(tmax_g, float3(float(bc.x * 8 + 8), float(bc.y * 8 + 8), float(bc.z * 8 + 8)));
      if (write_idx != ci) {
        src->active_brick_coords[write_idx] = bc;
        src->active_brick_max_dft[write_idx] = dft;
        src->active_brick_sum_f[write_idx] = src->active_brick_sum_f[ci];
        if (smoke_only) {
          std::copy_n(src->sparse_atlas_r16.data() + size_t(ci) * 1728u,
                      1728u,
                      src->sparse_atlas_r16.data() + size_t(write_idx) * 1728u);
        }
        else {
          std::copy_n(src->sparse_atlas.data() + size_t(ci) * 1728u,
                      1728u,
                      src->sparse_atlas.data() + size_t(write_idx) * 1728u);
        }
        if (src->has_velocity) {
          std::copy_n(src->sparse_vel.data() + size_t(ci) * 216u,
                      216u,
                      src->sparse_vel.data() + size_t(write_idx) * 216u);
        }
      }
      write_idx++;
    }
    src->active_brick_coords.resize(write_idx);
    src->active_brick_max_dft.resize(write_idx);
    src->active_brick_sum_f.resize(write_idx);
    if (smoke_only) {
      src->sparse_atlas_r16.resize(size_t(write_idx) * 1728u);
    }
    else {
      src->sparse_atlas.resize(size_t(write_idx) * 1728u);
    }
    if (src->has_velocity) {
      if (max_vel <= 1e-6f) {
        src->has_velocity = false;
        src->sparse_vel.clear_and_shrink();
      }
      else {
        src->sparse_vel.resize(size_t(write_idx) * 216u);
      }
    }
    src->max_t = max_t;
    src->max_vel = max_vel;
    src->tight_min_g = (write_idx > 0) ? tmin_g : float3(0.0f);
    src->tight_max_g = (write_idx > 0) ? tmax_g : float3(dims);

    float4x4 grid_to_idx = float4x4::identity();
    grid_to_idx[0][0] = float(stride);
    grid_to_idx[1][1] = float(stride);
    grid_to_idx[2][2] = float(stride);
    grid_to_idx[3][0] = float(min_c.x()) - 0.5f * float(stride);
    grid_to_idx[3][1] = float(min_c.y()) - 0.5f * float(stride);
    grid_to_idx[3][2] = float(min_c.z()) - 0.5f * float(stride);
    src->grid_to_obj = ref_idx_to_obj * grid_to_idx;

    vdb_source_cache_.add_overwrite(vol_cache_key, src);
    cached_entry = std::move(src);
  }

  cached_entry->last_sync_id = sync_counter_;

  out_cpu.dims = cached_entry->dims;
  out_cpu.brick_dims = cached_entry->brick_dims;
  out_cpu.voxel_size = cached_entry->voxel_size;
  out_cpu.has_velocity = cached_entry->has_velocity;
  out_cpu.is_sparse_packed = true;
  out_cpu.cached_src = cached_entry;

  const float4x4 grid_to_world = object_to_world * cached_entry->grid_to_obj;
  out_cpu.world_to_grid = math::invert(grid_to_world);
  out_cpu.grid_to_prev_world = prev_object_to_world * cached_entry->grid_to_obj;

  out_rec = {};
  out_rec.world_to_grid = out_cpu.world_to_grid;
  out_rec.grid_to_prev_world = out_cpu.grid_to_prev_world;
  out_rec.grid_dims_vox = float4(float(cached_entry->dims.x),
                                 float(cached_entry->dims.y),
                                 float(cached_entry->dims.z),
                                 cached_entry->voxel_size);
  const float g1 = std::clamp(shader_meta.anisotropy, -0.85f, 0.85f);
  out_rec.scatter_g1 = float4(shader_meta.scatter_rgb, g1);
  out_rec.absorb_g2 = float4(shader_meta.absorb_rgb, g1);
  out_rec.emission_bb = float4(shader_meta.emission_rgb, shader_meta.blackbody_intensity);
  const float temp_scale = (cached_entry->max_t > 10.0f) ?
                               1.0f :
                               std::max(shader_meta.temperature_kelvin * 2.8f, 2800.0f);
  out_rec.bb_tint_temp = float4(shader_meta.blackbody_tint, temp_scale);
  const float vel_scale = (cached_entry->has_velocity && cached_entry->max_vel > 1e-6f) ?
                              (cached_entry->max_vel / (24.0f * cached_entry->voxel_size)) :
                              0.0f;
  out_rec.phase_soot = float4(0.0f, 0.35f, 0.0f, vel_scale);
  return true;
#endif
}

namespace {

static uint proc_hash3(int x, int y, int z)
{
  uint h = uint(x) * 374761393u + uint(y) * 668265263u + uint(z) * 2147483647u;
  h = (h ^ (h >> 13u)) * 1274126177u;
  return h ^ (h >> 16u);
}

static float proc_grad3(uint h, float x, float y, float z)
{
  const uint g = h & 15u;
  const float u = (g < 8u) ? x : y;
  const float v = (g < 4u) ? y : ((g == 12u || g == 14u) ? x : z);
  return (((g & 1u) == 0u) ? u : -u) + (((g & 2u) == 0u) ? v : -v);
}

static float proc_fade(float t)
{
  return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

static float proc_perlin3(float3 p)
{
  const int ix = int(floorf(p.x));
  const int iy = int(floorf(p.y));
  const int iz = int(floorf(p.z));
  const float fx = p.x - float(ix);
  const float fy = p.y - float(iy);
  const float fz = p.z - float(iz);
  const float u = proc_fade(fx);
  const float v = proc_fade(fy);
  const float w = proc_fade(fz);

  auto lerp = [](float a, float b, float t) { return a + t * (b - a); };
  const float n000 = proc_grad3(proc_hash3(ix, iy, iz), fx, fy, fz);
  const float n100 = proc_grad3(proc_hash3(ix + 1, iy, iz), fx - 1.0f, fy, fz);
  const float n010 = proc_grad3(proc_hash3(ix, iy + 1, iz), fx, fy - 1.0f, fz);
  const float n110 = proc_grad3(proc_hash3(ix + 1, iy + 1, iz), fx - 1.0f, fy - 1.0f, fz);
  const float n001 = proc_grad3(proc_hash3(ix, iy, iz + 1), fx, fy, fz - 1.0f);
  const float n101 = proc_grad3(proc_hash3(ix + 1, iy, iz + 1), fx - 1.0f, fy, fz - 1.0f);
  const float n011 = proc_grad3(proc_hash3(ix, iy + 1, iz + 1), fx, fy - 1.0f, fz - 1.0f);
  const float n111 = proc_grad3(proc_hash3(ix + 1, iy + 1, iz + 1), fx - 1.0f, fy - 1.0f, fz - 1.0f);

  return lerp(lerp(lerp(n000, n100, u), lerp(n010, n110, u), v),
              lerp(lerp(n001, n101, u), lerp(n011, n111, u), v),
              w);
}

static float proc_fbm3(float3 p, float scale, float detail, float roughness, float lacunarity, bool norm)
{
  float3 q = p * scale;
  const int oct = std::clamp(int(detail) + 1, 1, 6);
  float sum = 0.0f, amp = 1.0f, max_amp = 0.0f;
  for (int i = 0; i < oct; i++) {
    sum += amp * proc_perlin3(q);
    max_amp += amp;
    q *= lacunarity;
    amp *= std::clamp(roughness, 0.0f, 1.0f);
  }
  if (norm && max_amp > 1e-6f) {
    return std::clamp(0.5f + 0.5f * (sum / max_amp), 0.0f, 1.0f);
  }
  return sum;
}

static const bNode *proc_unwrap(const bNode *node, int hops = 12)
{
  while (node != nullptr && hops-- > 0 && STREQ(node->idname, "NodeReroute")) {
    const bNodeSocket *s = node->inputs.is_empty() ? nullptr : node->inputs.first();
    node = (s && s->link) ? s->link->fromnode : nullptr;
  }
  return node;
}

static const bNodeSocket *proc_find_in(const bNode &n, const char *name, int type)
{
  for (const bNodeSocket &s : n.inputs) {
    if (s.type == type && STREQ(s.name, name)) {
      return &s;
    }
  }
  return bke::node_find_socket(n, SOCK_IN, UString(name));
}

static bool proc_has_field(const bNode *node, int depth = 0)
{
  node = proc_unwrap(node);
  if (node == nullptr || depth > 8) {
    return false;
  }
  if (STREQ(node->idname, "ShaderNodeTexNoise") || STREQ(node->idname, "ShaderNodeTexGradient") ||
      STREQ(node->idname, "ShaderNodeTexWave") || STREQ(node->idname, "ShaderNodeTexVoronoi"))
  {
    return true;
  }
  for (const bNodeSocket &s : node->inputs) {
    if (s.link && proc_has_field(s.link->fromnode, depth + 1)) {
      return true;
    }
  }
  return false;
}

static float3 proc_eval_vec(const bNode *node, float3 p_gen, float3 p_obj, int depth = 0)
{
  node = proc_unwrap(node);
  if (node == nullptr || depth > 8) {
    return p_gen;
  }
  if (STREQ(node->idname, "ShaderNodeMapping")) {
    const bNodeSocket *vs = proc_find_in(*node, "Vector", SOCK_VECTOR);
    float3 v = (vs && vs->link) ? proc_eval_vec(vs->link->fromnode, p_gen, p_obj, depth + 1) : p_gen;
    auto read_v = [&](const char *nm, float3 fb) {
      const bNodeSocket *s = proc_find_in(*node, nm, SOCK_VECTOR);
      if (s && s->link == nullptr && s->default_value) {
        const float *d = static_cast<const bNodeSocketValueVector *>(s->default_value)->value;
        return float3(d[0], d[1], d[2]);
      }
      return fb;
    };
    const float3 loc = read_v("Location", float3(0.0f));
    const float3 scl = read_v("Scale", float3(1.0f));
    return v * scl + loc;
  }
  return p_gen;
}

static float proc_eval_socket_at(
    const bNode &node, const char *name, float fallback, float3 p_gen, float3 p_obj, int depth = 0)
{
  const bNodeSocket *sock = proc_find_in(node, name, SOCK_FLOAT);
  if (sock == nullptr) {
    return fallback;
  }
  if (sock->link == nullptr) {
    return (sock->type == SOCK_FLOAT && sock->default_value) ?
               static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value :
               fallback;
  }
  const bNode *src = proc_unwrap(sock->link->fromnode);
  if (src == nullptr || depth > 8) {
    return fallback;
  }
  if (STREQ(src->idname, "ShaderNodeValue")) {
    for (const bNodeSocket &o : src->outputs) {
      if (o.type == SOCK_FLOAT && o.default_value) {
        return static_cast<const bNodeSocketValueFloat *>(o.default_value)->value;
      }
    }
  }
  if (STREQ(src->idname, "ShaderNodeTexNoise")) {
    const bNodeSocket *vs = proc_find_in(*src, "Vector", SOCK_VECTOR);
    float3 coord = p_gen;
    if (vs && vs->link) {
      const bNode *vn = proc_unwrap(vs->link->fromnode);
      if (vn && STREQ(vn->idname, "ShaderNodeTexCoord")) {
        const char *onm = vs->link->fromsock ? vs->link->fromsock->name : "";
        coord = STREQ(onm, "Object") ? p_obj : p_gen;
      }
      else {
        coord = proc_eval_vec(vn, p_gen, p_obj, depth + 1);
      }
    }
    const float scl = proc_eval_socket_at(*src, "Scale", 5.0f, p_gen, p_obj, depth + 1);
    const float det = proc_eval_socket_at(*src, "Detail", 2.0f, p_gen, p_obj, depth + 1);
    const float rgh = proc_eval_socket_at(*src, "Roughness", 0.5f, p_gen, p_obj, depth + 1);
    const float lac = proc_eval_socket_at(*src, "Lacunarity", 2.0f, p_gen, p_obj, depth + 1);
    bool norm = true;
    if (const bNodeSocket *ns = proc_find_in(*src, "Normalize", SOCK_BOOLEAN)) {
      if (ns->default_value) {
        norm = static_cast<const bNodeSocketValueBoolean *>(ns->default_value)->value != 0;
      }
    }
    return proc_fbm3(coord, scl, det, rgh, lac, norm);
  }
  if (STREQ(src->idname, "ShaderNodeTexGradient")) {
    const float3 d = p_gen * 2.0f - float3(1.0f);
    return std::clamp(1.0f - math::length(d), 0.0f, 1.0f);
  }
  if (STREQ(src->idname, "ShaderNodeValToRGB") && src->storage != nullptr) {
    const float fac = std::clamp(
        proc_eval_socket_at(*src, "Fac", 0.5f, p_gen, p_obj, depth + 1), 0.0f, 1.0f);
    const ColorBand *coba = static_cast<const ColorBand *>(src->storage);
    if (coba->tot <= 0) {
      return fac;
    }
    if (fac <= coba->data[0].pos) {
      const CBData &c = coba->data[0];
      return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
    }
    for (int i = 1; i < coba->tot; i++) {
      if (fac <= coba->data[i].pos) {
        const CBData &a = coba->data[i - 1];
        const CBData &b = coba->data[i];
        const float t = (fac - a.pos) / std::max(b.pos - a.pos, 1e-6f);
        const float la = 0.2126f * a.r + 0.7152f * a.g + 0.0722f * a.b;
        const float lb = 0.2126f * b.r + 0.7152f * b.g + 0.0722f * b.b;
        return la + t * (lb - la);
      }
    }
    const CBData &last = coba->data[coba->tot - 1];
    return 0.2126f * last.r + 0.7152f * last.g + 0.0722f * last.b;
  }
  if (STREQ(src->idname, "ShaderNodeMapRange")) {
    const float v = proc_eval_socket_at(*src, "Value", 0.5f, p_gen, p_obj, depth + 1);
    const float f0 = proc_eval_socket_at(*src, "From Min", 0.0f, p_gen, p_obj, depth + 1);
    const float f1 = proc_eval_socket_at(*src, "From Max", 1.0f, p_gen, p_obj, depth + 1);
    const float t0 = proc_eval_socket_at(*src, "To Min", 0.0f, p_gen, p_obj, depth + 1);
    const float t1 = proc_eval_socket_at(*src, "To Max", 1.0f, p_gen, p_obj, depth + 1);
    const float u = std::clamp((v - f0) / ((fabsf(f1 - f0) > 1e-6f) ? (f1 - f0) : 1.0f), 0.0f, 1.0f);
    return t0 + u * (t1 - t0);
  }
  if (STREQ(src->idname, "ShaderNodeClamp")) {
    const float v = proc_eval_socket_at(*src, "Value", 0.5f, p_gen, p_obj, depth + 1);
    const float mn = proc_eval_socket_at(*src, "Min", 0.0f, p_gen, p_obj, depth + 1);
    const float mx = proc_eval_socket_at(*src, "Max", 1.0f, p_gen, p_obj, depth + 1);
    return std::clamp(v, std::min(mn, mx), std::max(mn, mx));
  }
  if (STREQ(src->idname, "ShaderNodeMath")) {
    float vals[2] = {0.5f, 0.5f};
    int vi = 0;
    for (const bNodeSocket &s : src->inputs) {
      if (s.type == SOCK_FLOAT && STREQ(s.name, "Value") && vi < 2) {
        if (s.link) {
          /* 直接复用自身求值 */
          const bNode *sn = proc_unwrap(s.link->fromnode);
          if (sn && STREQ(sn->idname, "ShaderNodeValue")) {
            for (const bNodeSocket &o : sn->outputs) {
              if (o.type == SOCK_FLOAT && o.default_value) {
                vals[vi] = static_cast<const bNodeSocketValueFloat *>(o.default_value)->value;
              }
            }
          }
          else if (vi == 0) {
            vals[0] = proc_eval_socket_at(*src, "Value", 0.5f, p_gen, p_obj, depth + 1);
          }
        }
        else if (s.default_value) {
          vals[vi] = static_cast<const bNodeSocketValueFloat *>(s.default_value)->value;
        }
        vi++;
      }
    }
    switch (src->custom1) {
      case NODE_MATH_ADD:
        return vals[0] + vals[1];
      case NODE_MATH_SUBTRACT:
        return vals[0] - vals[1];
      case NODE_MATH_MULTIPLY:
        return vals[0] * vals[1];
      case NODE_MATH_DIVIDE:
        return (fabsf(vals[1]) > 1e-6f) ? (vals[0] / vals[1]) : 0.0f;
      case NODE_MATH_POWER:
        return powf(std::max(vals[0], 0.0f), vals[1]);
      case NODE_MATH_MINIMUM:
        return std::min(vals[0], vals[1]);
      case NODE_MATH_MAXIMUM:
        return std::max(vals[0], vals[1]);
      default:
        return vals[0];
    }
  }
  return fallback;
}

}  // namespace

bool PTVolumeSubsystem::extract_procedural_volume_grid(const bNode *volume_node,
                                                       const float3 &local_min,
                                                       const float3 &local_max,
                                                       const float4x4 &object_to_world,
                                                       const float4x4 &prev_object_to_world,
                                                       const VolumeShaderMeta &shader_meta,
                                                       RawVoxelGridCPU &out_cpu,
                                                       VolumeGridRecord &out_rec)
{
  const bNode *vn = proc_unwrap(volume_node);
  if (vn == nullptr || !proc_has_field(vn)) {
    return false;
  }
  const float3 span = math::max(local_max - local_min, float3(1e-3f));
  const float max_s = math::max(span.x, math::max(span.y, span.z));
  const int3 dims(std::clamp(int(std::round(64.0f * span.x / max_s)), 16, 64),
                  std::clamp(int(std::round(64.0f * span.y / max_s)), 16, 64),
                  std::clamp(int(std::round(64.0f * span.z / max_s)), 16, 64));
  const size_t total = size_t(dims.x) * size_t(dims.y) * size_t(dims.z);
  out_cpu.dims = dims;
  out_cpu.density.resize(total, 0.0f);
  out_cpu.flame.resize(total, 0.0f);
  out_cpu.temperature.resize(total, 0.0f);
  out_cpu.soot.resize(total, 0.0f);
  out_cpu.voxel_size = max_s / 64.0f;

  const bool is_principled = STREQ(vn->idname, "ShaderNodeVolumePrincipled");
  const char *dens_name = "Density";
  const bNodeSocket *ds = proc_find_in(*vn, dens_name, SOCK_FLOAT);
  const bool dens_linked = (ds && ds->link != nullptr);
  const bNodeSocket *es = is_principled ? proc_find_in(*vn, "Emission Strength", SOCK_FLOAT) : nullptr;
  const bool em_linked = (es && es->link != nullptr);
  const bool has_unlinked_dens =
      (math::reduce_max(shader_meta.scatter_rgb + shader_meta.absorb_rgb) > 1e-6f);

  for (int z = 0; z < dims.z; z++) {
    for (int y = 0; y < dims.y; y++) {
      for (int x = 0; x < dims.x; x++) {
        const float3 p_gen((float(x) + 0.5f) / float(dims.x),
                           (float(y) + 0.5f) / float(dims.y),
                           (float(z) + 0.5f) / float(dims.z));
        const float3 p_obj = local_min + p_gen * span;
        const size_t idx = (size_t(z) * size_t(dims.y) + size_t(y)) * size_t(dims.x) + size_t(x);
        if (dens_linked) {
          const float d = std::max(proc_eval_socket_at(*vn, dens_name, 1.0f, p_gen, p_obj), 0.0f);
          /* 增强默认未加 ColorRamp 时的噪波层次对比度，让 0.5 左右的 fBM 立刻呈现烟云空隙 */
          out_cpu.density[idx] = std::max((d - 0.38f) * 4.0f, 0.0f);
        }
        else {
          /* 未连接 Density 时常数倍率已计入 shader_meta.scatter_rgb / absorb_rgb，避免二次相乘 */
          out_cpu.density[idx] = has_unlinked_dens ? 1.0f : 0.0f;
        }
        if (em_linked) {
          const float fl = std::max(
              proc_eval_socket_at(*vn, "Emission Strength", 0.0f, p_gen, p_obj), 0.0f);
          out_cpu.flame[idx] = fl;
          out_cpu.temperature[idx] = fl;
        }
      }
    }
  }

  float4x4 grid_to_local = float4x4::identity();
  grid_to_local[0][0] = span.x / float(dims.x);
  grid_to_local[1][1] = span.y / float(dims.y);
  grid_to_local[2][2] = span.z / float(dims.z);
  grid_to_local[3][0] = local_min.x;
  grid_to_local[3][1] = local_min.y;
  grid_to_local[3][2] = local_min.z;

  const float4x4 grid_to_world = object_to_world * grid_to_local;
  out_cpu.world_to_grid = math::invert(grid_to_world);
  out_cpu.grid_to_prev_world = prev_object_to_world * grid_to_local;

  out_rec = {};
  out_rec.world_to_grid = out_cpu.world_to_grid;
  out_rec.grid_to_prev_world = out_cpu.grid_to_prev_world;
  out_rec.grid_dims_vox = float4(float(dims.x), float(dims.y), float(dims.z), out_cpu.voxel_size);
  const float g1 = std::clamp(shader_meta.anisotropy, -0.85f, 0.85f);
  out_rec.scatter_g1 = float4(shader_meta.scatter_rgb, g1);
  out_rec.absorb_g2 = float4(shader_meta.absorb_rgb, g1);
  out_rec.emission_bb = float4(shader_meta.emission_rgb, shader_meta.blackbody_intensity);
  out_rec.bb_tint_temp = float4(
      shader_meta.blackbody_tint, std::max(shader_meta.temperature_kelvin * 2.8f, 2800.0f));
  out_rec.phase_soot = float4(0.0f, 0.35f, 0.0f, 0.0f);
  if (em_linked) {
    out_rec.link_pad.z = PT_VDB_FLAG_EMIT_USE_FLAME;
  }
  return true;
}

namespace {

static uint64_t vol_hash_bytes(uint64_t h, const void *p, size_t n)
{
  const uint8_t *b = static_cast<const uint8_t *>(p);
  for (size_t i = 0; i < n; i++) {
    h ^= uint64_t(b[i]);
    h *= 1099511628211ULL;
  }
  return h;
}

static bool mesh_is_axis_aligned_box(Span<float3> positions,
                                     Span<int3> corner_tris,
                                     const float3 &lmin,
                                     const float3 &lmax)
{
  if (positions.size() != 8 || corner_tris.size() != 12) {
    return false;
  }
  const float3 span = lmax - lmin;
  const float max_span = math::max(span.x, math::max(span.y, span.z));
  if (max_span <= 1e-6f) {
    return false;
  }
  const float eps = 1e-4f * max_span;
  uint32_t corner_mask = 0u;
  for (const float3 &p : positions) {
    uint32_t bit = 0u;
    if (fabsf(p.x - lmin.x) <= eps) {
      bit |= 0u;
    }
    else if (fabsf(p.x - lmax.x) <= eps) {
      bit |= 1u;
    }
    else {
      return false;
    }
    if (fabsf(p.y - lmin.y) <= eps) {
      bit |= 0u;
    }
    else if (fabsf(p.y - lmax.y) <= eps) {
      bit |= 2u;
    }
    else {
      return false;
    }
    if (fabsf(p.z - lmin.z) <= eps) {
      bit |= 0u;
    }
    else if (fabsf(p.z - lmax.z) <= eps) {
      bit |= 4u;
    }
    else {
      return false;
    }
    corner_mask |= (1u << bit);
  }
  return corner_mask == 0xFFu;
}

static uint64_t proc_hash_node(const bNode *node, uint64_t h, int depth = 0)
{
  node = proc_unwrap(node);
  if (node == nullptr || depth > 8) {
    const uint8_t tag = 0xEEu;
    return vol_hash_bytes(h, &tag, 1);
  }
  h = vol_hash_bytes(h, node->idname, std::strlen(node->idname));
  h = vol_hash_bytes(h, &node->custom1, sizeof(node->custom1));
  if (STREQ(node->idname, "ShaderNodeValToRGB") && node->storage != nullptr) {
    const ColorBand *coba = static_cast<const ColorBand *>(node->storage);
    h = vol_hash_bytes(h, &coba->tot, sizeof(coba->tot));
    const int n = std::clamp(int(coba->tot), 0, int(ARRAY_SIZE(coba->data)));
    for (int i = 0; i < n; i++) {
      h = vol_hash_bytes(h, &coba->data[i].pos, sizeof(float));
      h = vol_hash_bytes(h, &coba->data[i].r, sizeof(float) * 4);
    }
  }
  for (const bNodeSocket &s : node->inputs) {
    h = vol_hash_bytes(h, s.name, std::strlen(s.name));
    if (s.link != nullptr) {
      const uint8_t linked_tag = 1u;
      h = vol_hash_bytes(h, &linked_tag, 1);
      if (s.link->fromsock != nullptr) {
        h = vol_hash_bytes(h, s.link->fromsock->name, std::strlen(s.link->fromsock->name));
      }
      h = proc_hash_node(s.link->fromnode, h, depth + 1);
    }
    else if (s.default_value != nullptr) {
      const uint8_t linked_tag = 0u;
      h = vol_hash_bytes(h, &linked_tag, 1);
      if (s.type == SOCK_FLOAT) {
        const float v = static_cast<const bNodeSocketValueFloat *>(s.default_value)->value;
        h = vol_hash_bytes(h, &v, sizeof(v));
      }
      else if (s.type == SOCK_VECTOR) {
        const float *v = static_cast<const bNodeSocketValueVector *>(s.default_value)->value;
        h = vol_hash_bytes(h, v, sizeof(float) * 3);
      }
      else if (s.type == SOCK_BOOLEAN) {
        const uint8_t v = static_cast<const bNodeSocketValueBoolean *>(s.default_value)->value;
        h = vol_hash_bytes(h, &v, sizeof(v));
      }
      else if (s.type == SOCK_RGBA) {
        const float *v = static_cast<const bNodeSocketValueRGBA *>(s.default_value)->value;
        h = vol_hash_bytes(h, v, sizeof(float) * 4);
      }
    }
  }
  return h;
}

#ifdef WITH_OPENVDB
class MeshToVdbAdapter {
 private:
  Span<float3> positions_;
  Span<int> corner_verts_;
  Span<int3> corner_tris_;
  float inv_voxel_size_;

 public:
  MeshToVdbAdapter(Span<float3> positions,
                   Span<int> corner_verts,
                   Span<int3> corner_tris,
                   float inv_voxel_size)
      : positions_(positions),
        corner_verts_(corner_verts),
        corner_tris_(corner_tris),
        inv_voxel_size_(inv_voxel_size)
  {
  }
  size_t polygonCount() const
  {
    return size_t(corner_tris_.size());
  }
  size_t pointCount() const
  {
    return size_t(positions_.size());
  }
  size_t vertexCount(size_t /*polygon_index*/) const
  {
    return 3;
  }
  void getIndexSpacePoint(size_t polygon_index, size_t vertex_index, openvdb::Vec3d &pos) const
  {
    const int3 &tri = corner_tris_[polygon_index];
    const float3 p = positions_[corner_verts_[tri[vertex_index]]] * inv_voxel_size_;
    pos = openvdb::Vec3d(double(p.x), double(p.y), double(p.z));
  }
};
#endif

}  // namespace

bool PTVolumeSubsystem::extract_mesh_volume_grid(const Object *ob,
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
                                                 VolumeGridRecord &out_rec)
{
  const bNode *vn = proc_unwrap(volume_node);
  if (vn == nullptr || positions.is_empty() || corner_tris.is_empty()) {
    return false;
  }
  const bool has_proc = proc_has_field(vn);
#ifndef WITH_OPENVDB
  UNUSED_VARS(ob, geometry_dirty, corner_verts);
  if (has_proc) {
    return extract_procedural_volume_grid(
        vn, local_min, local_max, object_to_world, prev_object_to_world, shader_meta, out_cpu, out_rec);
  }
  return false;
#else
  if (!has_proc && mesh_is_axis_aligned_box(positions, corner_tris, local_min, local_max)) {
    return false;
  }

  const bool is_principled = STREQ(vn->idname, "ShaderNodeVolumePrincipled");
  const bNodeSocket *ds = has_proc ? proc_find_in(*vn, "Density", SOCK_FLOAT) : nullptr;
  const bool dens_linked = (ds != nullptr && ds->link != nullptr);
  const bNodeSocket *es = (has_proc && is_principled) ?
                              proc_find_in(*vn, "Emission Strength", SOCK_FLOAT) :
                              nullptr;
  const bool em_linked = (es != nullptr && es->link != nullptr);
  const bool has_unlinked_dens =
      (math::reduce_max(shader_meta.scatter_rgb + shader_meta.absorb_rgb) > 1e-6f);

  uint64_t proc_hash = 14695981039346656037ULL;
  if (has_proc) {
    const uint8_t flags = (dens_linked ? 1u : 0u) | (em_linked ? 2u : 0u) |
                          (has_unlinked_dens ? 4u : 0u);
    proc_hash = vol_hash_bytes(proc_hash, &flags, sizeof(flags));
    if (dens_linked) {
      proc_hash = proc_hash_node(ds->link->fromnode, proc_hash, 0);
    }
    if (em_linked) {
      proc_hash = proc_hash_node(es->link->fromnode, proc_hash, 0);
    }
  }

  const uint64_t mesh_cache_key =
      (uint64_t(1) << 63) |
      ((ob != nullptr && ob->id.session_uid != 0u) ?
           uint64_t(ob->id.session_uid) :
           uint64_t(reinterpret_cast<uintptr_t>(ob)));
  std::shared_ptr<CachedVdbSource> cached_entry =
      vdb_source_cache_.lookup_default(mesh_cache_key, nullptr);

  const bool cache_hit =
      !geometry_dirty &&
      (cached_entry != nullptr) && cached_entry->is_mesh_volume &&
      (cached_entry->mesh_pos_ptr == positions.data()) &&
      (cached_entry->mesh_tris_ptr == corner_tris.data()) &&
      (cached_entry->mesh_vert_count == size_t(positions.size())) &&
      (cached_entry->mesh_tri_count == size_t(corner_tris.size())) &&
      (cached_entry->mesh_lmin == local_min) && (cached_entry->mesh_lmax == local_max) &&
      (cached_entry->proc_hash == proc_hash);

  if (!cache_hit) {
    cached_entry.reset();
    vdb_source_cache_.remove(mesh_cache_key);

    const float3 span = math::max(local_max - local_min, float3(1e-4f));
    const float max_span = math::max(span.x, math::max(span.y, span.z));
    const float target_res = has_proc ? 64.0f : 112.0f;
    const float voxel_size = std::max(max_span / target_res, 1e-4f);

    MeshToVdbAdapter adapter(positions, corner_verts, corner_tris, 1.0f / voxel_size);
    openvdb::math::Transform::Ptr xform =
        openvdb::math::Transform::createLinearTransform(voxel_size);
    openvdb::FloatGrid::Ptr fg_d = openvdb::tools::meshToVolume<openvdb::FloatGrid>(
        adapter, *xform, 1.0f, 1.5f);
    if (!fg_d) {
      return false;
    }
    openvdb::tools::sdfToFogVolume(*fg_d);

    openvdb::CoordBBox coordbbox;
    fg_d->tree().evalActiveVoxelBoundingBox(coordbbox);
    if (coordbbox.empty()) {
      return false;
    }

    auto floor_div8 = [](int v) { return (v >= 0) ? (v >> 3) : -(((-v) + 7) >> 3); };
    const openvdb::Coord raw_min = coordbbox.min();
    const openvdb::Coord max_c = coordbbox.max();
    const openvdb::Coord min_c(floor_div8(raw_min.x()) * 8,
                               floor_div8(raw_min.y()) * 8,
                               floor_div8(raw_min.z()) * 8);
    const int3 dims(std::max(1, max_c.x() - min_c.x() + 1),
                    std::max(1, max_c.y() - min_c.y() + 1),
                    std::max(1, max_c.z() - min_c.z() + 1));
    const int3 bd((dims.x + 7) / 8, (dims.y + 7) / 8, (dims.z + 7) / 8);

    const size_t total_bricks = size_t(bd.x) * size_t(bd.y) * size_t(bd.z);
    Vector<uint8_t> brick_mask(total_bricks, 0);
    auto mark_bbox = [&](const openvdb::CoordBBox &lbb) {
      const int bx0 = std::clamp(floor_div8(lbb.min().x() - min_c.x() - 2), 0, bd.x - 1);
      const int by0 = std::clamp(floor_div8(lbb.min().y() - min_c.y() - 2), 0, bd.y - 1);
      const int bz0 = std::clamp(floor_div8(lbb.min().z() - min_c.z() - 2), 0, bd.z - 1);
      const int bx1 = std::clamp(floor_div8(lbb.max().x() - min_c.x() + 2), 0, bd.x - 1);
      const int by1 = std::clamp(floor_div8(lbb.max().y() - min_c.y() + 2), 0, bd.y - 1);
      const int bz1 = std::clamp(floor_div8(lbb.max().z() - min_c.z() + 2), 0, bd.z - 1);
      for (int bz = bz0; bz <= bz1; bz++) {
        for (int by = by0; by <= by1; by++) {
          for (int bx = bx0; bx <= bx1; bx++) {
            brick_mask[(size_t(bz) * size_t(bd.y) + size_t(by)) * size_t(bd.x) + size_t(bx)] = 1;
          }
        }
      }
    };
    for (auto lit = fg_d->tree().cbeginLeaf(); lit; ++lit) {
      mark_bbox(lit->getNodeBoundingBox());
    }
    if (fg_d->tree().hasActiveTiles()) {
      auto vit = fg_d->tree().cbeginValueOn();
      vit.setMaxDepth(openvdb::FloatTree::ValueOnCIter::LEAF_DEPTH - 1);
      for (; vit; ++vit) {
        if (vit.isTileValue() && vit.getValue() > 1e-6f) {
          openvdb::CoordBBox tb;
          vit.getBoundingBox(tb);
          mark_bbox(tb);
        }
      }
    }

    Vector<int3> cand_bricks;
    cand_bricks.reserve(total_bricks / 4 + 32);
    for (int bz = 0; bz < bd.z; bz++) {
      for (int by = 0; by < bd.y; by++) {
        for (int bx = 0; bx < bd.x; bx++) {
          if (brick_mask[(size_t(bz) * size_t(bd.y) + size_t(by)) * size_t(bd.x) + size_t(bx)]) {
            cand_bricks.append(int3(bx, by, bz));
          }
        }
      }
    }

    const bool smoke_only = !(has_proc && em_linked);
    const int cand_cnt = int(cand_bricks.size());
    auto src = std::make_shared<CachedVdbSource>();
    src->source_uid = next_source_uid_++;
    src->is_mesh_volume = true;
    src->mesh_pos_ptr = positions.data();
    src->mesh_tris_ptr = corner_tris.data();
    src->mesh_vert_count = size_t(positions.size());
    src->mesh_tri_count = size_t(corner_tris.size());
    src->mesh_lmin = local_min;
    src->mesh_lmax = local_max;
    src->proc_hash = proc_hash;
    src->proc_em_linked = (has_proc && em_linked);
    src->dims = dims;
    src->brick_dims = bd;
    src->voxel_size = voxel_size;
    src->smoke_only = smoke_only;
    src->has_velocity = false;
    src->active_brick_coords = std::move(cand_bricks);
    src->active_brick_max_dft.resize(cand_cnt, float3(0.0f));
    src->active_brick_sum_f.resize(cand_cnt, 0.0f);

    if (smoke_only) {
      src->sparse_atlas_r16.resize(size_t(cand_cnt) * 1728u);
      if (cand_cnt > 0 && src->sparse_atlas_r16.data() == nullptr) {
        return false;
      }
    }
    else {
      src->sparse_atlas.resize(size_t(cand_cnt) * 1728u);
      if (cand_cnt > 0 && src->sparse_atlas.data() == nullptr) {
        return false;
      }
    }

    threading::parallel_for(IndexRange(cand_cnt), 64, [&](const IndexRange range) {
      openvdb::FloatGrid::ConstAccessor acc_d = fg_d->getConstAccessor();
      for (const int ci : range) {
        const int3 bc = src->active_brick_coords[ci];
        uint16_t *dst_r16 = smoke_only ? (src->sparse_atlas_r16.data() + size_t(ci) * 1728u) :
                                         nullptr;
        VolHalf4 *dst = smoke_only ? nullptr : (src->sparse_atlas.data() + size_t(ci) * 1728u);
        float md = 0.0f, mf = 0.0f, mt = 0.0f, sum_f = 0.0f;

        for (int lz = -2; lz <= 9; lz++) {
          const int gz = std::clamp(bc.z * 8 + lz, 0, dims.z - 1);
          const int cz = min_c.z() + gz;
          for (int ly = -2; ly <= 9; ly++) {
            const int gy = std::clamp(bc.y * 8 + ly, 0, dims.y - 1);
            const int cy = min_c.y() + gy;
            for (int lx = -2; lx <= 9; lx++) {
              const int gx = std::clamp(bc.x * 8 + lx, 0, dims.x - 1);
              const int cx = min_c.x() + gx;
              const openvdb::Coord c(cx, cy, cz);
              const float occ = std::max(acc_d.getValue(c), 0.0f);
              const size_t didx =
                  (size_t(lz + 2) * 12u + size_t(ly + 2)) * 12u + size_t(lx + 2);

              if (!has_proc) {
                md = std::max(md, occ);
                dst_r16[didx] = vdb_float_to_half(occ);
              }
              else {
                float d = 0.0f;
                float fl = 0.0f;
                if (occ > 1e-6f) {
                  const float3 p_obj = float3(float(cx), float(cy), float(cz)) * voxel_size;
                  const float3 p_gen = math::clamp(
                      (p_obj - local_min) / span, float3(0.0f), float3(1.0f));
                  if (dens_linked) {
                    const float raw_d = std::max(
                        proc_eval_socket_at(*vn, "Density", 1.0f, p_gen, p_obj), 0.0f);
                    d = occ * std::max((raw_d - 0.38f) * 4.0f, 0.0f);
                  }
                  else {
                    /* 未连接 Density 时常数倍率已计入 shader_meta.scatter_rgb / absorb_rgb，避免二次相乘 */
                    d = has_unlinked_dens ? occ : 0.0f;
                  }
                  if (em_linked) {
                    fl = occ * std::max(
                                   proc_eval_socket_at(*vn, "Emission Strength", 0.0f, p_gen, p_obj),
                                   0.0f);
                  }
                }
                md = std::max(md, d);
                if (smoke_only) {
                  dst_r16[didx] = vdb_float_to_half(d);
                }
                else {
                  mf = std::max(mf, fl);
                  mt = std::max(mt, fl);
                  if (lx >= 0 && lx < 8 && ly >= 0 && ly < 8 && lz >= 0 && lz < 8) {
                    sum_f += fl;
                  }
                  dst[didx] = VolHalf4{
                      vdb_float_to_half(d), vdb_float_to_half(fl), vdb_float_to_half(fl), 0u};
                }
              }
            }
          }
        }
        src->active_brick_max_dft[ci] = float3(md, mf, mt);
        src->active_brick_sum_f[ci] = sum_f;
      }
    });

    int write_idx = 0;
    float max_t = 0.0f;
    float3 tmin_g(1e30f), tmax_g(-1e30f);
    for (int ci = 0; ci < cand_cnt; ci++) {
      const float3 dft = src->active_brick_max_dft[ci];
      if (dft.x <= 1e-6f && dft.y <= 1e-6f && dft.z <= 1e-6f) {
        continue;
      }
      max_t = std::max(max_t, dft.z);
      const int3 bc = src->active_brick_coords[ci];
      tmin_g = math::min(tmin_g, float3(float(bc.x * 8), float(bc.y * 8), float(bc.z * 8)));
      tmax_g = math::max(tmax_g,
                         float3(float(bc.x * 8 + 8), float(bc.y * 8 + 8), float(bc.z * 8 + 8)));
      if (write_idx != ci) {
        src->active_brick_coords[write_idx] = bc;
        src->active_brick_max_dft[write_idx] = dft;
        src->active_brick_sum_f[write_idx] = src->active_brick_sum_f[ci];
        if (smoke_only) {
          std::copy_n(src->sparse_atlas_r16.data() + size_t(ci) * 1728u,
                      1728u,
                      src->sparse_atlas_r16.data() + size_t(write_idx) * 1728u);
        }
        else {
          std::copy_n(src->sparse_atlas.data() + size_t(ci) * 1728u,
                      1728u,
                      src->sparse_atlas.data() + size_t(write_idx) * 1728u);
        }
      }
      write_idx++;
    }
    src->active_brick_coords.resize(write_idx);
    src->active_brick_max_dft.resize(write_idx);
    src->active_brick_sum_f.resize(write_idx);
    if (smoke_only) {
      src->sparse_atlas_r16.resize(size_t(write_idx) * 1728u);
    }
    else {
      src->sparse_atlas.resize(size_t(write_idx) * 1728u);
    }
    src->max_t = max_t;
    src->tight_min_g = (write_idx > 0) ? tmin_g : float3(0.0f);
    src->tight_max_g = (write_idx > 0) ? tmax_g : float3(dims);

    const float4x4 ref_idx_to_obj = math::from_scale<float4x4>(float3(voxel_size));
    float4x4 grid_to_idx = float4x4::identity();
    grid_to_idx[3][0] = float(min_c.x()) - 0.5f;
    grid_to_idx[3][1] = float(min_c.y()) - 0.5f;
    grid_to_idx[3][2] = float(min_c.z()) - 0.5f;
    src->grid_to_obj = ref_idx_to_obj * grid_to_idx;

    vdb_source_cache_.add_overwrite(mesh_cache_key, src);
    cached_entry = std::move(src);
  }

  cached_entry->last_sync_id = sync_counter_;

  out_cpu.dims = cached_entry->dims;
  out_cpu.brick_dims = cached_entry->brick_dims;
  out_cpu.voxel_size = cached_entry->voxel_size;
  out_cpu.has_velocity = false;
  out_cpu.is_sparse_packed = true;
  out_cpu.cached_src = cached_entry;

  const float4x4 grid_to_world = object_to_world * cached_entry->grid_to_obj;
  out_cpu.world_to_grid = math::invert(grid_to_world);
  out_cpu.grid_to_prev_world = prev_object_to_world * cached_entry->grid_to_obj;

  out_rec = {};
  out_rec.world_to_grid = out_cpu.world_to_grid;
  out_rec.grid_to_prev_world = out_cpu.grid_to_prev_world;
  out_rec.grid_dims_vox = float4(float(cached_entry->dims.x),
                                 float(cached_entry->dims.y),
                                 float(cached_entry->dims.z),
                                 cached_entry->voxel_size);
  const float g1 = std::clamp(shader_meta.anisotropy, -0.85f, 0.85f);
  out_rec.scatter_g1 = float4(shader_meta.scatter_rgb, g1);
  out_rec.absorb_g2 = float4(shader_meta.absorb_rgb, g1);
  out_rec.emission_bb = float4(shader_meta.emission_rgb, shader_meta.blackbody_intensity);
  const float temp_scale = (cached_entry->max_t > 10.0f) ?
                               1.0f :
                               std::max(shader_meta.temperature_kelvin * 2.8f, 2800.0f);
  out_rec.bb_tint_temp = float4(shader_meta.blackbody_tint, temp_scale);
  out_rec.phase_soot = float4(0.0f, 0.35f, 0.0f, 0.0f);
  if (cached_entry->proc_em_linked) {
    out_rec.link_pad.z = PT_VDB_FLAG_EMIT_USE_FLAME;
  }
  return true;
#endif
}

void PTVolumeSubsystem::build_and_upload(Vector<RawVoxelGridCPU> &cpu_grids,
                                         Vector<VolumeGridRecord> &meta_records,
                                         Vector<LightRecord> &out_vvl_lights,
                                         bool emit_vvl,
                                         PathTracingData &data_buf)
{
  /* 清理本轮不再使用的 VDB 源缓存，防止删除物体后占内存 */
  {
    Vector<uint64_t> stale_keys;
    for (const auto &item : vdb_source_cache_.items()) {
      if (item.value->last_sync_id != sync_counter_) {
        stale_keys.append(item.key);
      }
    }
    for (uint64_t k : stale_keys) {
      vdb_source_cache_.remove(k);
    }
  }

  ensure_dummy_3d();
  grids_.clear();

  if (cpu_grids.is_empty()) {
    if (!valid_grid_uploaded_ || last_grid_count_ != 0u) {
      if (grid_submitted_) {
        grid_slot_ = (grid_slot_ + 1) % kRingSlots;
        grid_submitted_ = false;
      }
      grid_buf_[grid_slot_].resize(1);
      grid_buf_[grid_slot_][0] = {};
      grid_buf_[grid_slot_].push_update();
      valid_grid_uploaded_ = true;
      last_grid_count_ = 0u;
      last_uploaded_grids_.clear();
    }
    valid_atlas_uploaded_ = false;
    valid_ind_uploaded_ = false;
    for (int s = 0; s < kAtlasRingSlots; s++) {
      has_vel_atlas_[s] = false;
      brick_atlas_tx_[s].reset();
      vel_atlas_tx_[s].reset();
      atlas_dims_[s] = int3(0);
      vel_dims_[s] = int3(0);
    }
    scratch_atlas_px_.clear_and_shrink();
    scratch_atlas_r16_.clear_and_shrink();
    scratch_vel_px_.clear_and_shrink();
    scratch_ind_px_.clear_and_shrink();
    data_buf.vol_lpv_dims_count = uint4(64u, 64u, 64u, 0u);
    data_buf.vol_lpv_params = uint4(6u, 0u, 0u, 0u);
    return;
  }

  auto hash_bytes = [](uint64_t h, const void *p, size_t n) {
    const uint8_t *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) {
      h ^= uint64_t(b[i]);
      h *= 1099511628211ULL;
    }
    return h;
  };

  uint64_t atlas_hash = 14695981039346656037ULL;
  uint64_t ind_hash = 14695981039346656037ULL;
  int max_ind_x = 1, max_ind_y = 1, total_ind_z = 0;
  bool any_vel = false;
  float3 lpv_wmin(1e30f), lpv_wmax(-1e30f);

  for (int gi = 0; gi < cpu_grids.size(); gi++) {
    const RawVoxelGridCPU &g = cpu_grids[gi];
    VolumeGridRecord rec = meta_records[gi];
    const int3 bd((g.dims.x + 7) / 8, (g.dims.y + 7) / 8, (g.dims.z + 7) / 8);
    rec.ind_dims_zoff = uint4(uint(bd.x), uint(bd.y), uint(bd.z), uint(total_ind_z));
    grids_.append(rec);

    max_ind_x = std::max(max_ind_x, bd.x);
    max_ind_y = std::max(max_ind_y, bd.y);
    total_ind_z += bd.z;
    any_vel |= g.has_velocity;

    const float4x4 g2w = math::invert(g.world_to_grid);
    const float3 tmin_g = (g.is_sparse_packed && g.cached_src) ? g.cached_src->tight_min_g : float3(0.0f);
    const float3 tmax_g = (g.is_sparse_packed && g.cached_src) ?
                              g.cached_src->tight_max_g :
                              float3(float(g.dims.x), float(g.dims.y), float(g.dims.z));
    for (int c = 0; c < 8; c++) {
      const float3 gp((c & 1) ? tmax_g.x : tmin_g.x,
                      (c & 2) ? tmax_g.y : tmin_g.y,
                      (c & 4) ? tmax_g.z : tmin_g.z);
      const float3 wp = math::transform_point(g2w, gp);
      lpv_wmin = math::min(lpv_wmin, wp);
      lpv_wmax = math::max(lpv_wmax, wp);
    }

    if (g.is_sparse_packed && g.cached_src) {
      atlas_hash = hash_bytes(atlas_hash, &g.cached_src->source_uid, sizeof(uint64_t));
    }
    else {
      atlas_hash = hash_bytes(atlas_hash, &g.dims, sizeof(g.dims));
      atlas_hash = hash_bytes(atlas_hash, g.density.data(), g.density.size() * sizeof(float));
      atlas_hash = hash_bytes(atlas_hash, g.flame.data(), g.flame.size() * sizeof(float));
      atlas_hash = hash_bytes(atlas_hash, g.temperature.data(), g.temperature.size() * sizeof(float));
    }

    const float max_ext = math::max(
        math::max(rec.scatter_g1.x + rec.absorb_g2.x, rec.scatter_g1.y + rec.absorb_g2.y),
        rec.scatter_g1.z + rec.absorb_g2.z);
    ind_hash = hash_bytes(ind_hash, &max_ext, sizeof(float));
    ind_hash = hash_bytes(ind_hash, &rec.phase_soot.y, sizeof(float));
    ind_hash = hash_bytes(ind_hash, &rec.emission_bb, sizeof(float4));
    ind_hash = hash_bytes(ind_hash, &rec.link_pad.z, sizeof(uint));
  }
  ind_hash ^= atlas_hash;

  const bool atlas_dirty = !valid_atlas_uploaded_ || (cpu_grids.size() != int(last_grid_count_)) ||
                           (atlas_hash != last_atlas_hash_);
  const bool ind_dirty = atlas_dirty || !valid_ind_uploaded_ || (ind_hash != last_ind_hash_);
  const bool grid_dirty =
      !valid_grid_uploaded_ || (grids_.size() != last_uploaded_grids_.size()) ||
      (std::memcmp(grids_.data(),
                   last_uploaded_grids_.data(),
                   size_t(grids_.size()) * sizeof(VolumeGridRecord)) != 0);

  if (atlas_dirty || ind_dirty) {
    struct BrickCopy {
      int grid_idx;
      int3 b_coord;
      int sparse_idx;
      float max_d;
      float max_f;
      float max_t;
      float sum_flame;
    };
    Vector<BrickCopy> all_bricks;
    for (int gi = 0; gi < cpu_grids.size(); gi++) {
      const RawVoxelGridCPU &g = cpu_grids[gi];
      if (g.is_sparse_packed && g.cached_src) {
        const CachedVdbSource &src = *g.cached_src;
        all_bricks.reserve(all_bricks.size() + src.active_brick_coords.size());
        for (int si = 0; si < src.active_brick_coords.size(); si++) {
          const float3 dft = src.active_brick_max_dft[si];
          all_bricks.append({gi, src.active_brick_coords[si], si, dft.x, dft.y, dft.z, src.active_brick_sum_f[si]});
        }
      }
      else {
        const int3 bd((g.dims.x + 7) / 8, (g.dims.y + 7) / 8, (g.dims.z + 7) / 8);
        for (int bz = 0; bz < bd.z; bz++) {
          for (int by = 0; by < bd.y; by++) {
            for (int bx = 0; bx < bd.x; bx++) {
              float max_d = 0.0f, max_f = 0.0f, max_t = 0.0f, sum_flame = 0.0f;
              for (int lz = -2; lz <= 9; lz++) {
                const int gz = std::clamp(bz * 8 + lz, 0, g.dims.z - 1);
                for (int ly = -2; ly <= 9; ly++) {
                  const int gy = std::clamp(by * 8 + ly, 0, g.dims.y - 1);
                  for (int lx = -2; lx <= 9; lx++) {
                    const int gx = std::clamp(bx * 8 + lx, 0, g.dims.x - 1);
                    const size_t sidx =
                        (size_t(gz) * size_t(g.dims.y) + size_t(gy)) * size_t(g.dims.x) + size_t(gx);
                    max_d = std::max(max_d, g.density[sidx]);
                    max_f = std::max(max_f, g.flame[sidx]);
                    max_t = std::max(max_t, g.temperature[sidx]);
                    if (lx >= 0 && lx < 8 && ly >= 0 && ly < 8 && lz >= 0 && lz < 8) {
                      sum_flame += g.flame[sidx];
                    }
                  }
                }
              }
              if (max_d > 1e-6f || max_f > 1e-6f || max_t > 1e-6f) {
                all_bricks.append({gi, int3(bx, by, bz), -1, max_d, max_f, max_t, sum_flame});
              }
            }
          }
        }
      }
    }

    constexpr int kMaxAtlasBricks = 170 * 1024;
    if (all_bricks.size() > kMaxAtlasBricks) {
      all_bricks.resize(kMaxAtlasBricks);
    }

    auto safe_upload_3d = [&](std::unique_ptr<draw::Texture> &tex_ptr,
                              int3 &cur_dims,
                              const char *tex_name,
                              gpu::TextureFormat fmt,
                              const int3 &new_dims,
                              bool linear_filter,
                              const float4 *data) {
      if (tex_ptr != nullptr && tex_ptr->gpu_texture() != nullptr && cur_dims != new_dims) {
        /* 只移动 unique_ptr，绝不触发 draw::Texture 的移动/拷贝构造，杜绝 Double Free */
        retired_vol_textures_.append({std::move(tex_ptr), 4});
        cur_dims = int3(0);
      }
      if (tex_ptr == nullptr) {
        tex_ptr = std::make_unique<draw::Texture>(tex_name);
      }
      if (tex_ptr->gpu_texture() == nullptr) {
        tex_ptr->ensure_3d(fmt, new_dims, GPU_TEXTURE_USAGE_SHADER_READ);
        cur_dims = new_dims;
        if (tex_ptr->gpu_texture() != nullptr) {
          GPU_texture_filter_mode(tex_ptr->gpu_texture(), linear_filter);
        }
      }
      if (tex_ptr->gpu_texture() != nullptr && data != nullptr) {
        GPU_texture_update(tex_ptr->gpu_texture(), GPU_DATA_FLOAT, data);
      }
    };

    if (ind_dirty) {
      if (ind_submitted_) {
        ind_slot_ = (ind_slot_ + 1) % kRingSlots;
        ind_submitted_ = false;
      }
      const int3 ind_dims(max_ind_x, max_ind_y, std::max(total_ind_z, 1));
      const size_t ind_cnt = size_t(ind_dims.x) * size_t(ind_dims.y) * size_t(ind_dims.z);
      scratch_ind_px_.resize(ind_cnt);
      std::fill(scratch_ind_px_.begin(), scratch_ind_px_.end(), float4(0.0f));

      for (int bid = 0; bid < all_bricks.size(); bid++) {
        const BrickCopy &bc = all_bricks[bid];
        const VolumeGridRecord &rec = grids_[bc.grid_idx];
        const float max_ext = math::max(
            math::max(rec.scatter_g1.x + rec.absorb_g2.x, rec.scatter_g1.y + rec.absorb_g2.y),
            rec.scatter_g1.z + rec.absorb_g2.z);
        const float sig_maj = bc.max_d * max_ext + bc.max_f * rec.phase_soot.y;
        const float max_em_rgb = math::max(
            rec.emission_bb.x, math::max(rec.emission_bb.y, rec.emission_bb.z));
        const float em_mask_max = ((rec.link_pad.z & PT_VDB_FLAG_EMIT_USE_FLAME) != 0u) ?
                                      bc.max_f :
                                      std::max(bc.max_d, bc.max_f);
        const float em_maj = em_mask_max * max_em_rgb + bc.max_t * rec.emission_bb.w;
        if (sig_maj <= 1e-4f && em_maj <= 1e-4f) {
          continue;
        }
        const size_t iidx =
            (size_t(rec.ind_dims_zoff.w + bc.b_coord.z) * size_t(max_ind_y) + size_t(bc.b_coord.y)) *
                size_t(max_ind_x) +
            size_t(bc.b_coord.x);
        scratch_ind_px_[iidx] = float4(float(bid), sig_maj, em_maj, 1.0f);

        if (emit_vvl && bc.sum_flame > 8.0f && out_vvl_lights.size() < 32) {
          const float4x4 g2w = math::invert(cpu_grids[bc.grid_idx].world_to_grid);
          const float3 cw = math::transform_point(
              g2w, float3(float(bc.b_coord.x * 8 + 4), float(bc.b_coord.y * 8 + 4), float(bc.b_coord.z * 8 + 4)));
          LightRecord vvl = {};
          vvl.position_type = float4(cw, 0.0f);
          vvl.direction_power = float4(0.0f, 0.0f, -1.0f, bc.sum_flame * 0.15f);
          vvl.color_radius = float4(1.0f, 0.42f, 0.12f, cpu_grids[bc.grid_idx].voxel_size * 4.0f);
          vvl.influence_shadow = float4(1.0f, 1.0f, 1.0f, 1.0f);
          out_vvl_lights.append(vvl);
        }
      }

      safe_upload_3d(indirection_tx_[ind_slot_],
                     ind_dims_[ind_slot_],
                     "PTVolIndirection",
                     gpu::TextureFormat::SFLOAT_32_32_32_32,
                     ind_dims,
                     false,
                     scratch_ind_px_.data());

      last_ind_hash_ = ind_hash;
      valid_ind_uploaded_ = true;
    }

    if (atlas_dirty) {
      bool any_fire = false;
      for (const BrickCopy &bc : all_bricks) {
        if (bc.max_f > 1e-6f || bc.max_t > 1e-6f) {
          any_fire = true;
          break;
        }
      }
      const int brick_cnt = std::max(1, int(all_bricks.size()));
      const int ab_z_needed = std::max(1, (brick_cnt + 1023) / 1024);
      const size_t est_atlas_bytes =
          size_t(384) * size_t(384) * size_t(ab_z_needed * 12) * (any_fire ? 8u : 2u);
      const bool single_slot_mode = est_atlas_bytes > (size_t(1024u) * 1024u * 1024u);

      if (single_slot_mode) {
        atlas_slot_ = 0;
        atlas_submitted_ = false;
        if (brick_atlas_tx_[1] || vel_atlas_tx_[1]) {
          GPU_finish();
          brick_atlas_tx_[1].reset();
          vel_atlas_tx_[1].reset();
          atlas_dims_[1] = int3(0);
          vel_dims_[1] = int3(0);
          has_vel_atlas_[1] = false;
        }
      }
      else if (atlas_submitted_) {
        atlas_slot_ = (atlas_slot_ + 1) % kAtlasRingSlots;
        atlas_submitted_ = false;
      }

      /* 2 槽复用覆盖前等待该槽前帧读取完成，同时允许即时释放旧纹理（零 retired 翻倍） */
      const bool slot_has_tex =
          (brick_atlas_tx_[atlas_slot_] && brick_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr) ||
          (vel_atlas_tx_[atlas_slot_] && vel_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr);
      if (slot_has_tex) {
        GPU_finish();
      }

      const int3 upload_dims(32 * 12, 32 * 12, ab_z_needed * 12);
      const size_t upload_vox = size_t(upload_dims.x) * size_t(upload_dims.y) * size_t(upload_dims.z);
      const int3 vel_upload_dims(32 * 6, 32 * 6, ab_z_needed * 6);
      const size_t vel_upload_vox =
          size_t(vel_upload_dims.x) * size_t(vel_upload_dims.y) * size_t(vel_upload_dims.z);

      if (any_fire) {
        scratch_atlas_r16_.clear_and_shrink();
        scratch_atlas_px_.resize(upload_vox);
        if (scratch_atlas_px_.data() == nullptr) {
          return;
        }
        if (all_bricks.is_empty()) {
          std::fill(scratch_atlas_px_.begin(), scratch_atlas_px_.end(), VolHalf4{0u, 0u, 0u, 0u});
        }
      }
      else {
        scratch_atlas_px_.clear_and_shrink();
        scratch_atlas_r16_.resize(upload_vox);
        if (scratch_atlas_r16_.data() == nullptr) {
          return;
        }
        if (all_bricks.is_empty()) {
          std::fill(scratch_atlas_r16_.begin(), scratch_atlas_r16_.end(), uint16_t(0u));
        }
      }

      if (any_vel) {
        scratch_vel_px_.resize(vel_upload_vox * 4u);
        if (scratch_vel_px_.data() == nullptr) {
          any_vel = false;
          scratch_vel_px_.clear_and_shrink();
        }
        else if (all_bricks.is_empty()) {
          std::fill(scratch_vel_px_.begin(), scratch_vel_px_.end(), uint8_t(127u));
        }
      }
      else {
        scratch_vel_px_.clear_and_shrink();
      }

      threading::parallel_for(IndexRange(all_bricks.size()), 64, [&](const IndexRange range) {
        for (const int bid : range) {
          const BrickCopy &bc = all_bricks[bid];
          const RawVoxelGridCPU &g = cpu_grids[bc.grid_idx];
          const int bx_a = bid & 31, by_a = (bid >> 5) & 31, bz_a = bid >> 10;

          if (g.is_sparse_packed && g.cached_src) {
            const CachedVdbSource &src_g = *g.cached_src;
            if (any_fire) {
              if (src_g.smoke_only) {
                const uint16_t *src = src_g.sparse_atlas_r16.data() + size_t(bc.sparse_idx) * 1728u;
                for (int lz = 0; lz < 12; lz++) {
                  for (int ly = 0; ly < 12; ly++) {
                    const size_t dst_row =
                        (size_t(bz_a * 12 + lz) * size_t(upload_dims.y) + size_t(by_a * 12 + ly)) *
                            size_t(upload_dims.x) +
                        size_t(bx_a * 12);
                    const size_t src_row = (size_t(lz) * 12u + size_t(ly)) * 12u;
                    for (int lx = 0; lx < 12; lx++) {
                      scratch_atlas_px_[dst_row + lx] = VolHalf4{src[src_row + lx], 0u, 0u, 0u};
                    }
                  }
                }
              }
              else {
                const VolHalf4 *src = src_g.sparse_atlas.data() + size_t(bc.sparse_idx) * 1728u;
                for (int lz = 0; lz < 12; lz++) {
                  for (int ly = 0; ly < 12; ly++) {
                    const size_t dst_row =
                        (size_t(bz_a * 12 + lz) * size_t(upload_dims.y) + size_t(by_a * 12 + ly)) *
                            size_t(upload_dims.x) +
                        size_t(bx_a * 12);
                    const size_t src_row = (size_t(lz) * 12u + size_t(ly)) * 12u;
                    std::copy_n(src + src_row, 12u, scratch_atlas_px_.data() + dst_row);
                  }
                }
              }
            }
            else if (src_g.smoke_only) {
              const uint16_t *src = src_g.sparse_atlas_r16.data() + size_t(bc.sparse_idx) * 1728u;
              for (int lz = 0; lz < 12; lz++) {
                for (int ly = 0; ly < 12; ly++) {
                  const size_t dst_row =
                      (size_t(bz_a * 12 + lz) * size_t(upload_dims.y) + size_t(by_a * 12 + ly)) *
                          size_t(upload_dims.x) +
                      size_t(bx_a * 12);
                  const size_t src_row = (size_t(lz) * 12u + size_t(ly)) * 12u;
                  std::copy_n(src + src_row, 12u, scratch_atlas_r16_.data() + dst_row);
                }
              }
            }
            else {
              /* 源 VDB/程序化网格分配了 VolHalf4 但全场景火焰/温度均<=1e-6 时，从 x 通道提取密度 */
              const VolHalf4 *src = src_g.sparse_atlas.data() + size_t(bc.sparse_idx) * 1728u;
              for (int lz = 0; lz < 12; lz++) {
                for (int ly = 0; ly < 12; ly++) {
                  const size_t dst_row =
                      (size_t(bz_a * 12 + lz) * size_t(upload_dims.y) + size_t(by_a * 12 + ly)) *
                          size_t(upload_dims.x) +
                      size_t(bx_a * 12);
                  const size_t src_row = (size_t(lz) * 12u + size_t(ly)) * 12u;
                  for (int lx = 0; lx < 12; lx++) {
                    scratch_atlas_r16_[dst_row + lx] = src[src_row + lx].x;
                  }
                }
              }
            }

            if (any_vel) {
              const VolHalf4 *src_v =
                  src_g.has_velocity ? (src_g.sparse_vel.data() + size_t(bc.sparse_idx) * 216u) :
                                       nullptr;
              const float inv_mv = (src_g.max_vel > 1e-6f) ? (1.0f / src_g.max_vel) : 0.0f;
              auto encode_vel = [&](float v) -> uint8_t {
                const float n = std::clamp(v * inv_mv, -1.0f, 1.0f);
                return uint8_t(std::clamp(int(std::round((n * 0.5f + 0.5f) * 254.0f)), 0, 254));
              };
              for (int lz = 0; lz < 6; lz++) {
                for (int ly = 0; ly < 6; ly++) {
                  const size_t dst_row =
                      ((size_t(bz_a * 6 + lz) * size_t(vel_upload_dims.y) +
                        size_t(by_a * 6 + ly)) *
                           size_t(vel_upload_dims.x) +
                       size_t(bx_a * 6)) *
                      4u;
                  if (src_v != nullptr) {
                    const size_t src_row = (size_t(lz) * 6u + size_t(ly)) * 6u;
                    for (int lx = 0; lx < 6; lx++) {
                      const VolHalf4 hv = src_v[src_row + lx];
                      uint8_t *dp = scratch_vel_px_.data() + dst_row + size_t(lx) * 4u;
                      dp[0] = encode_vel(vdb_half_to_float(hv.x));
                      dp[1] = encode_vel(vdb_half_to_float(hv.y));
                      dp[2] = encode_vel(vdb_half_to_float(hv.z));
                      dp[3] = 255u;
                    }
                  }
                  else {
                    for (int lx = 0; lx < 6; lx++) {
                      uint8_t *dp = scratch_vel_px_.data() + dst_row + size_t(lx) * 4u;
                      dp[0] = 127u;
                      dp[1] = 127u;
                      dp[2] = 127u;
                      dp[3] = 255u;
                    }
                  }
                }
              }
            }
          }
          else {
            for (int lz = -2; lz <= 9; lz++) {
              const int gz = std::clamp(bc.b_coord.z * 8 + lz, 0, g.dims.z - 1);
              for (int ly = -2; ly <= 9; ly++) {
                const int gy = std::clamp(bc.b_coord.y * 8 + ly, 0, g.dims.y - 1);
                for (int lx = -2; lx <= 9; lx++) {
                  const int gx = std::clamp(bc.b_coord.x * 8 + lx, 0, g.dims.x - 1);
                  const size_t sidx =
                      (size_t(gz) * size_t(g.dims.y) + size_t(gy)) * size_t(g.dims.x) + size_t(gx);
                  const size_t didx =
                      (size_t(bz_a * 12 + lz + 2) * size_t(upload_dims.y) +
                       size_t(by_a * 12 + ly + 2)) *
                          size_t(upload_dims.x) +
                      size_t(bx_a * 12 + lx + 2);
                  if (any_fire) {
                    scratch_atlas_px_[didx] = VolHalf4{vdb_float_to_half(g.density[sidx]),
                                                       vdb_float_to_half(g.flame[sidx]),
                                                       vdb_float_to_half(g.temperature[sidx]),
                                                       vdb_float_to_half(g.soot[sidx])};
                  }
                  else {
                    scratch_atlas_r16_[didx] = vdb_float_to_half(g.density[sidx]);
                  }
                }
              }
            }
            if (any_vel) {
              for (int lz = 0; lz < 6; lz++) {
                for (int ly = 0; ly < 6; ly++) {
                  const size_t dst_row =
                      ((size_t(bz_a * 6 + lz) * size_t(vel_upload_dims.y) +
                        size_t(by_a * 6 + ly)) *
                           size_t(vel_upload_dims.x) +
                       size_t(bx_a * 6)) *
                      4u;
                  for (int lx = 0; lx < 6; lx++) {
                    uint8_t *dp = scratch_vel_px_.data() + dst_row + size_t(lx) * 4u;
                    dp[0] = 127u;
                    dp[1] = 127u;
                    dp[2] = 127u;
                    dp[3] = 255u;
                  }
                }
              }
            }
          }
        }
      });

      /* 容量分桶对齐：Z 维度按 1.5x 几何增长或 8-slab 步进，大幅减少 VkImage 销毁/重建 */
      const int cur_ab_z = atlas_dims_[atlas_slot_].z / 12;
      const bool need_shrink = (cur_ab_z > 16) && (ab_z_needed * 2 < cur_ab_z) &&
                               (++atlas_shrink_frames_ > 60u);
      const bool fmt_changed = (atlas_is_r16_[atlas_slot_] != (!any_fire));
      if (brick_atlas_tx_[atlas_slot_] == nullptr ||
          brick_atlas_tx_[atlas_slot_]->gpu_texture() == nullptr ||
          cur_ab_z < ab_z_needed || fmt_changed || need_shrink)
      {
        const int ab_z_alloc =
            (ab_z_needed <= 8) ? ab_z_needed :
                                 std::min(170, std::max(ab_z_needed + 8, (cur_ab_z * 3) / 2));
        const int3 alloc_dims(32 * 12, 32 * 12, ab_z_alloc * 12);
        brick_atlas_tx_[atlas_slot_].reset();
        brick_atlas_tx_[atlas_slot_] = std::make_unique<draw::Texture>("PTVolBrickAtlas");
        brick_atlas_tx_[atlas_slot_]->ensure_3d(
            any_fire ? gpu::TextureFormat::SFLOAT_16_16_16_16 : gpu::TextureFormat::SFLOAT_16,
            alloc_dims,
            GPU_TEXTURE_USAGE_SHADER_READ);
        atlas_dims_[atlas_slot_] = alloc_dims;
        atlas_is_r16_[atlas_slot_] = !any_fire;
        atlas_shrink_frames_ = 0u;
        if (brick_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr) {
          GPU_texture_filter_mode(brick_atlas_tx_[atlas_slot_]->gpu_texture(), true);
        }
      }
      if (brick_atlas_tx_[atlas_slot_] && brick_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr) {
        GPU_texture_update_sub(brick_atlas_tx_[atlas_slot_]->gpu_texture(),
                               GPU_DATA_HALF_FLOAT,
                               any_fire ? static_cast<const void *>(scratch_atlas_px_.data()) :
                                          static_cast<const void *>(scratch_atlas_r16_.data()),
                               0,
                               0,
                               0,
                               upload_dims.x,
                               upload_dims.y,
                               upload_dims.z);
      }

      has_vel_atlas_[atlas_slot_] = any_vel;
      if (any_vel) {
        const int cur_vel_z = vel_dims_[atlas_slot_].z / 6;
        if (vel_atlas_tx_[atlas_slot_] == nullptr ||
            vel_atlas_tx_[atlas_slot_]->gpu_texture() == nullptr ||
            cur_vel_z < ab_z_needed || need_shrink)
        {
          const int ab_z_alloc = atlas_dims_[atlas_slot_].z / 12;
          const int3 vel_alloc_dims(32 * 6, 32 * 6, ab_z_alloc * 6);
          vel_atlas_tx_[atlas_slot_].reset();
          vel_atlas_tx_[atlas_slot_] = std::make_unique<draw::Texture>("PTVolVelAtlas");
          vel_atlas_tx_[atlas_slot_]->ensure_3d(gpu::TextureFormat::UNORM_8_8_8_8,
                                                 vel_alloc_dims,
                                                 GPU_TEXTURE_USAGE_SHADER_READ);
          vel_dims_[atlas_slot_] = vel_alloc_dims;
          if (vel_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr) {
            GPU_texture_filter_mode(vel_atlas_tx_[atlas_slot_]->gpu_texture(), true);
          }
        }
        if (vel_atlas_tx_[atlas_slot_] && vel_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr) {
          GPU_texture_update_sub(vel_atlas_tx_[atlas_slot_]->gpu_texture(),
                                 GPU_DATA_UBYTE,
                                 scratch_vel_px_.data(),
                                 0,
                                 0,
                                 0,
                                 vel_upload_dims.x,
                                 vel_upload_dims.y,
                                 vel_upload_dims.z);
        }
      }
      else {
        vel_atlas_tx_[atlas_slot_].reset();
        vel_dims_[atlas_slot_] = int3(0);
      }

      /* 上传大 VDB 后释放暂存缓冲，避免与 vdb_source_cache_ 双重长期占内存 */
      if (upload_vox > size_t(4u * 1024u * 1024u)) {
        scratch_atlas_px_.clear_and_shrink();
        scratch_atlas_r16_.clear_and_shrink();
        scratch_vel_px_.clear_and_shrink();
      }

      last_atlas_hash_ = atlas_hash;
      last_atlas_dims_ = atlas_dims_[atlas_slot_];
      last_grid_count_ = uint32_t(cpu_grids.size());
      valid_atlas_uploaded_ = true;
    }
  }

  if (grid_dirty) {
    if (grid_submitted_) {
      grid_slot_ = (grid_slot_ + 1) % kRingSlots;
      grid_submitted_ = false;
    }
    grid_buf_[grid_slot_].resize(std::max<size_t>(1, grids_.size()));
    for (int i = 0; i < grids_.size(); i++) {
      grid_buf_[grid_slot_][i] = grids_[i];
    }
    grid_buf_[grid_slot_].push_update();
    last_uploaded_grids_ = grids_;
    valid_grid_uploaded_ = true;
  }

  const float3 span = math::max(lpv_wmax - lpv_wmin, float3(0.5f));
  const float lpv_vsz = math::max(math::max(span.x, math::max(span.y, span.z)) / 60.0f, 0.02f);
  const float3 snapped_min = math::floor((lpv_wmin - float3(lpv_vsz * 2.0f)) / lpv_vsz) * lpv_vsz;
  data_buf.vol_lpv_min_voxel = float4(snapped_min, lpv_vsz);
  data_buf.vol_lpv_dims_count = uint4(64u, 64u, 64u, uint(grids_.size()));
  data_buf.vol_atlas_inv_size = float4(1.0f / float(last_atlas_dims_.x),
                                       1.0f / float(last_atlas_dims_.y),
                                       1.0f / float(last_atlas_dims_.z),
                                       12.0f);
  data_buf.vol_lpv_params = uint4(6u, 0u, 0u, 0u);
  lpv_dirty_ = true;
}

void PTVolumeSubsystem::dispatch_lpv(Instance &inst,
                                     draw::View &view,
                                     draw::UniformBuffer<PathTracingData> &data_buf,
                                     draw::StorageArrayBuffer<LightRecord, 1> &light_buf,
                                     draw::StorageArrayBuffer<uint, 4> &sun_indices_buf,
                                     gpu::Texture *world_env_tx)
{
  /* Round 2 实现（见第四部分） */
  UNUSED_VARS(inst, view, data_buf, light_buf, sun_indices_buf, world_env_tx);
}

}  // namespace blender::eevee
