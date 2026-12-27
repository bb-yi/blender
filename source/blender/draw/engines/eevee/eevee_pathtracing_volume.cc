/* SPDX-FileCopyrightText: 2026 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>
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
#include "GPU_context.hh"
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

static constexpr int kMaxAtlasBricks = 170 * 1024;
static constexpr int64_t kMaxVdbCoordSpan = 1LL << 26;
static constexpr size_t kMaxBrickMaskEntries = size_t(128u) * 128u * 128u;
static constexpr size_t kMaxSourceAtlasBytes = size_t(1536u) * 1024u * 1024u;
static constexpr float kMaxMeshVolumeCoord = 1.0e7f;

/* Each slot keeps spare slabs for growing animations. A format change replaces the
 * allocation anyway, so choose a fresh capacity without multiplying the old one. */
static constexpr int atlas_capacity(const int current,
                                    const int needed,
                                    const bool format_changed,
                                    uint32_t &small_uploads)
{
  small_uploads = current > 16 && needed * 2 < current ? small_uploads + 1 : 0;
  if (!format_changed && needed <= current && small_uploads <= 60) {
    return current;
  }
  small_uploads = 0;
  const int growth = needed > current && !format_changed ? current * 3 / 2 : 0;
  const int target = needed <= 8 ? needed : std::max(needed + 8, growth);
  const int limit = needed <= current ? current : kMaxAtlasBricks / 1024;
  return std::min(limit, target);
}

static_assert([]() {
  uint32_t small = 59;
  if (atlas_capacity(80, 20, false, small) != 80 || small != 60) {
    return false;
  }
  uint32_t interrupted = small;
  const int shrunk = atlas_capacity(80, 20, false, small);
  return shrunk >= 20 && shrunk < 80 && small == 0 &&
         atlas_capacity(80, 40, false, interrupted) == 80 && interrupted == 0 &&
         atlas_capacity(80, 78, true, small) == 80 && atlas_capacity(160, 169, false, small) == 170;
}());

static inline float vol_safe_finite(const float v, const float fallback = 0.0f)
{
  return std::isfinite(v) ? v : fallback;
}

static inline float vol_safe_finite_nonneg(const float v, const float fallback = 0.0f)
{
  return std::isfinite(v) ? std::max(v, 0.0f) : fallback;
}

static inline float3 vol_safe_finite3(const float3 &v, const float3 &fallback = float3(0.0f))
{
  return float3(vol_safe_finite(v.x, fallback.x),
                vol_safe_finite(v.y, fallback.y),
                vol_safe_finite(v.z, fallback.z));
}

static inline float3 vol_safe_finite3_nonneg(const float3 &v, const float3 &fallback = float3(0.0f))
{
  return float3(vol_safe_finite_nonneg(v.x, fallback.x),
                vol_safe_finite_nonneg(v.y, fallback.y),
                vol_safe_finite_nonneg(v.z, fallback.z));
}

static inline int64_t vol_floor_div_pos_i64(const int64_t v, const int64_t d)
{
  if (v >= 0) {
    return v / d;
  }
  return -(((-v) + d - 1) / d);
}

static inline int64_t vol_floor_div8_i64(const int64_t v)
{
  return (v >= 0) ? (v >> 3) : -(((-v) + 7) >> 3);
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
  bool proc_em_camera_only = false;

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
  if (has_gpu_res && GPU_context_active_get() != nullptr) {
    GPU_finish();
  }
  for (int i = 0; i < kAtlasRingSlots; i++) {
    if (atlas_fence_[i] != nullptr) {
      GPU_fence_free(atlas_fence_[i]);
      atlas_fence_[i] = nullptr;
    }
    atlas_fence_tick_[i] = 0;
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
  render_tick_++;
  atlas_submitted_ = true;
  ind_submitted_ = true;
  grid_submitted_ = true;

  if (!grids_.is_empty() && GPU_context_active_get() != nullptr) {
    if (atlas_fence_[atlas_slot_] == nullptr) {
      atlas_fence_[atlas_slot_] = GPU_fence_create();
    }
    if (atlas_fence_[atlas_slot_] != nullptr) {
      GPU_fence_signal(atlas_fence_[atlas_slot_]);
      atlas_fence_tick_[atlas_slot_] = render_tick_;
    }
  }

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
        const openvdb::Vec3d bmn = ib.min();
        const openvdb::Vec3d bmx = ib.max();
        const double max_coord = double(INT32_MAX / 4);
        if (std::isfinite(bmn.x()) && std::isfinite(bmn.y()) && std::isfinite(bmn.z()) &&
            std::isfinite(bmx.x()) && std::isfinite(bmx.y()) && std::isfinite(bmx.z()) &&
            std::fabs(bmn.x()) < max_coord && std::fabs(bmn.y()) < max_coord &&
            std::fabs(bmn.z()) < max_coord && std::fabs(bmx.x()) < max_coord &&
            std::fabs(bmx.y()) < max_coord && std::fabs(bmx.z()) < max_coord)
        {
          coordbbox.expand(openvdb::Coord::floor(bmn));
          coordbbox.expand(openvdb::Coord::ceil(bmx));
        }
      }
    };
    merge_bbox(flame_gd, gb_f);
    merge_bbox(temp_gd, gb_t);
    if (coordbbox.empty()) {
      return false;
    }

    const openvdb::Coord orig_min = coordbbox.min();
    const openvdb::Coord max_c = coordbbox.max();
    const int64_t raw_span_x = int64_t(max_c.x()) - int64_t(orig_min.x()) + 1;
    const int64_t raw_span_y = int64_t(max_c.y()) - int64_t(orig_min.y()) + 1;
    const int64_t raw_span_z = int64_t(max_c.z()) - int64_t(orig_min.z()) + 1;
    if (raw_span_x <= 0 || raw_span_y <= 0 || raw_span_z <= 0 ||
        raw_span_x > kMaxVdbCoordSpan || raw_span_y > kMaxVdbCoordSpan ||
        raw_span_z > kMaxVdbCoordSpan)
    {
      std::fprintf(stderr,
                   "EEVEE PT Volume: VDB bounding box span (%lldx%lldx%lld) exceeded limit; "
                   "skipped.\n",
                   static_cast<long long>(raw_span_x),
                   static_cast<long long>(raw_span_y),
                   static_cast<long long>(raw_span_z));
      return false;
    }
    const int64_t raw_max_axis = std::max(raw_span_x, std::max(raw_span_y, raw_span_z));
    const bool smoke_only = (!fg_f && !fg_t);
    const size_t bytes_per_brick = 1728u * (smoke_only ? 2u : 8u);
    const size_t max_bricks_by_bytes = kMaxSourceAtlasBytes / bytes_per_brick;

    int64_t stride64 = std::max<int64_t>(1, (raw_max_axis + 1023) / 1024);
    openvdb::Coord min_c = orig_min;
    int stride = 1;
    int3 dims(1);
    int3 bd(1);
    Vector<int3> cand_bricks;
    bool budget_ok = false;

    for (int attempt = 0; attempt < 8; attempt++) {
      if (stride64 <= 0 || stride64 > int64_t(INT32_MAX / 2)) {
        break;
      }
      const int64_t cur_min_x = (stride64 == 1) ? (vol_floor_div8_i64(orig_min.x()) * 8) :
                                                  int64_t(orig_min.x());
      const int64_t cur_min_y = (stride64 == 1) ? (vol_floor_div8_i64(orig_min.y()) * 8) :
                                                  int64_t(orig_min.y());
      const int64_t cur_min_z = (stride64 == 1) ? (vol_floor_div8_i64(orig_min.z()) * 8) :
                                                  int64_t(orig_min.z());
      if (cur_min_x < int64_t(INT32_MIN) || cur_min_x > int64_t(INT32_MAX) ||
          cur_min_y < int64_t(INT32_MIN) || cur_min_y > int64_t(INT32_MAX) ||
          cur_min_z < int64_t(INT32_MIN) || cur_min_z > int64_t(INT32_MAX))
      {
        break;
      }
      const int64_t rdx = int64_t(max_c.x()) - cur_min_x + 1;
      const int64_t rdy = int64_t(max_c.y()) - cur_min_y + 1;
      const int64_t rdz = int64_t(max_c.z()) - cur_min_z + 1;
      if (rdx <= 0 || rdy <= 0 || rdz <= 0) {
        break;
      }
      const int64_t dx = std::max<int64_t>(1, (rdx + stride64 - 1) / stride64);
      const int64_t dy = std::max<int64_t>(1, (rdy + stride64 - 1) / stride64);
      const int64_t dz = std::max<int64_t>(1, (rdz + stride64 - 1) / stride64);
      const int64_t bdx = (dx + 7) / 8;
      const int64_t bdy = (dy + 7) / 8;
      const int64_t bdz = (dz + 7) / 8;
      if (bdx <= 0 || bdy <= 0 || bdz <= 0 || bdx > 4096 || bdy > 4096 || bdz > 4096) {
        stride64 *= 2;
        continue;
      }
      const uint64_t total_bricks_u64 = uint64_t(bdx) * uint64_t(bdy) * uint64_t(bdz);
      if (total_bricks_u64 == 0 || total_bricks_u64 > uint64_t(kMaxBrickMaskEntries)) {
        stride64 *= 2;
        continue;
      }

      Vector<uint8_t> brick_mask;
      try {
        brick_mask.resize(size_t(total_bricks_u64), 0);
      }
      catch (const std::bad_alloc &) {
        stride64 *= 2;
        continue;
      }

      const openvdb::Coord try_min{int(cur_min_x), int(cur_min_y), int(cur_min_z)};
      const int try_stride = int(stride64);
      const int3 try_bd{int(bdx), int(bdy), int(bdz)};

      auto mark_grid_sparse = [&](const openvdb::FloatGrid::ConstPtr &fg) {
        if (!fg) return;
        const bool same_xf = (fg->transform() == ref_base->transform());
        const float4x4 other_to_ref =
            same_xf ?
                float4x4::identity() :
                (math::invert(ref_idx_to_obj) * BKE_volume_transform_to_blender(fg->transform()));
        auto mark_bbox = [&](const openvdb::CoordBBox &lbb) {
          int64_t bmin_x, bmin_y, bmin_z, bmax_x, bmax_y, bmax_z;
          if (same_xf) {
            bmin_x = vol_floor_div_pos_i64(int64_t(lbb.min().x()) - cur_min_x, stride64) - 2;
            bmin_y = vol_floor_div_pos_i64(int64_t(lbb.min().y()) - cur_min_y, stride64) - 2;
            bmin_z = vol_floor_div_pos_i64(int64_t(lbb.min().z()) - cur_min_z, stride64) - 2;
            bmax_x = vol_floor_div_pos_i64(int64_t(lbb.max().x()) - cur_min_x, stride64) + 2;
            bmax_y = vol_floor_div_pos_i64(int64_t(lbb.max().y()) - cur_min_y, stride64) + 2;
            bmax_z = vol_floor_div_pos_i64(int64_t(lbb.max().z()) - cur_min_z, stride64) + 2;
          }
          else {
            float3 rmin(1e30f), rmax(-1e30f);
            for (int c = 0; c < 8; c++) {
              const float3 oc(float((c & 1) ? lbb.max().x() : lbb.min().x()),
                              float((c & 2) ? lbb.max().y() : lbb.min().y()),
                              float((c & 4) ? lbb.max().z() : lbb.min().z()));
              const float3 rc = math::transform_point(other_to_ref, oc);
              if (!std::isfinite(rc.x) || !std::isfinite(rc.y) || !std::isfinite(rc.z)) {
                return;
              }
              rmin = math::min(rmin, rc);
              rmax = math::max(rmax, rc);
            }
            bmin_x = vol_floor_div_pos_i64(int64_t(std::floor(double(rmin.x))) - cur_min_x,
                                           stride64) -
                     2;
            bmin_y = vol_floor_div_pos_i64(int64_t(std::floor(double(rmin.y))) - cur_min_y,
                                           stride64) -
                     2;
            bmin_z = vol_floor_div_pos_i64(int64_t(std::floor(double(rmin.z))) - cur_min_z,
                                           stride64) -
                     2;
            bmax_x = vol_floor_div_pos_i64(int64_t(std::ceil(double(rmax.x))) - cur_min_x,
                                           stride64) +
                     2;
            bmax_y = vol_floor_div_pos_i64(int64_t(std::ceil(double(rmax.y))) - cur_min_y,
                                           stride64) +
                     2;
            bmax_z = vol_floor_div_pos_i64(int64_t(std::ceil(double(rmax.z))) - cur_min_z,
                                           stride64) +
                     2;
          }
          const int bx0 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmin_x), 0, bdx - 1));
          const int by0 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmin_y), 0, bdy - 1));
          const int bz0 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmin_z), 0, bdz - 1));
          const int bx1 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmax_x), 0, bdx - 1));
          const int by1 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmax_y), 0, bdy - 1));
          const int bz1 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmax_z), 0, bdz - 1));
          for (int bz = bz0; bz <= bz1; bz++) {
            for (int by = by0; by <= by1; by++) {
              for (int bx = bx0; bx <= bx1; bx++) {
                brick_mask[(size_t(bz) * size_t(try_bd.y) + size_t(by)) * size_t(try_bd.x) +
                           size_t(bx)] = 1;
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
            if (vit.isTileValue() && std::isfinite(vit.getValue()) && vit.getValue() > 1e-6f) {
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

      size_t marked_cnt = 0;
      for (uint8_t m : brick_mask) {
        marked_cnt += size_t(m != 0);
      }
      if (marked_cnt > size_t(kMaxAtlasBricks) || marked_cnt > max_bricks_by_bytes) {
        stride64 *= 2;
        continue;
      }

      try {
        cand_bricks.clear();
        cand_bricks.reserve(marked_cnt);
        for (int bz = 0; bz < try_bd.z; bz++) {
          for (int by = 0; by < try_bd.y; by++) {
            for (int bx = 0; bx < try_bd.x; bx++) {
              if (brick_mask[(size_t(bz) * size_t(try_bd.y) + size_t(by)) * size_t(try_bd.x) +
                             size_t(bx)])
              {
                cand_bricks.append(int3(bx, by, bz));
              }
            }
          }
        }
      }
      catch (const std::bad_alloc &) {
        stride64 *= 2;
        continue;
      }

      min_c = try_min;
      stride = try_stride;
      dims = int3(int(dx), int(dy), int(dz));
      bd = try_bd;
      budget_ok = true;
      break;
    }

    if (!budget_ok) {
      std::fprintf(stderr,
                   "EEVEE PT Volume: VDB source exceeded memory/brick budget; skipped.\n");
      return false;
    }

    const float3 obj_vox_sz = float3(
        math::length(ref_idx_to_obj.x.xyz()),
        math::length(ref_idx_to_obj.y.xyz()),
        math::length(ref_idx_to_obj.z.xyz()));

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

    const int cand_cnt = int(cand_bricks.size());
    src->active_brick_coords = std::move(cand_bricks);
    Vector<float> brick_max_vel;
    try {
      src->active_brick_max_dft.resize(cand_cnt, float3(0.0f));
      src->active_brick_sum_f.resize(cand_cnt, 0.0f);
      brick_max_vel.resize(cand_cnt, 0.0f);
      if (smoke_only) {
        src->sparse_atlas_r16.resize(size_t(cand_cnt) * 1728u);
      }
      else {
        src->sparse_atlas.resize(size_t(cand_cnt) * 1728u);
      }
    }
    catch (const std::bad_alloc &) {
      std::fprintf(stderr, "EEVEE PT Volume: out of memory allocating VDB source atlas.\n");
      return false;
    }
    if (src->has_velocity) {
      try {
        src->sparse_vel.resize(size_t(cand_cnt) * 216u);
      }
      catch (const std::bad_alloc &) {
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

    threading::parallel_for(IndexRange(cand_cnt), 4, [&](const IndexRange range) {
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
          const int cz = int(int64_t(min_c.z()) + int64_t(gz) * int64_t(stride));
          const int nz = (stride == 1) ? ((gz >> 3) - bc.z + 1) : 1;
          for (int ly = -2; ly <= 9; ly++) {
            const int gy = std::clamp(bc.y * 8 + ly, 0, dims.y - 1);
            const int cy = int(int64_t(min_c.y()) + int64_t(gy) * int64_t(stride));
            const int ny = (stride == 1) ? ((gy >> 3) - bc.y + 1) : 1;
            for (int lx = -2; lx <= 9; lx++) {
              const int gx = std::clamp(bc.x * 8 + lx, 0, dims.x - 1);
              const int cx = int(int64_t(min_c.x()) + int64_t(gx) * int64_t(stride));
              const int nx = (stride == 1) ? ((gx >> 3) - bc.x + 1) : 1;
              const int ni = nz * 9 + ny * 3 + nx;
              const openvdb::Coord c(cx, cy, cz);

              float d = 0.0f;
              if (fg_d) {
                d = fast_d ? (ld[ni] ? vol_safe_finite_nonneg(ld[ni]->getValue(c)) : 0.0f) :
                             vol_safe_finite_nonneg(acc_d->getValue(c));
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
                    f = lf[ni] ? vol_safe_finite_nonneg(lf[ni]->getValue(c)) : 0.0f;
                  }
                  else {
                    const openvdb::Coord cf = same_xf_f ? c : [&]() {
                      const float3 oc = math::transform_point(ref_to_f, float3(cx, cy, cz));
                      return openvdb::Coord(int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z)));
                    }();
                    f = vol_safe_finite_nonneg(acc_f->getValue(cf));
                  }
                }
                if (fg_t) {
                  if (fast_t) {
                    t = lt[ni] ? vol_safe_finite_nonneg(lt[ni]->getValue(c)) : 0.0f;
                  }
                  else {
                    const openvdb::Coord ct = same_xf_t ? c : [&]() {
                      const float3 oc = math::transform_point(ref_to_t, float3(cx, cy, cz));
                      return openvdb::Coord(int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z)));
                    }();
                    t = vol_safe_finite_nonneg(acc_t->getValue(ct));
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
            const int cz = int(int64_t(min_c.z()) + int64_t(gz) * int64_t(stride));
            const int nz = (stride == 1) ? ((gz >> 3) - bc.z + 1) : 1;
            for (int vy = 0; vy < 6; vy++) {
              const int ly = vy * 2 - 1;
              const int gy = std::clamp(bc.y * 8 + ly, 0, dims.y - 1);
              const int cy = int(int64_t(min_c.y()) + int64_t(gy) * int64_t(stride));
              const int ny = (stride == 1) ? ((gy >> 3) - bc.y + 1) : 1;
              for (int vx = 0; vx < 6; vx++) {
                const int lx = vx * 2 - 1;
                const int gx = std::clamp(bc.x * 8 + lx, 0, dims.x - 1);
                const int cx = int(int64_t(min_c.x()) + int64_t(gx) * int64_t(stride));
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
                vel = vol_safe_finite3(vel);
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
  const float g1 = std::clamp(vol_safe_finite(shader_meta.anisotropy, 0.0f), -0.85f, 0.85f);
  out_rec.scatter_g1 = float4(vol_safe_finite3_nonneg(shader_meta.scatter_rgb), g1);
  out_rec.absorb_g2 = float4(vol_safe_finite3_nonneg(shader_meta.absorb_rgb), g1);
  out_rec.emission_bb = float4(vol_safe_finite3_nonneg(shader_meta.emission_rgb),
                               vol_safe_finite_nonneg(shader_meta.blackbody_intensity));
  const float safe_temp_k = vol_safe_finite_nonneg(shader_meta.temperature_kelvin, 1000.0f);
  const float temp_scale = (cached_entry->max_t > 10.0f) ?
                               1.0f :
                               vol_safe_finite_nonneg(std::max(safe_temp_k * 2.8f, 2800.0f),
                                                      2800.0f);
  out_rec.bb_tint_temp = float4(vol_safe_finite3_nonneg(shader_meta.blackbody_tint, float3(1.0f)),
                                temp_scale);
  const float vel_scale = (cached_entry->has_velocity && cached_entry->max_vel > 1e-6f) ?
                              vol_safe_finite_nonneg(
                                  cached_entry->max_vel / (24.0f * cached_entry->voxel_size)) :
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
  if (node == nullptr || depth > 12) {
    return false;
  }
  if (STREQ(node->idname, "ShaderNodeTexNoise") || STREQ(node->idname, "ShaderNodeTexGradient") ||
      STREQ(node->idname, "ShaderNodeTexWave") || STREQ(node->idname, "ShaderNodeTexVoronoi") ||
      STREQ(node->idname, "ShaderNodeNewGeometry"))
  {
    return true;
  }
  if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
    const bNodeTree *gtree = reinterpret_cast<const bNodeTree *>(node->id);
    for (const bNode &gn : gtree->nodes) {
      if (gn.type_legacy == NODE_GROUP_OUTPUT && proc_has_field(&gn, depth + 1)) {
        return true;
      }
    }
  }
  for (const bNodeSocket &s : node->inputs) {
    if (s.link && proc_has_field(s.link->fromnode, depth + 1)) {
      return true;
    }
  }
  return false;
}

static bool proc_uses_camera_ray(const bNode *node, int depth = 0)
{
  node = proc_unwrap(node);
  if (node == nullptr || depth > 12) {
    return false;
  }
  if (STREQ(node->idname, "ShaderNodeLightPath")) {
    return true;
  }
  if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
    const bNodeTree *gtree = reinterpret_cast<const bNodeTree *>(node->id);
    for (const bNode &gn : gtree->nodes) {
      if (gn.type_legacy == NODE_GROUP_OUTPUT && proc_uses_camera_ray(&gn, depth + 1)) {
        return true;
      }
    }
  }
  for (const bNodeSocket &s : node->inputs) {
    if (s.link && proc_uses_camera_ray(s.link->fromnode, depth + 1)) {
      return true;
    }
  }
  return false;
}

static bool proc_uses_world_pos(const bNode *node, int depth = 0)
{
  node = proc_unwrap(node);
  if (node == nullptr || depth > 12) {
    return false;
  }
  if (STREQ(node->idname, "ShaderNodeNewGeometry")) {
    return true;
  }
  for (const bNodeSocket &s : node->inputs) {
    if (s.link && proc_uses_world_pos(s.link->fromnode, depth + 1)) {
      return true;
    }
  }
  return false;
}

static bool proc_density_is_raw_noise(const bNodeSocket *ds)
{
  if (ds == nullptr || ds->link == nullptr) {
    return false;
  }
  const bNode *src = proc_unwrap(ds->link->fromnode);
  return src != nullptr && STREQ(src->idname, "ShaderNodeTexNoise");
}

static float proc_eval_socket_at(const bNode &node,
                                 const char *name,
                                 float fallback,
                                 float3 p_gen,
                                 float3 p_obj,
                                 float3 p_world,
                                 bool is_camera_ray,
                                 int depth = 0);

static const bNodeSocket *proc_resolve_group_in(const bNodeSocket *sock,
                                                const bNode *parent_group)
{
  if (parent_group == nullptr || sock == nullptr || !sock->link || !sock->link->fromnode ||
      !sock->link->fromsock)
  {
    return sock;
  }
  const bNode *from = proc_unwrap(sock->link->fromnode);
  if (from == nullptr || from->type_legacy != NODE_GROUP_INPUT) {
    return sock;
  }
  const char *idname = sock->link->fromsock->identifier;
  for (const bNodeSocket &gs : parent_group->inputs) {
    if (STREQ(gs.identifier, idname) || STREQ(gs.name, sock->link->fromsock->name)) {
      return &gs;
    }
  }
  return sock;
}

static float proc_eval_socket_ptr(const bNodeSocket *sock,
                                  const char *from_sock_name,
                                  float fallback,
                                  float3 p_gen,
                                  float3 p_obj,
                                  float3 p_world,
                                  bool is_camera_ray,
                                  int depth = 0,
                                  const bNode *parent_group = nullptr);

static float3 proc_rotate_axis_angle(float3 v, float3 axis, float angle)
{
  const float len = math::length(axis);
  if (len <= 1e-6f) {
    return v;
  }
  const float3 k = axis / len;
  const float c = cosf(angle);
  const float s = sinf(angle);
  return v * c + math::cross(k, v) * s + k * (math::dot(k, v) * (1.0f - c));
}

static float3 proc_eval_vec_socket(const bNode &node,
                                   const char *name,
                                   float3 fallback,
                                   float3 p_gen,
                                   float3 p_obj,
                                   float3 p_world,
                                   bool is_camera_ray,
                                   int depth = 0);

static float3 proc_eval_vec(const bNode *node,
                            const char *from_sock_name,
                            float3 p_gen,
                            float3 p_obj,
                            float3 p_world,
                            bool is_camera_ray,
                            int depth = 0)
{
  node = proc_unwrap(node);
  if (node == nullptr || depth > 12) {
    return p_gen;
  }
  if (STREQ(node->idname, "ShaderNodeTexCoord")) {
    if (from_sock_name != nullptr && STREQ(from_sock_name, "Object")) {
      return p_obj;
    }
    return p_gen;
  }
  if (STREQ(node->idname, "ShaderNodeNewGeometry")) {
    return p_world;
  }
  if (STREQ(node->idname, "ShaderNodeMapping")) {
    const bNodeSocket *vs = proc_find_in(*node, "Vector", SOCK_VECTOR);
    float3 v = (vs && vs->link) ?
                   proc_eval_vec(vs->link->fromnode,
                                 vs->link->fromsock ? vs->link->fromsock->name : "",
                                 p_gen,
                                 p_obj,
                                 p_world,
                                 is_camera_ray,
                                 depth + 1) :
                   p_gen;
    const float3 loc = proc_eval_vec_socket(
        *node, "Location", float3(0.0f), p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float3 rot = proc_eval_vec_socket(
        *node, "Rotation", float3(0.0f), p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float3 scl = proc_eval_vec_socket(
        *node, "Scale", float3(1.0f), p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    v = v * scl;
    if (math::length_squared(rot) > 1e-12f) {
      v = proc_rotate_axis_angle(v, float3(1.0f, 0.0f, 0.0f), rot.x);
      v = proc_rotate_axis_angle(v, float3(0.0f, 1.0f, 0.0f), rot.y);
      v = proc_rotate_axis_angle(v, float3(0.0f, 0.0f, 1.0f), rot.z);
    }
    return v + loc;
  }
  if (STREQ(node->idname, "ShaderNodeVectorRotate")) {
    const float3 v_in = proc_eval_vec_socket(
        *node, "Vector", p_gen, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float3 center = proc_eval_vec_socket(
        *node, "Center", float3(0.0f), p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const bool invert = (node->custom2 != 0);
    float3 p = v_in - center;
    switch (node->custom1) {
      case NODE_VECTOR_ROTATE_TYPE_AXIS: {
        const float3 axis = proc_eval_vec_socket(
            *node, "Axis", float3(0.0f, 0.0f, 1.0f), p_gen, p_obj, p_world, is_camera_ray, depth + 1);
        const float angle = proc_eval_socket_at(
            *node, "Angle", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
        p = proc_rotate_axis_angle(p, axis, invert ? -angle : angle);
        break;
      }
      case NODE_VECTOR_ROTATE_TYPE_AXIS_X: {
        const float angle = proc_eval_socket_at(
            *node, "Angle", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
        p = proc_rotate_axis_angle(p, float3(1.0f, 0.0f, 0.0f), invert ? -angle : angle);
        break;
      }
      case NODE_VECTOR_ROTATE_TYPE_AXIS_Y: {
        const float angle = proc_eval_socket_at(
            *node, "Angle", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
        p = proc_rotate_axis_angle(p, float3(0.0f, 1.0f, 0.0f), invert ? -angle : angle);
        break;
      }
      case NODE_VECTOR_ROTATE_TYPE_AXIS_Z: {
        const float angle = proc_eval_socket_at(
            *node, "Angle", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
        p = proc_rotate_axis_angle(p, float3(0.0f, 0.0f, 1.0f), invert ? -angle : angle);
        break;
      }
      case NODE_VECTOR_ROTATE_TYPE_EULER_XYZ: {
        const float3 rot = proc_eval_vec_socket(
            *node, "Rotation", float3(0.0f), p_gen, p_obj, p_world, is_camera_ray, depth + 1);
        if (invert) {
          p = proc_rotate_axis_angle(p, float3(0.0f, 0.0f, 1.0f), -rot.z);
          p = proc_rotate_axis_angle(p, float3(0.0f, 1.0f, 0.0f), -rot.y);
          p = proc_rotate_axis_angle(p, float3(1.0f, 0.0f, 0.0f), -rot.x);
        }
        else {
          p = proc_rotate_axis_angle(p, float3(1.0f, 0.0f, 0.0f), rot.x);
          p = proc_rotate_axis_angle(p, float3(0.0f, 1.0f, 0.0f), rot.y);
          p = proc_rotate_axis_angle(p, float3(0.0f, 0.0f, 1.0f), rot.z);
        }
        break;
      }
      default:
        break;
    }
    return p + center;
  }
  if (STREQ(node->idname, "ShaderNodeVectorMath")) {
    float3 vecs[2] = {float3(0.0f), float3(0.0f)};
    int vi = 0;
    for (const bNodeSocket &s : node->inputs) {
      if (s.type == SOCK_VECTOR && vi < 2) {
        if (s.link) {
          vecs[vi] = proc_eval_vec(s.link->fromnode,
                                   s.link->fromsock ? s.link->fromsock->name : "",
                                   p_gen,
                                   p_obj,
                                   p_world,
                                   is_camera_ray,
                                   depth + 1);
        }
        else if (s.default_value) {
          const float *d = static_cast<const bNodeSocketValueVector *>(s.default_value)->value;
          vecs[vi] = float3(d[0], d[1], d[2]);
        }
        vi++;
      }
    }
    switch (node->custom1) {
      case NODE_VECTOR_MATH_ADD:
        return vecs[0] + vecs[1];
      case NODE_VECTOR_MATH_SUBTRACT:
        return vecs[0] - vecs[1];
      case NODE_VECTOR_MATH_MULTIPLY:
        return vecs[0] * vecs[1];
      case NODE_VECTOR_MATH_SCALE: {
        const float sc = proc_eval_socket_at(
            *node, "Scale", 1.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
        return vecs[0] * sc;
      }
      case NODE_VECTOR_MATH_NORMALIZE:
        return math::length_squared(vecs[0]) > 1e-12f ? math::normalize(vecs[0]) : float3(0.0f);
      default:
        return vecs[0];
    }
  }
  return p_gen;
}

static float3 proc_eval_vec_socket(const bNode &node,
                                   const char *name,
                                   float3 fallback,
                                   float3 p_gen,
                                   float3 p_obj,
                                   float3 p_world,
                                   bool is_camera_ray,
                                   int depth)
{
  const bNodeSocket *s = proc_find_in(node, name, SOCK_VECTOR);
  if (s == nullptr) {
    return fallback;
  }
  if (s->link) {
    return proc_eval_vec(s->link->fromnode,
                         s->link->fromsock ? s->link->fromsock->name : "",
                         p_gen,
                         p_obj,
                         p_world,
                         is_camera_ray,
                         depth);
  }
  if (s->default_value) {
    const float *d = static_cast<const bNodeSocketValueVector *>(s->default_value)->value;
    return float3(d[0], d[1], d[2]);
  }
  return fallback;
}

static float proc_eval_socket_ptr(const bNodeSocket *sock,
                                  const char * /*from_sock_name*/,
                                  float fallback,
                                  float3 p_gen,
                                  float3 p_obj,
                                  float3 p_world,
                                  bool is_camera_ray,
                                  int depth,
                                  const bNode *parent_group)
{
  if (sock == nullptr) {
    return fallback;
  }
  if (sock->link == nullptr) {
    if (sock->type == SOCK_FLOAT && sock->default_value) {
      return static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value;
    }
    if (sock->type == SOCK_BOOLEAN && sock->default_value) {
      return static_cast<const bNodeSocketValueBoolean *>(sock->default_value)->value ? 1.0f : 0.0f;
    }
    return fallback;
  }
  const bNode *src = proc_unwrap(sock->link->fromnode);
  const char *out_name = sock->link->fromsock ? sock->link->fromsock->name : "";
  if (src == nullptr || depth > 12) {
    return fallback;
  }
  if (src->type_legacy == NODE_GROUP_INPUT) {
    const bNodeSocket *resolved = proc_resolve_group_in(sock, parent_group);
    if (resolved != sock) {
      return proc_eval_socket_ptr(
          resolved, "", fallback, p_gen, p_obj, p_world, is_camera_ray, depth + 1, nullptr);
    }
    return fallback;
  }
  if (src->type_legacy == NODE_GROUP && src->id != nullptr) {
    const bNodeTree *gtree = reinterpret_cast<const bNodeTree *>(src->id);
    const bNode *gout = nullptr;
    for (const bNode &gn : gtree->nodes) {
      if (gn.type_legacy == NODE_GROUP_OUTPUT) {
        if (gn.flag & NODE_DO_OUTPUT) {
          gout = &gn;
          break;
        }
        if (gout == nullptr) {
          gout = &gn;
        }
      }
    }
    if (gout != nullptr) {
      const char *out_id = sock->link->fromsock ? sock->link->fromsock->identifier : out_name;
      for (const bNodeSocket &in : gout->inputs) {
        if (STREQ(in.identifier, out_id) || STREQ(in.name, out_name)) {
          return proc_eval_socket_ptr(
              &in, "", fallback, p_gen, p_obj, p_world, is_camera_ray, depth + 1, src);
        }
      }
    }
    return fallback;
  }
  if (STREQ(src->idname, "ShaderNodeTexImage")) {
    return 0.5f;
  }
  if (STREQ(src->idname, "ShaderNodeValue")) {
    for (const bNodeSocket &o : src->outputs) {
      if (o.type == SOCK_FLOAT && o.default_value) {
        return static_cast<const bNodeSocketValueFloat *>(o.default_value)->value;
      }
    }
  }
  if (STREQ(src->idname, "ShaderNodeLightPath")) {
    if (STREQ(out_name, "Is Camera Ray")) {
      return is_camera_ray ? 1.0f : 0.0f;
    }
    return 0.0f;
  }
  if (STREQ(src->idname, "ShaderNodeSeparateXYZ")) {
    const float3 v = proc_eval_vec_socket(
        *src, "Vector", p_gen, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    if (STREQ(out_name, "Y")) {
      return v.y;
    }
    if (STREQ(out_name, "Z")) {
      return v.z;
    }
    return v.x;
  }
  if (STREQ(src->idname, "ShaderNodeVectorMath")) {
    float3 vecs[2] = {float3(0.0f), float3(0.0f)};
    int vi = 0;
    for (const bNodeSocket &s : src->inputs) {
      if (s.type == SOCK_VECTOR && vi < 2) {
        if (s.link) {
          vecs[vi] = proc_eval_vec(s.link->fromnode,
                                   s.link->fromsock ? s.link->fromsock->name : "",
                                   p_gen,
                                   p_obj,
                                   p_world,
                                   is_camera_ray,
                                   depth + 1);
        }
        else if (s.default_value) {
          const float *d = static_cast<const bNodeSocketValueVector *>(s.default_value)->value;
          vecs[vi] = float3(d[0], d[1], d[2]);
        }
        vi++;
      }
    }
    if (src->custom1 == NODE_VECTOR_MATH_DOT_PRODUCT) {
      return math::dot(vecs[0], vecs[1]);
    }
    if (src->custom1 == NODE_VECTOR_MATH_LENGTH) {
      return math::length(vecs[0]);
    }
    if (src->custom1 == NODE_VECTOR_MATH_DISTANCE) {
      return math::distance(vecs[0], vecs[1]);
    }
  }
  if (STREQ(src->idname, "ShaderNodeTexNoise")) {
    const float3 coord = proc_eval_vec_socket(
        *src, "Vector", p_gen, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float scl = proc_eval_socket_at(
        *src, "Scale", 5.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float det = proc_eval_socket_at(
        *src, "Detail", 2.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float rgh = proc_eval_socket_at(
        *src, "Roughness", 0.5f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float lac = proc_eval_socket_at(
        *src, "Lacunarity", 2.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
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
        proc_eval_socket_at(*src, "Fac", 0.5f, p_gen, p_obj, p_world, is_camera_ray, depth + 1),
        0.0f,
        1.0f);
    const ColorBand *coba = static_cast<const ColorBand *>(src->storage);
    if (coba->tot <= 0) {
      return fac;
    }
    const bool want_alpha = STREQ(out_name, "Alpha");
    auto eval_stop = [&](const CBData &c) {
      return want_alpha ? c.a : (0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b);
    };
    if (fac <= coba->data[0].pos) {
      return eval_stop(coba->data[0]);
    }
    for (int i = 1; i < coba->tot; i++) {
      if (fac <= coba->data[i].pos) {
        const CBData &a = coba->data[i - 1];
        const CBData &b = coba->data[i];
        const float t = (fac - a.pos) / std::max(b.pos - a.pos, 1e-6f);
        const float la = eval_stop(a);
        const float lb = eval_stop(b);
        return la + t * (lb - la);
      }
    }
    return eval_stop(coba->data[coba->tot - 1]);
  }
  if (STREQ(src->idname, "ShaderNodeMapRange")) {
    const float v = proc_eval_socket_at(
        *src, "Value", 0.5f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float f0 = proc_eval_socket_at(
        *src, "From Min", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float f1 = proc_eval_socket_at(
        *src, "From Max", 1.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float t0 = proc_eval_socket_at(
        *src, "To Min", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float t1 = proc_eval_socket_at(
        *src, "To Max", 1.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float raw_u = (v - f0) / ((fabsf(f1 - f0) > 1e-6f) ? (f1 - f0) : 1.0f);
    const float u = (src->custom2 != 0) ? std::clamp(raw_u, 0.0f, 1.0f) : raw_u;
    return t0 + u * (t1 - t0);
  }
  if (STREQ(src->idname, "ShaderNodeClamp")) {
    const float v = proc_eval_socket_at(
        *src, "Value", 0.5f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float mn = proc_eval_socket_at(
        *src, "Min", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    const float mx = proc_eval_socket_at(
        *src, "Max", 1.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1);
    return std::clamp(v, std::min(mn, mx), std::max(mn, mx));
  }
  if (STREQ(src->idname, "ShaderNodeMix")) {
    const NodeShaderMix *data = static_cast<const NodeShaderMix *>(src->storage);
    const bNodeSocket *fac_sock = proc_find_in(*src, "Factor", SOCK_FLOAT);
    float fac = proc_eval_socket_ptr(
        fac_sock, "", 0.5f, p_gen, p_obj, p_world, is_camera_ray, depth + 1, parent_group);
    if (data == nullptr || data->clamp_factor != 0) {
      fac = std::clamp(fac, 0.0f, 1.0f);
    }
    const bNodeSocket *a_sock = proc_find_in(*src, "A", SOCK_FLOAT);
    const bNodeSocket *b_sock = proc_find_in(*src, "B", SOCK_FLOAT);
    const float a = proc_eval_socket_ptr(
        a_sock, "", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1, parent_group);
    const float b = proc_eval_socket_ptr(
        b_sock, "", 0.0f, p_gen, p_obj, p_world, is_camera_ray, depth + 1, parent_group);
    float res = a + (b - a) * fac;
    if (data != nullptr && data->clamp_result != 0) {
      res = std::clamp(res, 0.0f, 1.0f);
    }
    return res;
  }
  if (STREQ(src->idname, "ShaderNodeMath")) {
    float vals[3] = {0.5f, 0.5f, 0.5f};
    int vi = 0;
    for (const bNodeSocket &s : src->inputs) {
      if (s.type == SOCK_FLOAT && vi < 3) {
        vals[vi] = proc_eval_socket_ptr(
            &s, "", 0.5f, p_gen, p_obj, p_world, is_camera_ray, depth + 1, parent_group);
        vi++;
      }
    }
    float res = vals[0];
    switch (src->custom1) {
      case NODE_MATH_ADD:
        res = vals[0] + vals[1];
        break;
      case NODE_MATH_SUBTRACT:
        res = vals[0] - vals[1];
        break;
      case NODE_MATH_MULTIPLY:
        res = vals[0] * vals[1];
        break;
      case NODE_MATH_DIVIDE:
        res = (fabsf(vals[1]) > 1e-6f) ? (vals[0] / vals[1]) : 0.0f;
        break;
      case NODE_MATH_POWER:
        res = powf(std::max(vals[0], 0.0f), vals[1]);
        break;
      case NODE_MATH_MINIMUM:
        res = std::min(vals[0], vals[1]);
        break;
      case NODE_MATH_MAXIMUM:
        res = std::max(vals[0], vals[1]);
        break;
      case NODE_MATH_MULTIPLY_ADD:
        res = vals[0] * vals[1] + vals[2];
        break;
      case NODE_MATH_ABSOLUTE:
        res = fabsf(vals[0]);
        break;
      case NODE_MATH_LESS_THAN:
        res = (vals[0] < vals[1]) ? 1.0f : 0.0f;
        break;
      case NODE_MATH_GREATER_THAN:
        res = (vals[0] > vals[1]) ? 1.0f : 0.0f;
        break;
      case NODE_MATH_SQRT:
        res = (vals[0] > 0.0f) ? sqrtf(vals[0]) : 0.0f;
        break;
      case NODE_MATH_EXPONENT:
        res = expf(std::clamp(vals[0], -20.0f, 20.0f));
        break;
      default:
        res = vals[0];
        break;
    }
    if ((src->custom2 & SHD_MATH_CLAMP) != 0) {
      res = std::clamp(res, 0.0f, 1.0f);
    }
    return res;
  }
  return fallback;
}

static float proc_eval_socket_at(const bNode &node,
                                 const char *name,
                                 float fallback,
                                 float3 p_gen,
                                 float3 p_obj,
                                 float3 p_world,
                                 bool is_camera_ray,
                                 int depth)
{
  const bNodeSocket *sock = proc_find_in(node, name, SOCK_FLOAT);
  return proc_eval_socket_ptr(sock, "", fallback, p_gen, p_obj, p_world, is_camera_ray, depth);
}

}  // namespace

static void proc_collect_vol_nodes(const bNode *node,
                                 Vector<const bNode *> &dens_nodes,
                                 Vector<const bNode *> &em_nodes,
                                 int depth = 0)
{
  node = proc_unwrap(node);
  if (node == nullptr || depth > 8) {
    return;
  }
  if (STREQ(node->idname, "ShaderNodeAddShader") || STREQ(node->idname, "ShaderNodeMixShader")) {
    for (const bNodeSocket &s : node->inputs) {
      if (s.type == SOCK_SHADER && s.link && s.link->fromnode) {
        proc_collect_vol_nodes(s.link->fromnode, dens_nodes, em_nodes, depth + 1);
      }
    }
    return;
  }
  if (STREQ(node->idname, "ShaderNodeVolumePrincipled") ||
      STREQ(node->idname, "ShaderNodeVolumeScatter") ||
      STREQ(node->idname, "ShaderNodeVolumeAbsorption"))
  {
    dens_nodes.append(node);
  }
  if (STREQ(node->idname, "ShaderNodeVolumePrincipled") ||
      STREQ(node->idname, "ShaderNodeEmission"))
  {
    em_nodes.append(node);
  }
}

bool PTVolumeSubsystem::has_procedural_field(const bNode *volume_node)
{
  return proc_has_field(proc_unwrap(volume_node));
}

bool PTVolumeSubsystem::uses_camera_ray_emission(const bNode *volume_node)
{
  return proc_uses_camera_ray(proc_unwrap(volume_node));
}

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
  if (!std::isfinite(local_min.x) || !std::isfinite(local_min.y) || !std::isfinite(local_min.z) ||
      !std::isfinite(local_max.x) || !std::isfinite(local_max.y) || !std::isfinite(local_max.z))
  {
    return false;
  }
  const float3 span = math::max(local_max - local_min, float3(1e-3f));
  const float max_s = math::max(span.x, math::max(span.y, span.z));
  if (!std::isfinite(max_s) || max_s <= 0.0f) {
    return false;
  }
  const int3 dims(std::clamp(int(std::round(64.0f * span.x / max_s)), 16, 64),
                  std::clamp(int(std::round(64.0f * span.y / max_s)), 16, 64),
                  std::clamp(int(std::round(64.0f * span.z / max_s)), 16, 64));
  const size_t total = size_t(dims.x) * size_t(dims.y) * size_t(dims.z);
  out_cpu.dims = dims;
  try {
    out_cpu.density.resize(total, 0.0f);
    out_cpu.flame.resize(total, 0.0f);
    out_cpu.temperature.resize(total, 0.0f);
    out_cpu.soot.resize(total, 0.0f);
  }
  catch (const std::bad_alloc &) {
    return false;
  }
  out_cpu.voxel_size = max_s / 64.0f;

  Vector<const bNode *> dens_nodes;
  Vector<const bNode *> em_nodes;
  proc_collect_vol_nodes(vn, dens_nodes, em_nodes);
  const bool is_composite = (STREQ(vn->idname, "ShaderNodeAddShader") ||
                             STREQ(vn->idname, "ShaderNodeMixShader"));
  const bool has_unlinked_dens =
      (math::reduce_max(shader_meta.scatter_rgb + shader_meta.absorb_rgb) > 1e-6f);

  bool any_dens_linked = false;
  bool dens_raw_noise = false;
  for (const bNode *dn : dens_nodes) {
    const bNodeSocket *ds = proc_find_in(*dn, "Density", SOCK_FLOAT);
    if (ds && ds->link != nullptr) {
      any_dens_linked = true;
      if (dens_nodes.size() == 1 && proc_density_is_raw_noise(ds)) {
        dens_raw_noise = true;
      }
    }
  }
  bool any_em_linked = false;
  bool em_uses_cam = false;
  for (const bNode *en : em_nodes) {
    const char *ename = STREQ(en->idname, "ShaderNodeEmission") ? "Strength" : "Emission Strength";
    const bNodeSocket *es = proc_find_in(*en, ename, SOCK_FLOAT);
    if (es && es->link != nullptr) {
      any_em_linked = true;
      if (proc_uses_camera_ray(es->link->fromnode)) {
        em_uses_cam = true;
      }
    }
  }
  std::atomic<bool> em_any_non_cam{false};

  threading::parallel_for(IndexRange(dims.z), 1, [&](const IndexRange z_range) {
    for (const int z : z_range) {
      for (int y = 0; y < dims.y; y++) {
        for (int x = 0; x < dims.x; x++) {
          const float3 p_gen((float(x) + 0.5f) / float(dims.x),
                             (float(y) + 0.5f) / float(dims.y),
                             (float(z) + 0.5f) / float(dims.z));
          const float3 p_obj = local_min + p_gen * span;
          const float3 p_world = math::transform_point(object_to_world, p_obj);
          const size_t idx = (size_t(z) * size_t(dims.y) + size_t(y)) * size_t(dims.x) + size_t(x);
          if (any_dens_linked) {
            float d_sum = 0.0f;
            for (const bNode *dn : dens_nodes) {
              const float d = vol_safe_finite_nonneg(
                  proc_eval_socket_at(*dn, "Density", 0.0f, p_gen, p_obj, p_world, true));
              d_sum += dens_raw_noise ? std::max((d - 0.38f) * 4.0f, 0.0f) : d;
            }
            out_cpu.density[idx] = d_sum;
          }
          else {
            out_cpu.density[idx] = has_unlinked_dens ? 1.0f : 0.0f;
          }
          if (any_em_linked) {
            float fl_sum = 0.0f;
            float fl_nc_sum = 0.0f;
            for (const bNode *en : em_nodes) {
              const char *ename = STREQ(en->idname, "ShaderNodeEmission") ? "Strength" :
                                                                            "Emission Strength";
              const bNodeSocket *es = proc_find_in(*en, ename, SOCK_FLOAT);
              const bool es_linked = (es && es->link != nullptr);
              const float fl = vol_safe_finite_nonneg(
                  proc_eval_socket_at(*en, ename, 0.0f, p_gen, p_obj, p_world, true));
              fl_sum += (is_composite && es_linked) ? std::min(fl, 0.01f) : fl;
              if (em_uses_cam && fl > 1e-6f && !em_any_non_cam.load(std::memory_order_relaxed)) {
                fl_nc_sum += vol_safe_finite_nonneg(
                    proc_eval_socket_at(*en, ename, 0.0f, p_gen, p_obj, p_world, false));
              }
            }
            out_cpu.flame[idx] = fl_sum;
            out_cpu.temperature[idx] = fl_sum;
            if (em_uses_cam && fl_nc_sum > 1e-6f) {
              em_any_non_cam.store(true, std::memory_order_relaxed);
            }
          }
        }
      }
    }
  });
  const bool em_linked = any_em_linked;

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
  const float g1 = std::clamp(vol_safe_finite(shader_meta.anisotropy, 0.0f), -0.85f, 0.85f);
  out_rec.scatter_g1 = float4(vol_safe_finite3_nonneg(shader_meta.scatter_rgb), g1);
  out_rec.absorb_g2 = float4(vol_safe_finite3_nonneg(shader_meta.absorb_rgb), g1);
  out_rec.emission_bb = float4(vol_safe_finite3_nonneg(shader_meta.emission_rgb),
                               vol_safe_finite_nonneg(shader_meta.blackbody_intensity));
  const float safe_temp_k = vol_safe_finite_nonneg(shader_meta.temperature_kelvin, 1000.0f);
  out_rec.bb_tint_temp = float4(
      vol_safe_finite3_nonneg(shader_meta.blackbody_tint, float3(1.0f)),
      vol_safe_finite_nonneg(std::max(safe_temp_k * 2.8f, 2800.0f), 2800.0f));
  out_rec.phase_soot = float4(0.0f, 0.35f, 0.0f, 0.0f);
  if (em_linked) {
    out_rec.link_pad.z = PT_VDB_FLAG_EMIT_USE_FLAME;
    if (em_uses_cam && !em_any_non_cam.load(std::memory_order_relaxed)) {
      out_rec.link_pad.z |= PT_VDB_FLAG_EMIT_CAMERA_ONLY;
    }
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
  h = vol_hash_bytes(h, &node->custom2, sizeof(node->custom2));
  if (STREQ(node->idname, "ShaderNodeMix") && node->storage != nullptr) {
    const NodeShaderMix *data = static_cast<const NodeShaderMix *>(node->storage);
    h = vol_hash_bytes(h, &data->data_type, sizeof(data->data_type));
    h = vol_hash_bytes(h, &data->clamp_factor, sizeof(data->clamp_factor));
    h = vol_hash_bytes(h, &data->clamp_result, sizeof(data->clamp_result));
  }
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
  if (!std::isfinite(local_min.x) || !std::isfinite(local_min.y) || !std::isfinite(local_min.z) ||
      !std::isfinite(local_max.x) || !std::isfinite(local_max.y) || !std::isfinite(local_max.z) ||
      std::fabs(local_min.x) > kMaxMeshVolumeCoord ||
      std::fabs(local_min.y) > kMaxMeshVolumeCoord ||
      std::fabs(local_min.z) > kMaxMeshVolumeCoord ||
      std::fabs(local_max.x) > kMaxMeshVolumeCoord ||
      std::fabs(local_max.y) > kMaxMeshVolumeCoord ||
      std::fabs(local_max.z) > kMaxMeshVolumeCoord)
  {
    std::fprintf(stderr, "EEVEE PT Volume: mesh volume bounds non-finite or excessive; skipped.\n");
    return false;
  }
  const float3 prelim_span = math::max(local_max - local_min, float3(0.0f));
  const float prelim_max_span = math::max(prelim_span.x, math::max(prelim_span.y, prelim_span.z));
  if (!std::isfinite(prelim_max_span) || prelim_max_span <= 1e-6f ||
      prelim_max_span > 2.0f * kMaxMeshVolumeCoord)
  {
    return false;
  }

  Vector<const bNode *> dens_nodes;
  Vector<const bNode *> em_nodes;
  if (has_proc) {
    proc_collect_vol_nodes(vn, dens_nodes, em_nodes);
  }
  const bool is_composite = (STREQ(vn->idname, "ShaderNodeAddShader") ||
                             STREQ(vn->idname, "ShaderNodeMixShader"));
  bool dens_linked = false;
  bool dens_raw_noise = false;
  for (const bNode *dn : dens_nodes) {
    const bNodeSocket *ds = proc_find_in(*dn, "Density", SOCK_FLOAT);
    if (ds && ds->link != nullptr) {
      dens_linked = true;
      if (dens_nodes.size() == 1 && proc_density_is_raw_noise(ds)) {
        dens_raw_noise = true;
      }
    }
  }
  bool em_linked = false;
  bool em_uses_cam = false;
  for (const bNode *en : em_nodes) {
    const char *ename = STREQ(en->idname, "ShaderNodeEmission") ? "Strength" :
                                                                  "Emission Strength";
    const bNodeSocket *es = proc_find_in(*en, ename, SOCK_FLOAT);
    if (es && es->link != nullptr) {
      em_linked = true;
      if (proc_uses_camera_ray(es->link->fromnode)) {
        em_uses_cam = true;
      }
    }
  }
  const bool has_unlinked_dens =
      (math::reduce_max(shader_meta.scatter_rgb + shader_meta.absorb_rgb) > 1e-6f);

  uint64_t proc_hash = 14695981039346656037ULL;
  if (has_proc) {
    const uint8_t flags = (dens_linked ? 1u : 0u) | (em_linked ? 2u : 0u) |
                          (has_unlinked_dens ? 4u : 0u) | (is_composite ? 8u : 0u);
    proc_hash = vol_hash_bytes(proc_hash, &flags, sizeof(flags));
    bool uses_world_pos = false;
    for (const bNode *dn : dens_nodes) {
      const bNodeSocket *ds = proc_find_in(*dn, "Density", SOCK_FLOAT);
      if (ds && ds->link != nullptr) {
        proc_hash = proc_hash_node(ds->link->fromnode, proc_hash, 0);
        if (proc_uses_world_pos(ds->link->fromnode)) {
          uses_world_pos = true;
        }
      }
    }
    for (const bNode *en : em_nodes) {
      const char *ename = STREQ(en->idname, "ShaderNodeEmission") ? "Strength" :
                                                                    "Emission Strength";
      const bNodeSocket *es = proc_find_in(*en, ename, SOCK_FLOAT);
      if (es && es->link != nullptr) {
        proc_hash = proc_hash_node(es->link->fromnode, proc_hash, 0);
        if (proc_uses_world_pos(es->link->fromnode)) {
          uses_world_pos = true;
        }
      }
    }
    if (uses_world_pos) {
      proc_hash = vol_hash_bytes(proc_hash, object_to_world.base_ptr(), sizeof(float) * 16);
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

    for (const float3 &p : positions) {
      if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
          std::fabs(p.x) > kMaxMeshVolumeCoord || std::fabs(p.y) > kMaxMeshVolumeCoord ||
          std::fabs(p.z) > kMaxMeshVolumeCoord)
      {
        std::fprintf(stderr,
                     "EEVEE PT Volume: mesh volume vertex non-finite or excessive; skipped.\n");
        return false;
      }
    }

    const float3 span = math::max(local_max - local_min, float3(1e-4f));
    const float max_span = math::max(span.x, math::max(span.y, span.z));
    if (!std::isfinite(max_span) || max_span <= 1e-6f || max_span > 2.0f * kMaxMeshVolumeCoord) {
      return false;
    }
    const float target_res = has_proc ? 64.0f : 112.0f;
    const float base_voxel_size = std::max(max_span / target_res, 1e-4f);

    openvdb::FloatGrid::Ptr fg_d;
    try {
      MeshToVdbAdapter adapter(positions, corner_verts, corner_tris, 1.0f / base_voxel_size);
      openvdb::math::Transform::Ptr xform =
          openvdb::math::Transform::createLinearTransform(base_voxel_size);
      fg_d = openvdb::tools::meshToVolume<openvdb::FloatGrid>(adapter, *xform, 1.0f, 1.5f);
      if (!fg_d) {
        return false;
      }
      openvdb::tools::sdfToFogVolume(*fg_d);
    }
    catch (...) {
      std::fprintf(stderr, "EEVEE PT Volume: meshToVolume failed or ran out of memory; skipped.\n");
      return false;
    }

    openvdb::CoordBBox coordbbox;
    fg_d->tree().evalActiveVoxelBoundingBox(coordbbox);
    if (coordbbox.empty()) {
      return false;
    }

    const openvdb::Coord orig_min = coordbbox.min();
    const openvdb::Coord max_c = coordbbox.max();
    const int64_t raw_span_x = int64_t(max_c.x()) - int64_t(orig_min.x()) + 1;
    const int64_t raw_span_y = int64_t(max_c.y()) - int64_t(orig_min.y()) + 1;
    const int64_t raw_span_z = int64_t(max_c.z()) - int64_t(orig_min.z()) + 1;
    if (raw_span_x <= 0 || raw_span_y <= 0 || raw_span_z <= 0 ||
        raw_span_x > kMaxVdbCoordSpan || raw_span_y > kMaxVdbCoordSpan ||
        raw_span_z > kMaxVdbCoordSpan)
    {
      return false;
    }
    const int64_t raw_max_axis = std::max(raw_span_x, std::max(raw_span_y, raw_span_z));
    const bool smoke_only = !(has_proc && em_linked);
    const size_t bytes_per_brick = 1728u * (smoke_only ? 2u : 8u);
    const size_t max_bricks_by_bytes = kMaxSourceAtlasBytes / bytes_per_brick;

    int64_t stride64 = std::max<int64_t>(1, (raw_max_axis + 255) / 256);
    openvdb::Coord min_c = orig_min;
    int stride = 1;
    int3 dims(1);
    int3 bd(1);
    Vector<int3> cand_bricks;
    bool budget_ok = false;

    for (int attempt = 0; attempt < 8; attempt++) {
      if (stride64 <= 0 || stride64 > int64_t(INT32_MAX / 2)) {
        break;
      }
      const int64_t cur_min_x = (stride64 == 1) ? (vol_floor_div8_i64(orig_min.x()) * 8) :
                                                  int64_t(orig_min.x());
      const int64_t cur_min_y = (stride64 == 1) ? (vol_floor_div8_i64(orig_min.y()) * 8) :
                                                  int64_t(orig_min.y());
      const int64_t cur_min_z = (stride64 == 1) ? (vol_floor_div8_i64(orig_min.z()) * 8) :
                                                  int64_t(orig_min.z());
      if (cur_min_x < int64_t(INT32_MIN) || cur_min_x > int64_t(INT32_MAX) ||
          cur_min_y < int64_t(INT32_MIN) || cur_min_y > int64_t(INT32_MAX) ||
          cur_min_z < int64_t(INT32_MIN) || cur_min_z > int64_t(INT32_MAX))
      {
        break;
      }
      const int64_t rdx = int64_t(max_c.x()) - cur_min_x + 1;
      const int64_t rdy = int64_t(max_c.y()) - cur_min_y + 1;
      const int64_t rdz = int64_t(max_c.z()) - cur_min_z + 1;
      if (rdx <= 0 || rdy <= 0 || rdz <= 0) {
        break;
      }
      const int64_t dx = std::max<int64_t>(1, (rdx + stride64 - 1) / stride64);
      const int64_t dy = std::max<int64_t>(1, (rdy + stride64 - 1) / stride64);
      const int64_t dz = std::max<int64_t>(1, (rdz + stride64 - 1) / stride64);
      const int64_t bdx = (dx + 7) / 8;
      const int64_t bdy = (dy + 7) / 8;
      const int64_t bdz = (dz + 7) / 8;
      if (bdx <= 0 || bdy <= 0 || bdz <= 0 || bdx > 4096 || bdy > 4096 || bdz > 4096) {
        stride64 *= 2;
        continue;
      }
      const uint64_t total_bricks_u64 = uint64_t(bdx) * uint64_t(bdy) * uint64_t(bdz);
      if (total_bricks_u64 == 0 || total_bricks_u64 > uint64_t(kMaxBrickMaskEntries)) {
        stride64 *= 2;
        continue;
      }

      Vector<uint8_t> brick_mask;
      try {
        brick_mask.resize(size_t(total_bricks_u64), 0);
      }
      catch (const std::bad_alloc &) {
        stride64 *= 2;
        continue;
      }

      auto mark_bbox = [&](const openvdb::CoordBBox &lbb) {
        const int64_t bmin_x = vol_floor_div_pos_i64(int64_t(lbb.min().x()) - cur_min_x, stride64) - 2;
        const int64_t bmin_y = vol_floor_div_pos_i64(int64_t(lbb.min().y()) - cur_min_y, stride64) - 2;
        const int64_t bmin_z = vol_floor_div_pos_i64(int64_t(lbb.min().z()) - cur_min_z, stride64) - 2;
        const int64_t bmax_x = vol_floor_div_pos_i64(int64_t(lbb.max().x()) - cur_min_x, stride64) + 2;
        const int64_t bmax_y = vol_floor_div_pos_i64(int64_t(lbb.max().y()) - cur_min_y, stride64) + 2;
        const int64_t bmax_z = vol_floor_div_pos_i64(int64_t(lbb.max().z()) - cur_min_z, stride64) + 2;
        const int bx0 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmin_x), 0, bdx - 1));
        const int by0 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmin_y), 0, bdy - 1));
        const int bz0 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmin_z), 0, bdz - 1));
        const int bx1 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmax_x), 0, bdx - 1));
        const int by1 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmax_y), 0, bdy - 1));
        const int bz1 = int(std::clamp<int64_t>(vol_floor_div8_i64(bmax_z), 0, bdz - 1));
        for (int bz = bz0; bz <= bz1; bz++) {
          for (int by = by0; by <= by1; by++) {
            for (int bx = bx0; bx <= bx1; bx++) {
              brick_mask[(size_t(bz) * size_t(bdy) + size_t(by)) * size_t(bdx) + size_t(bx)] = 1;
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
          if (vit.isTileValue() && std::isfinite(vit.getValue()) && vit.getValue() > 1e-6f) {
            openvdb::CoordBBox tb;
            vit.getBoundingBox(tb);
            mark_bbox(tb);
          }
        }
      }

      size_t marked_cnt = 0;
      for (uint8_t m : brick_mask) {
        marked_cnt += size_t(m != 0);
      }
      if (marked_cnt > size_t(kMaxAtlasBricks) || marked_cnt > max_bricks_by_bytes) {
        stride64 *= 2;
        continue;
      }

      try {
        cand_bricks.clear();
        cand_bricks.reserve(marked_cnt);
        for (int bz = 0; bz < int(bdz); bz++) {
          for (int by = 0; by < int(bdy); by++) {
            for (int bx = 0; bx < int(bdx); bx++) {
              if (brick_mask[(size_t(bz) * size_t(bdy) + size_t(by)) * size_t(bdx) + size_t(bx)]) {
                cand_bricks.append(int3(bx, by, bz));
              }
            }
          }
        }
      }
      catch (const std::bad_alloc &) {
        stride64 *= 2;
        continue;
      }

      min_c = openvdb::Coord(int(cur_min_x), int(cur_min_y), int(cur_min_z));
      stride = int(stride64);
      dims = int3(int(dx), int(dy), int(dz));
      bd = int3(int(bdx), int(bdy), int(bdz));
      budget_ok = true;
      break;
    }

    if (!budget_ok) {
      std::fprintf(stderr,
                   "EEVEE PT Volume: mesh volume exceeded memory/brick budget; skipped.\n");
      return false;
    }

    const int cand_cnt = int(cand_bricks.size());
    const float voxel_size = base_voxel_size * float(stride);
    auto src = std::make_shared<CachedVdbSource>();
    src->source_uid = next_source_uid_++;
    src->is_mesh_volume = true;
    src->mesh_pos_ptr = positions.data();
    src->mesh_tris_ptr = corner_tris.data();
    src->mesh_vert_count = size_t(positions.size());
    src->mesh_tri_count = size_t(corner_tris.size());
    src->mesh_lmin = local_min;
    src->mesh_lmax = local_max;
    std::atomic<bool> em_any_non_cam{false};
    src->proc_hash = proc_hash;
    src->proc_em_linked = (has_proc && em_linked);
    src->proc_em_camera_only = false;
    src->dims = dims;
    src->brick_dims = bd;
    src->voxel_size = voxel_size;
    src->smoke_only = smoke_only;
    src->has_velocity = false;
    src->active_brick_coords = std::move(cand_bricks);

    try {
      src->active_brick_max_dft.resize(cand_cnt, float3(0.0f));
      src->active_brick_sum_f.resize(cand_cnt, 0.0f);
      if (smoke_only) {
        src->sparse_atlas_r16.resize(size_t(cand_cnt) * 1728u);
      }
      else {
        src->sparse_atlas.resize(size_t(cand_cnt) * 1728u);
      }
    }
    catch (const std::bad_alloc &) {
      std::fprintf(stderr, "EEVEE PT Volume: out of memory allocating mesh volume atlas.\n");
      return false;
    }

    threading::parallel_for(IndexRange(cand_cnt), 4, [&](const IndexRange range) {
      openvdb::FloatGrid::ConstAccessor acc_d = fg_d->getConstAccessor();
      for (const int ci : range) {
        const int3 bc = src->active_brick_coords[ci];
        uint16_t *dst_r16 = smoke_only ? (src->sparse_atlas_r16.data() + size_t(ci) * 1728u) :
                                         nullptr;
        VolHalf4 *dst = smoke_only ? nullptr : (src->sparse_atlas.data() + size_t(ci) * 1728u);
        float md = 0.0f, mf = 0.0f, mt = 0.0f, sum_f = 0.0f;

        for (int lz = -2; lz <= 9; lz++) {
          const int gz = std::clamp(bc.z * 8 + lz, 0, dims.z - 1);
          const int cz = int(int64_t(min_c.z()) + int64_t(gz) * int64_t(stride));
          for (int ly = -2; ly <= 9; ly++) {
            const int gy = std::clamp(bc.y * 8 + ly, 0, dims.y - 1);
            const int cy = int(int64_t(min_c.y()) + int64_t(gy) * int64_t(stride));
            for (int lx = -2; lx <= 9; lx++) {
              const int gx = std::clamp(bc.x * 8 + lx, 0, dims.x - 1);
              const int cx = int(int64_t(min_c.x()) + int64_t(gx) * int64_t(stride));
              const openvdb::Coord c(cx, cy, cz);
              const float occ = vol_safe_finite_nonneg(acc_d.getValue(c));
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
                  const float3 p_obj = float3(float(cx), float(cy), float(cz)) * base_voxel_size;
                  const float3 p_gen = math::clamp(
                      (p_obj - local_min) / span, float3(0.0f), float3(1.0f));
                  const float3 p_world = math::transform_point(object_to_world, p_obj);
                  if (dens_linked) {
                    float d_sum = 0.0f;
                    for (const bNode *dn : dens_nodes) {
                      const float raw_d = vol_safe_finite_nonneg(
                          proc_eval_socket_at(*dn, "Density", 0.0f, p_gen, p_obj, p_world, true));
                      d_sum += dens_raw_noise ? std::max((raw_d - 0.38f) * 4.0f, 0.0f) : raw_d;
                    }
                    d = occ * d_sum;
                  }
                  else {
                    /* 未连接 Density 时常数倍率已计入 shader_meta.scatter_rgb / absorb_rgb，避免二次相乘 */
                    d = has_unlinked_dens ? occ : 0.0f;
                  }
                  if (em_linked) {
                    float fl_sum = 0.0f;
                    float fl_nc_sum = 0.0f;
                    for (const bNode *en : em_nodes) {
                      const char *ename = STREQ(en->idname, "ShaderNodeEmission") ?
                                              "Strength" :
                                              "Emission Strength";
                      const bNodeSocket *es = proc_find_in(*en, ename, SOCK_FLOAT);
                      const bool es_linked = (es && es->link != nullptr);
                      const float raw_fl = vol_safe_finite_nonneg(
                          proc_eval_socket_at(*en, ename, 0.0f, p_gen, p_obj, p_world, true));
                      fl_sum += (is_composite && es_linked) ? std::min(raw_fl, 0.01f) : raw_fl;
                      if (em_uses_cam && raw_fl > 1e-6f &&
                          !em_any_non_cam.load(std::memory_order_relaxed))
                      {
                        fl_nc_sum += vol_safe_finite_nonneg(
                            proc_eval_socket_at(*en, ename, 0.0f, p_gen, p_obj, p_world, false));
                      }
                    }
                    fl = occ * fl_sum;
                    if (em_uses_cam && (occ * fl_nc_sum) > 1e-6f) {
                      em_any_non_cam.store(true, std::memory_order_relaxed);
                    }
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
    src->proc_em_camera_only = em_uses_cam && !em_any_non_cam.load(std::memory_order_relaxed);
    src->tight_min_g = (write_idx > 0) ? tmin_g : float3(0.0f);
    src->tight_max_g = (write_idx > 0) ? tmax_g : float3(dims);

    const float4x4 ref_idx_to_obj = math::from_scale<float4x4>(float3(base_voxel_size));
    float4x4 grid_to_idx = float4x4::identity();
    grid_to_idx[0][0] = float(stride);
    grid_to_idx[1][1] = float(stride);
    grid_to_idx[2][2] = float(stride);
    grid_to_idx[3][0] = float(min_c.x()) - 0.5f * float(stride);
    grid_to_idx[3][1] = float(min_c.y()) - 0.5f * float(stride);
    grid_to_idx[3][2] = float(min_c.z()) - 0.5f * float(stride);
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
  const float g1 = std::clamp(vol_safe_finite(shader_meta.anisotropy, 0.0f), -0.85f, 0.85f);
  out_rec.scatter_g1 = float4(vol_safe_finite3_nonneg(shader_meta.scatter_rgb), g1);
  out_rec.absorb_g2 = float4(vol_safe_finite3_nonneg(shader_meta.absorb_rgb), g1);
  out_rec.emission_bb = float4(vol_safe_finite3_nonneg(shader_meta.emission_rgb),
                               vol_safe_finite_nonneg(shader_meta.blackbody_intensity));
  const float safe_temp_k = vol_safe_finite_nonneg(shader_meta.temperature_kelvin, 1000.0f);
  const float temp_scale = (cached_entry->max_t > 10.0f) ?
                               1.0f :
                               vol_safe_finite_nonneg(std::max(safe_temp_k * 2.8f, 2800.0f),
                                                      2800.0f);
  out_rec.bb_tint_temp = float4(vol_safe_finite3_nonneg(shader_meta.blackbody_tint, float3(1.0f)),
                                temp_scale);
  out_rec.phase_soot = float4(0.0f, 0.35f, 0.0f, 0.0f);
  if (cached_entry->proc_em_linked) {
    out_rec.link_pad.z = PT_VDB_FLAG_EMIT_USE_FLAME;
    if (cached_entry->proc_em_camera_only) {
      out_rec.link_pad.z |= PT_VDB_FLAG_EMIT_CAMERA_ONLY;
    }
  }
  return true;
#endif
}

namespace {

static std::shared_ptr<CachedVdbSource> downsample_sparse_source_2x(const CachedVdbSource &src,
                                                                    const uint64_t new_uid)
{
  const int3 old_dims = src.dims;
  if (old_dims.x <= 8 && old_dims.y <= 8 && old_dims.z <= 8) {
    return nullptr;
  }
  const int3 new_dims(std::max(1, (old_dims.x + 1) / 2),
                      std::max(1, (old_dims.y + 1) / 2),
                      std::max(1, (old_dims.z + 1) / 2));
  const int3 new_bd((new_dims.x + 7) / 8, (new_dims.y + 7) / 8, (new_dims.z + 7) / 8);

  Map<int3, int> old_lookup;
  Vector<int3> new_coords;
  try {
    old_lookup.reserve(src.active_brick_coords.size());
    new_coords.reserve(src.active_brick_coords.size());
    for (int i = 0; i < src.active_brick_coords.size(); i++) {
      const int3 obc = src.active_brick_coords[i];
      old_lookup.add_overwrite(obc, i);
      new_coords.append(int3(obc.x >> 1, obc.y >> 1, obc.z >> 1));
    }
    std::sort(new_coords.begin(), new_coords.end(), [](const int3 &a, const int3 &b) {
      if (a.z != b.z) return a.z < b.z;
      if (a.y != b.y) return a.y < b.y;
      return a.x < b.x;
    });
    const auto unique_end = std::unique(new_coords.begin(), new_coords.end());
    new_coords.resize(unique_end - new_coords.begin());
  }
  catch (const std::bad_alloc &) {
    return nullptr;
  }

  auto dst = std::make_shared<CachedVdbSource>();
  dst->source_uid = new_uid;
  dst->dims = new_dims;
  dst->brick_dims = new_bd;
  dst->voxel_size = src.voxel_size * 2.0f;
  dst->smoke_only = src.smoke_only;
  dst->has_velocity = src.has_velocity;
  dst->grid_to_obj = src.grid_to_obj * math::from_scale<float4x4>(float3(2.0f));
  dst->active_brick_coords = std::move(new_coords);

  const int new_cnt = int(dst->active_brick_coords.size());
  Vector<float> brick_max_vel;
  try {
    dst->active_brick_max_dft.resize(new_cnt, float3(0.0f));
    dst->active_brick_sum_f.resize(new_cnt, 0.0f);
    if (dst->smoke_only) {
      dst->sparse_atlas_r16.resize(size_t(new_cnt) * 1728u);
    }
    else {
      dst->sparse_atlas.resize(size_t(new_cnt) * 1728u);
    }
    if (dst->has_velocity) {
      dst->sparse_vel.resize(size_t(new_cnt) * 216u);
      brick_max_vel.resize(new_cnt, 0.0f);
    }
  }
  catch (const std::bad_alloc &) {
    return nullptr;
  }

  auto sample_old_dft = [&](const int gx, const int gy, const int gz) -> float3 {
    const int cx = std::clamp(gx, 0, old_dims.x - 1);
    const int cy = std::clamp(gy, 0, old_dims.y - 1);
    const int cz = std::clamp(gz, 0, old_dims.z - 1);
    const int3 obc(cx >> 3, cy >> 3, cz >> 3);
    const int *idx_ptr = old_lookup.lookup_ptr(obc);
    if (idx_ptr == nullptr) {
      return float3(0.0f);
    }
    const int lx = cx - obc.x * 8 + 2;
    const int ly = cy - obc.y * 8 + 2;
    const int lz = cz - obc.z * 8 + 2;
    const size_t oidx = size_t(*idx_ptr) * 1728u + (size_t(lz) * 12u + size_t(ly)) * 12u + size_t(lx);
    if (src.smoke_only) {
      return float3(vdb_half_to_float(src.sparse_atlas_r16[oidx]), 0.0f, 0.0f);
    }
    const VolHalf4 hv = src.sparse_atlas[oidx];
    return float3(vdb_half_to_float(hv.x), vdb_half_to_float(hv.y), vdb_half_to_float(hv.z));
  };

  auto sample_old_vel = [&](const int gx, const int gy, const int gz) -> float3 {
    const int cx = std::clamp(gx, 0, old_dims.x - 1);
    const int cy = std::clamp(gy, 0, old_dims.y - 1);
    const int cz = std::clamp(gz, 0, old_dims.z - 1);
    const int3 obc(cx >> 3, cy >> 3, cz >> 3);
    const int *idx_ptr = old_lookup.lookup_ptr(obc);
    if (idx_ptr == nullptr) {
      return float3(0.0f);
    }
    const int vx = std::clamp((cx - obc.x * 8 + 1) / 2, 0, 5);
    const int vy = std::clamp((cy - obc.y * 8 + 1) / 2, 0, 5);
    const int vz = std::clamp((cz - obc.z * 8 + 1) / 2, 0, 5);
    const size_t oidx = size_t(*idx_ptr) * 216u + (size_t(vz) * 6u + size_t(vy)) * 6u + size_t(vx);
    const VolHalf4 hv = src.sparse_vel[oidx];
    return float3(vdb_half_to_float(hv.x), vdb_half_to_float(hv.y), vdb_half_to_float(hv.z));
  };

  threading::parallel_for(IndexRange(new_cnt), 64, [&](const IndexRange range) {
    for (const int ni : range) {
      const int3 nbc = dst->active_brick_coords[ni];
      uint16_t *dst_r16 = dst->smoke_only ? (dst->sparse_atlas_r16.data() + size_t(ni) * 1728u) :
                                            nullptr;
      VolHalf4 *dst_v4 = dst->smoke_only ? nullptr : (dst->sparse_atlas.data() + size_t(ni) * 1728u);
      float md = 0.0f, mf = 0.0f, mt = 0.0f, sum_f = 0.0f;

      for (int lz = -2; lz <= 9; lz++) {
        const int gz = std::clamp(nbc.z * 8 + lz, 0, new_dims.z - 1) * 2;
        for (int ly = -2; ly <= 9; ly++) {
          const int gy = std::clamp(nbc.y * 8 + ly, 0, new_dims.y - 1) * 2;
          for (int lx = -2; lx <= 9; lx++) {
            const int gx = std::clamp(nbc.x * 8 + lx, 0, new_dims.x - 1) * 2;
            float3 avg(0.0f);
            for (int dz = 0; dz < 2; dz++) {
              for (int dy = 0; dy < 2; dy++) {
                for (int dx = 0; dx < 2; dx++) {
                  avg += sample_old_dft(gx + dx, gy + dy, gz + dz);
                }
              }
            }
            avg *= 0.125f;
            avg = vol_safe_finite3_nonneg(avg);
            md = std::max(md, avg.x);
            const size_t didx = (size_t(lz + 2) * 12u + size_t(ly + 2)) * 12u + size_t(lx + 2);
            if (dst->smoke_only) {
              dst_r16[didx] = vdb_float_to_half(avg.x);
            }
            else {
              mf = std::max(mf, avg.y);
              mt = std::max(mt, avg.z);
              if (lx >= 0 && lx < 8 && ly >= 0 && ly < 8 && lz >= 0 && lz < 8) {
                sum_f += avg.y;
              }
              dst_v4[didx] = VolHalf4{
                  vdb_float_to_half(avg.x), vdb_float_to_half(avg.y), vdb_float_to_half(avg.z), 0u};
            }
          }
        }
      }
      dst->active_brick_max_dft[ni] = float3(md, mf, mt);
      dst->active_brick_sum_f[ni] = sum_f;

      if (dst->has_velocity) {
        VolHalf4 *dst_vel = dst->sparse_vel.data() + size_t(ni) * 216u;
        float mvel = 0.0f;
        for (int vz = 0; vz < 6; vz++) {
          const int gz = std::clamp(nbc.z * 8 + vz * 2 - 1, 0, new_dims.z - 1) * 2;
          for (int vy = 0; vy < 6; vy++) {
            const int gy = std::clamp(nbc.y * 8 + vy * 2 - 1, 0, new_dims.y - 1) * 2;
            for (int vx = 0; vx < 6; vx++) {
              const int gx = std::clamp(nbc.x * 8 + vx * 2 - 1, 0, new_dims.x - 1) * 2;
              const float3 vel = vol_safe_finite3(sample_old_vel(gx, gy, gz));
              mvel = std::max(mvel, std::max(std::fabs(vel.x), std::max(std::fabs(vel.y), std::fabs(vel.z))));
              dst_vel[(size_t(vz) * 6u + size_t(vy)) * 6u + size_t(vx)] = VolHalf4{
                  vdb_float_to_half(vel.x), vdb_float_to_half(vel.y), vdb_float_to_half(vel.z), 0u};
            }
          }
        }
        brick_max_vel[ni] = mvel;
      }
    }
  });

  float max_t = 0.0f;
  float max_vel = 0.0f;
  float3 tmin_g(1e30f), tmax_g(-1e30f);
  for (int i = 0; i < new_cnt; i++) {
    const float3 dft = dst->active_brick_max_dft[i];
    max_t = std::max(max_t, dft.z);
    if (dst->has_velocity) {
      max_vel = std::max(max_vel, brick_max_vel[i]);
    }
    const int3 bc = dst->active_brick_coords[i];
    tmin_g = math::min(tmin_g, float3(float(bc.x * 8), float(bc.y * 8), float(bc.z * 8)));
    tmax_g = math::max(tmax_g,
                       float3(float(bc.x * 8 + 8), float(bc.y * 8 + 8), float(bc.z * 8 + 8)));
  }
  dst->max_t = max_t;
  dst->max_vel = max_vel;
  dst->tight_min_g = (new_cnt > 0) ? tmin_g : float3(0.0f);
  dst->tight_max_g = (new_cnt > 0) ? tmax_g : float3(new_dims);
  return dst;
}

static bool downsample_dense_grid_2x(RawVoxelGridCPU &g)
{
  const int3 old_dims = g.dims;
  if (old_dims.x <= 8 && old_dims.y <= 8 && old_dims.z <= 8) {
    return false;
  }
  const int3 new_dims(std::max(1, (old_dims.x + 1) / 2),
                      std::max(1, (old_dims.y + 1) / 2),
                      std::max(1, (old_dims.z + 1) / 2));
  const size_t new_total = size_t(new_dims.x) * size_t(new_dims.y) * size_t(new_dims.z);
  Vector<float> nd, nf, nt, ns;
  try {
    nd.resize(new_total, 0.0f);
    nf.resize(new_total, 0.0f);
    nt.resize(new_total, 0.0f);
    ns.resize(new_total, 0.0f);
  }
  catch (const std::bad_alloc &) {
    return false;
  }

  for (int z = 0; z < new_dims.z; z++) {
    for (int y = 0; y < new_dims.y; y++) {
      for (int x = 0; x < new_dims.x; x++) {
        float sd = 0.0f, sf = 0.0f, st = 0.0f, ss = 0.0f;
        int cnt = 0;
        for (int dz = 0; dz < 2; dz++) {
          const int oz = z * 2 + dz;
          if (oz >= old_dims.z) continue;
          for (int dy = 0; dy < 2; dy++) {
            const int oy = y * 2 + dy;
            if (oy >= old_dims.y) continue;
            for (int dx = 0; dx < 2; dx++) {
              const int ox = x * 2 + dx;
              if (ox >= old_dims.x) continue;
              const size_t oidx =
                  (size_t(oz) * size_t(old_dims.y) + size_t(oy)) * size_t(old_dims.x) + size_t(ox);
              sd += vol_safe_finite_nonneg(g.density[oidx]);
              sf += vol_safe_finite_nonneg(g.flame[oidx]);
              st += vol_safe_finite_nonneg(g.temperature[oidx]);
              ss += vol_safe_finite_nonneg(g.soot[oidx]);
              cnt++;
            }
          }
        }
        const float inv = (cnt > 0) ? (1.0f / float(cnt)) : 0.0f;
        const size_t nidx =
            (size_t(z) * size_t(new_dims.y) + size_t(y)) * size_t(new_dims.x) + size_t(x);
        nd[nidx] = sd * inv;
        nf[nidx] = sf * inv;
        nt[nidx] = st * inv;
        ns[nidx] = ss * inv;
      }
    }
  }
  g.dims = new_dims;
  g.brick_dims = int3((new_dims.x + 7) / 8, (new_dims.y + 7) / 8, (new_dims.z + 7) / 8);
  g.voxel_size *= 2.0f;
  g.world_to_grid = math::from_scale<float4x4>(float3(0.5f)) * g.world_to_grid;
  g.grid_to_prev_world = g.grid_to_prev_world * math::from_scale<float4x4>(float3(2.0f));
  g.density = std::move(nd);
  g.flame = std::move(nf);
  g.temperature = std::move(nt);
  g.soot = std::move(ns);
  g.has_velocity = false;
  g.velocity.clear_and_shrink();
  return true;
}

}  // namespace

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
      atlas_small_uploads_[s] = 0;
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

  /* Check global atlas brick budget before hashing/building grids; downsample largest grids 2x
   * rather than silently truncating tail bricks. */
  auto estimate_grid_bricks = [](const RawVoxelGridCPU &g) -> size_t {
    if (g.is_sparse_packed && g.cached_src) {
      return size_t(g.cached_src->active_brick_coords.size());
    }
    const int3 bd((g.dims.x + 7) / 8, (g.dims.y + 7) / 8, (g.dims.z + 7) / 8);
    return size_t(std::max(bd.x, 0)) * size_t(std::max(bd.y, 0)) * size_t(std::max(bd.z, 0));
  };
  size_t total_bricks_est = 0;
  for (const RawVoxelGridCPU &g : cpu_grids) {
    total_bricks_est += estimate_grid_bricks(g);
  }
  while (total_bricks_est > size_t(kMaxAtlasBricks)) {
    int best_gi = -1;
    size_t best_bricks = 0;
    for (int gi = 0; gi < cpu_grids.size(); gi++) {
      const RawVoxelGridCPU &g = cpu_grids[gi];
      if (g.dims.x <= 8 && g.dims.y <= 8 && g.dims.z <= 8) {
        continue;
      }
      const size_t gb = estimate_grid_bricks(g);
      if (gb > best_bricks) {
        best_bricks = gb;
        best_gi = gi;
      }
    }
    if (best_gi < 0) {
      break;
    }
    RawVoxelGridCPU &g = cpu_grids[best_gi];
    bool shrunk = false;
    if (g.is_sparse_packed && g.cached_src) {
      const uint64_t new_uid = hash_bytes(g.cached_src->source_uid, "DS2X", 4);
      std::shared_ptr<CachedVdbSource> ds = downsample_sparse_source_2x(*g.cached_src, new_uid);
      if (ds != nullptr) {
        g.dims = ds->dims;
        g.brick_dims = ds->brick_dims;
        g.voxel_size = ds->voxel_size;
        g.has_velocity = ds->has_velocity;
        g.world_to_grid = math::from_scale<float4x4>(float3(0.5f)) * g.world_to_grid;
        g.grid_to_prev_world = g.grid_to_prev_world * math::from_scale<float4x4>(float3(2.0f));
        g.cached_src = std::move(ds);
        shrunk = true;
      }
    }
    else {
      shrunk = downsample_dense_grid_2x(g);
    }
    if (!shrunk) {
      break;
    }
    VolumeGridRecord &rec = meta_records[best_gi];
    rec.world_to_grid = g.world_to_grid;
    rec.grid_to_prev_world = g.grid_to_prev_world;
    rec.grid_dims_vox = float4(
        float(g.dims.x), float(g.dims.y), float(g.dims.z), g.voxel_size);
    const size_t new_bricks = estimate_grid_bricks(g);
    total_bricks_est = (total_bricks_est >= best_bricks) ?
                           (total_bricks_est - best_bricks + new_bricks) :
                           new_bricks;
  }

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

    bool force_atlas_upload = false;
    if (all_bricks.size() > kMaxAtlasBricks) {
      /* Even after 2x downsampling (e.g. >174k minimum-size grids), keep highest-importance bricks
       * and emit a clear diagnostic warning instead of silently dropping tail traversal order. */
      auto brick_importance = [&](const BrickCopy &bc) -> float {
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
        return sig_maj + em_maj;
      };
      std::fprintf(stderr,
                   "EEVEE PT Volume: atlas brick budget (%d) exceeded (%lld bricks after "
                   "downsampling); retaining highest-contribution bricks.\n",
                   kMaxAtlasBricks,
                   static_cast<long long>(all_bricks.size()));
      std::partial_sort(all_bricks.begin(),
                        all_bricks.begin() + kMaxAtlasBricks,
                        all_bricks.end(),
                        [&](const BrickCopy &a, const BrickCopy &b) {
                          return brick_importance(a) > brick_importance(b);
                        });
      all_bricks.resize(kMaxAtlasBricks);
      force_atlas_upload = true;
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
      try {
        scratch_ind_px_.resize(ind_cnt);
      }
      catch (const std::bad_alloc &) {
        std::fprintf(stderr, "EEVEE PT Volume: out of memory allocating indirection texture.\n");
        return;
      }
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

        const bool allow_vvl =
            emit_vvl && bc.sum_flame > 8.0f && out_vvl_lights.size() < 32 &&
            ((rec.link_pad.z & (PT_VDB_FLAG_EMIT_CAMERA_ONLY | PT_VDB_FLAG_HIDE_CAMERA)) == 0u);
        if (allow_vvl) {
          const bool is_blackbody = rec.emission_bb.w > 1e-4f;
          const float3 em_rgb(rec.emission_bb.x, rec.emission_bb.y, rec.emission_bb.z);
          if (is_blackbody || math::reduce_max(em_rgb) > 1e-4f) {
            const float3 vvl_col = is_blackbody ? float3(1.0f, 0.42f, 0.12f) : em_rgb;
            const float4x4 g2w = math::invert(cpu_grids[bc.grid_idx].world_to_grid);
            const float3 cw = math::transform_point(
                g2w,
                float3(float(bc.b_coord.x * 8 + 4),
                       float(bc.b_coord.y * 8 + 4),
                       float(bc.b_coord.z * 8 + 4)));
            LightRecord vvl = {};
            vvl.position_type = float4(cw, 0.0f);
            vvl.direction_power = float4(0.0f, 0.0f, -1.0f, bc.sum_flame * 0.15f);
            vvl.color_radius = float4(
                vvl_col.x, vvl_col.y, vvl_col.z, cpu_grids[bc.grid_idx].voxel_size * 4.0f);
            vvl.influence_shadow = float4(1.0f, 1.0f, 1.0f, 1.0f);
            out_vvl_lights.append(vvl);
          }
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

    if (atlas_dirty || force_atlas_upload) {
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

      auto wait_slot_fence = [&](int slot) {
        if (atlas_fence_[slot] != nullptr && atlas_fence_tick_[slot] != 0 &&
            (render_tick_ - atlas_fence_tick_[slot]) < 4u)
        {
          GPU_fence_wait(atlas_fence_[slot]);
          atlas_fence_tick_[slot] = 0;
        }
      };

      if (single_slot_mode) {
        atlas_slot_ = 0;
        atlas_submitted_ = false;
        if (brick_atlas_tx_[1] || vel_atlas_tx_[1]) {
          wait_slot_fence(1);
          brick_atlas_tx_[1].reset();
          vel_atlas_tx_[1].reset();
          atlas_dims_[1] = int3(0);
          atlas_small_uploads_[1] = 0;
          vel_dims_[1] = int3(0);
          has_vel_atlas_[1] = false;
        }
      }
      else if (atlas_submitted_) {
        atlas_slot_ = (atlas_slot_ + 1) % kAtlasRingSlots;
        atlas_submitted_ = false;
      }

      /* 2 槽复用覆盖前仅等待该槽对应 GPU fence 完成，避免全局 GPU_finish() 管线气泡 */
      const bool slot_has_tex =
          (brick_atlas_tx_[atlas_slot_] && brick_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr) ||
          (vel_atlas_tx_[atlas_slot_] && vel_atlas_tx_[atlas_slot_]->gpu_texture() != nullptr);
      if (slot_has_tex) {
        wait_slot_fence(atlas_slot_);
      }

      const int3 upload_dims(32 * 12, 32 * 12, ab_z_needed * 12);
      const size_t upload_vox = size_t(upload_dims.x) * size_t(upload_dims.y) * size_t(upload_dims.z);
      const int3 vel_upload_dims(32 * 6, 32 * 6, ab_z_needed * 6);
      const size_t vel_upload_vox =
          size_t(vel_upload_dims.x) * size_t(vel_upload_dims.y) * size_t(vel_upload_dims.z);

      if (any_fire) {
        scratch_atlas_r16_.clear_and_shrink();
        try {
          scratch_atlas_px_.resize(upload_vox);
        }
        catch (const std::bad_alloc &) {
          std::fprintf(stderr, "EEVEE PT Volume: out of memory allocating RGBA16F brick atlas.\n");
          return;
        }
        if (scratch_atlas_px_.data() == nullptr) {
          return;
        }
        if (all_bricks.is_empty()) {
          std::fill(scratch_atlas_px_.begin(), scratch_atlas_px_.end(), VolHalf4{0u, 0u, 0u, 0u});
        }
      }
      else {
        scratch_atlas_px_.clear_and_shrink();
        try {
          scratch_atlas_r16_.resize(upload_vox);
        }
        catch (const std::bad_alloc &) {
          std::fprintf(stderr, "EEVEE PT Volume: out of memory allocating R16F brick atlas.\n");
          return;
        }
        if (scratch_atlas_r16_.data() == nullptr) {
          return;
        }
        if (all_bricks.is_empty()) {
          std::fill(scratch_atlas_r16_.begin(), scratch_atlas_r16_.end(), uint16_t(0u));
        }
      }

      if (any_vel) {
        try {
          scratch_vel_px_.resize(vel_upload_vox * 4u);
        }
        catch (const std::bad_alloc &) {
          any_vel = false;
          scratch_vel_px_.clear_and_shrink();
        }
        if (any_vel && scratch_vel_px_.data() == nullptr) {
          any_vel = false;
          scratch_vel_px_.clear_and_shrink();
        }
        else if (any_vel && all_bricks.is_empty()) {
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
      const bool fmt_changed = (atlas_is_r16_[atlas_slot_] != (!any_fire));
      const int ab_z_alloc = atlas_capacity(
          cur_ab_z, ab_z_needed, fmt_changed, atlas_small_uploads_[atlas_slot_]);
      if (brick_atlas_tx_[atlas_slot_] == nullptr ||
          brick_atlas_tx_[atlas_slot_]->gpu_texture() == nullptr ||
          cur_ab_z != ab_z_alloc || fmt_changed)
      {
        const int3 alloc_dims(32 * 12, 32 * 12, ab_z_alloc * 12);
        brick_atlas_tx_[atlas_slot_].reset();
        brick_atlas_tx_[atlas_slot_] = std::make_unique<draw::Texture>("PTVolBrickAtlas");
        brick_atlas_tx_[atlas_slot_]->ensure_3d(
            any_fire ? gpu::TextureFormat::SFLOAT_16_16_16_16 : gpu::TextureFormat::SFLOAT_16,
            alloc_dims,
            GPU_TEXTURE_USAGE_SHADER_READ);
        atlas_dims_[atlas_slot_] = alloc_dims;
        atlas_is_r16_[atlas_slot_] = !any_fire;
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
        /* Velocity sampling uses twice the density atlas inverse dimensions. */
        const int cur_vel_z = vel_dims_[atlas_slot_].z / 6;
        if (vel_atlas_tx_[atlas_slot_] == nullptr ||
            vel_atlas_tx_[atlas_slot_]->gpu_texture() == nullptr ||
            cur_vel_z != ab_z_alloc)
        {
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
