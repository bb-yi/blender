/* SPDX-FileCopyrightText: 2026 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>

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
#include "GPU_texture.hh"

#include "eevee_instance.hh"
#include "eevee_pathtracing_volume.hh"
#include "eevee_shader.hh"

#ifdef WITH_OPENVDB
#  include <openvdb/openvdb.h>
#endif

namespace blender::eevee {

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
  has_vel_atlas_ = false;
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
  const bke::VolumeGridData *temp_gd = BKE_volume_grid_find(volume, "temperature");
  if (dens_gd == nullptr && flame_gd == nullptr && temp_gd == nullptr) {
    return false;
  }
  const bke::VolumeGridData *ref_gd = dens_gd ? dens_gd : (flame_gd ? flame_gd : temp_gd);

  bke::VolumeTreeAccessToken ref_tok, dens_tok, flame_tok, temp_tok, vel_tok, vx_tok, vy_tok, vz_tok;
  openvdb::GridBase::ConstPtr ref_base = ref_gd->grid_ptr(ref_tok);
  if (!ref_base) {
    return false;
  }

  openvdb::CoordBBox coordbbox;
  if (!ref_base->baseTree().evalLeafBoundingBox(coordbbox) || coordbbox.empty()) {
    return false;
  }

  auto merge_bbox = [&](const bke::VolumeGridData *gd, bke::VolumeTreeAccessToken &tok) {
    if (gd == nullptr || gd == ref_gd) return;
    openvdb::GridBase::ConstPtr gb = gd->grid_ptr(tok);
    if (!gb) return;
    openvdb::CoordBBox cb;
    if (gb->baseTree().evalLeafBoundingBox(cb) && !cb.empty()) {
      const openvdb::BBoxd wb = gb->transform().indexToWorld(
          openvdb::BBoxd(cb.min().asVec3d(), cb.max().asVec3d()));
      const openvdb::BBoxd ib = ref_base->transform().worldToIndex(wb);
      coordbbox.expand(openvdb::Coord::floor(ib.min()));
      coordbbox.expand(openvdb::Coord::ceil(ib.max()));
    }
  };
  merge_bbox(flame_gd, flame_tok);
  merge_bbox(temp_gd, temp_tok);

  const openvdb::Coord min_c = coordbbox.min();
  const openvdb::Coord raw_dim = coordbbox.dim();
  const int max_axis = std::max(raw_dim.x(), std::max(raw_dim.y(), raw_dim.z()));
  const int stride = std::max(1, (max_axis + 255) / 256);
  const int3 dims(std::max(1, (raw_dim.x() + stride - 1) / stride),
                  std::max(1, (raw_dim.y() + stride - 1) / stride),
                  std::max(1, (raw_dim.z() + stride - 1) / stride));
  const size_t total_vox = size_t(dims.x) * size_t(dims.y) * size_t(dims.z);
  out_cpu.dims = dims;
  out_cpu.density.resize(total_vox, 0.0f);
  out_cpu.flame.resize(total_vox, 0.0f);
  out_cpu.temperature.resize(total_vox, 0.0f);
  out_cpu.soot.resize(total_vox, 0.0f);

  const float4x4 ref_idx_to_obj = BKE_volume_transform_to_blender(ref_base->transform());
  const float3 obj_vox_sz = float3(
      math::length(ref_idx_to_obj.x.xyz()),
      math::length(ref_idx_to_obj.y.xyz()),
      math::length(ref_idx_to_obj.z.xyz()));
  out_cpu.voxel_size = std::max(
      (obj_vox_sz.x + obj_vox_sz.y + obj_vox_sz.z) * (float(stride) / 3.0f), 1e-4f);

  auto read_float_grid = [&](const bke::VolumeGridData *gd,
                             bke::VolumeTreeAccessToken &tok,
                             Vector<float> &dst,
                             float &out_max_val) {
    out_max_val = 0.0f;
    if (gd == nullptr) return;
    openvdb::GridBase::ConstPtr gb = gd->grid_ptr(tok);
    openvdb::FloatGrid::ConstPtr fg = openvdb::gridConstPtrCast<openvdb::FloatGrid>(gb);
    if (!fg) return;
    auto acc = fg->getConstAccessor();
    const bool same_xf = (gd == ref_gd) || (fg->transform() == ref_base->transform());
    const float4x4 ref_to_other = same_xf ?
                                      float4x4::identity() :
                                      (math::invert(BKE_volume_transform_to_blender(fg->transform())) *
                                       ref_idx_to_obj);
    for (int z = 0; z < dims.z; z++) {
      for (int y = 0; y < dims.y; y++) {
        for (int x = 0; x < dims.x; x++) {
          const int3 ic(min_c.x() + x * stride, min_c.y() + y * stride, min_c.z() + z * stride);
          openvdb::Coord c;
          if (same_xf) {
            c = openvdb::Coord(ic.x, ic.y, ic.z);
          }
          else {
            const float3 oc = math::transform_point(ref_to_other, float3(ic));
            c = openvdb::Coord(int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z)));
          }
          const float v = std::max(acc.getValue(c), 0.0f);
          dst[(size_t(z) * size_t(dims.y) + size_t(y)) * size_t(dims.x) + size_t(x)] = v;
          out_max_val = std::max(out_max_val, v);
        }
      }
    }
  };

  float max_d = 0.0f, max_f = 0.0f, max_t = 0.0f;
  read_float_grid(dens_gd, dens_tok, out_cpu.density, max_d);
  read_float_grid(flame_gd, flame_tok, out_cpu.flame, max_f);
  read_float_grid(temp_gd, temp_tok, out_cpu.temperature, max_t);

  /* 读取速度场（支持 Vec3S 或拆分 velocity_x/y/z）用于动画零拖影重投影 */
  const bke::VolumeGridData *vel_gd =
      (volume->velocity_grid[0] != '\0') ? BKE_volume_grid_find(volume, volume->velocity_grid) :
                                           nullptr;
  if (vel_gd != nullptr) {
    openvdb::GridBase::ConstPtr gb = vel_gd->grid_ptr(vel_tok);
    if (auto vg = openvdb::gridConstPtrCast<openvdb::Vec3SGrid>(gb)) {
      out_cpu.has_velocity = true;
      out_cpu.velocity.resize(total_vox, float3(0.0f));
      auto acc = vg->getConstAccessor();
      const float4x4 ref_to_v =
          math::invert(BKE_volume_transform_to_blender(vg->transform())) * ref_idx_to_obj;
      for (int z = 0; z < dims.z; z++) {
        for (int y = 0; y < dims.y; y++) {
          for (int x = 0; x < dims.x; x++) {
            const float3 oc = math::transform_point(
                ref_to_v, float3(min_c.x() + x * stride, min_c.y() + y * stride, min_c.z() + z * stride));
            const openvdb::Vec3f v = acc.getValue(
                openvdb::Coord(int(std::round(oc.x)), int(std::round(oc.y)), int(std::round(oc.z))));
            out_cpu.velocity[(size_t(z) * size_t(dims.y) + size_t(y)) * size_t(dims.x) + size_t(x)] =
                float3(v.x(), v.y(), v.z());
          }
        }
      }
    }
  }
  if (!out_cpu.has_velocity && volume->runtime->velocity_x_grid[0] != '\0') {
    const bke::VolumeGridData *vx = BKE_volume_grid_find(volume, volume->runtime->velocity_x_grid);
    const bke::VolumeGridData *vy = BKE_volume_grid_find(volume, volume->runtime->velocity_y_grid);
    const bke::VolumeGridData *vz = BKE_volume_grid_find(volume, volume->runtime->velocity_z_grid);
    if (vx && vy && vz) {
      Vector<float> sx(total_vox, 0.0f), sy(total_vox, 0.0f), sz(total_vox, 0.0f);
      float m1, m2, m3;
      read_float_grid(vx, vx_tok, sx, m1);
      read_float_grid(vy, vy_tok, sy, m2);
      read_float_grid(vz, vz_tok, sz, m3);
      out_cpu.has_velocity = true;
      out_cpu.velocity.resize(total_vox);
      for (size_t i = 0; i < total_vox; i++) {
        out_cpu.velocity[i] = float3(sx[i], sy[i], sz[i]);
      }
    }
  }

  /* 由局部密度与低温火焰余烬生成 Soot 烟炱分布 */
  for (size_t i = 0; i < total_vox; i++) {
    const float d = out_cpu.density[i];
    const float f = out_cpu.flame[i];
    out_cpu.soot[i] = (d > 1e-4f) ? std::clamp(1.0f - f * 1.5f, 0.0f, 1.0f) : 0.0f;
  }

  /* 精确计算 world <-> grid(体素中心在 i+0.5) 仿射矩阵 */
  float4x4 grid_to_idx = float4x4::identity();
  grid_to_idx[0][0] = float(stride);
  grid_to_idx[1][1] = float(stride);
  grid_to_idx[2][2] = float(stride);
  grid_to_idx[3][0] = float(min_c.x()) - 0.5f * float(stride);
  grid_to_idx[3][1] = float(min_c.y()) - 0.5f * float(stride);
  grid_to_idx[3][2] = float(min_c.z()) - 0.5f * float(stride);

  const float4x4 grid_to_world = object_to_world * ref_idx_to_obj * grid_to_idx;
  out_cpu.world_to_grid = math::invert(grid_to_world);
  out_cpu.grid_to_prev_world = prev_object_to_world * ref_idx_to_obj * grid_to_idx;

  out_rec = {};
  out_rec.world_to_grid = out_cpu.world_to_grid;
  out_rec.grid_to_prev_world = out_cpu.grid_to_prev_world;
  out_rec.grid_dims_vox = float4(float(dims.x), float(dims.y), float(dims.z), out_cpu.voxel_size);
  const float g1 = std::clamp(shader_meta.anisotropy, -0.85f, 0.85f);
  const float g2 = (fabsf(g1) < 0.05f) ? -0.25f : -0.3f * g1;
  out_rec.scatter_g1 = float4(shader_meta.scatter_rgb, (fabsf(g1) < 0.05f) ? 0.65f : g1);
  out_rec.absorb_g2 = float4(shader_meta.absorb_rgb, g2);
  out_rec.emission_bb = float4(shader_meta.emission_rgb, shader_meta.blackbody_intensity);
  /* 自动兼容 OpenVDB [0,1] 归一化温度与真实 Kelvin 温度 */
  const float temp_scale = (max_t > 10.0f) ? 1.0f : std::max(shader_meta.temperature_kelvin * 2.8f, 2800.0f);
  out_rec.bb_tint_temp = float4(shader_meta.blackbody_tint, temp_scale);
  const float vel_scale = out_cpu.has_velocity ? (1.0f / (24.0f * out_cpu.voxel_size)) : 0.0f;
  out_rec.phase_soot = float4(0.25f, 0.35f, (max_f > 1e-4f) ? 0.7f : 0.0f, vel_scale);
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

  for (int z = 0; z < dims.z; z++) {
    for (int y = 0; y < dims.y; y++) {
      for (int x = 0; x < dims.x; x++) {
        const float3 p_gen((float(x) + 0.5f) / float(dims.x),
                           (float(y) + 0.5f) / float(dims.y),
                           (float(z) + 0.5f) / float(dims.z));
        const float3 p_obj = local_min + p_gen * span;
        const size_t idx = (size_t(z) * size_t(dims.y) + size_t(y)) * size_t(dims.x) + size_t(x);
        const float d = std::max(proc_eval_socket_at(*vn, dens_name, 1.0f, p_gen, p_obj), 0.0f);
        /* 增强默认未加 ColorRamp 时的噪波层次对比度，让 0.5 左右的 fBM 立刻呈现烟云空隙 */
        out_cpu.density[idx] = dens_linked ? std::max((d - 0.38f) * 4.0f, 0.0f) : d;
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
  const float g2 = (fabsf(g1) < 0.05f) ? -0.25f : -0.3f * g1;
  out_rec.scatter_g1 = float4(shader_meta.scatter_rgb, (fabsf(g1) < 0.05f) ? 0.65f : g1);
  out_rec.absorb_g2 = float4(shader_meta.absorb_rgb, g2);
  out_rec.emission_bb = float4(shader_meta.emission_rgb, shader_meta.blackbody_intensity);
  out_rec.bb_tint_temp = float4(
      shader_meta.blackbody_tint, std::max(shader_meta.temperature_kelvin * 2.8f, 2800.0f));
  out_rec.phase_soot = float4(0.25f, 0.35f, 0.0f, 0.0f);
  return true;
}

void PTVolumeSubsystem::build_and_upload(Vector<RawVoxelGridCPU> &cpu_grids,
                                         Vector<VolumeGridRecord> &meta_records,
                                         Vector<LightRecord> &out_vvl_lights,
                                         bool emit_vvl,
                                         PathTracingData &data_buf)
{
  ensure_dummy_3d();
  grids_.clear();
  if (cpu_grids.is_empty()) {
    grid_buf_.resize(1);
    grid_buf_[0] = {};
    grid_buf_.push_update();
    data_buf.vol_lpv_dims_count = uint4(64u, 64u, 64u, 0u);
    data_buf.vol_lpv_params = uint4(6u, 0u, 0u, 0u);
    return;
  }

  struct BrickCopy {
    int grid_idx;
    int3 b_coord;
  };
  Vector<BrickCopy> active_bricks;
  int max_ind_x = 1, max_ind_y = 1, total_ind_z = 0;
  bool any_vel = false;
  for (const RawVoxelGridCPU &g : cpu_grids) {
    const int3 bd((g.dims.x + 7) / 8, (g.dims.y + 7) / 8, (g.dims.z + 7) / 8);
    max_ind_x = std::max(max_ind_x, bd.x);
    max_ind_y = std::max(max_ind_y, bd.y);
    total_ind_z += bd.z;
    any_vel |= g.has_velocity;
  }
  Vector<float4> ind_pixels(
      size_t(max_ind_x) * size_t(max_ind_y) * size_t(std::max(total_ind_z, 1)), float4(0.0f));

  int cur_z_off = 0;
  float3 lpv_wmin(1e30f), lpv_wmax(-1e30f);

  for (int gi = 0; gi < cpu_grids.size(); gi++) {
    const RawVoxelGridCPU &g = cpu_grids[gi];
    VolumeGridRecord rec = meta_records[gi];
    const int3 bd((g.dims.x + 7) / 8, (g.dims.y + 7) / 8, (g.dims.z + 7) / 8);
    rec.ind_dims_zoff = uint4(uint(bd.x), uint(bd.y), uint(bd.z), uint(cur_z_off));
    const float4x4 g2w = math::invert(g.world_to_grid);

    const float max_ext = math::max(
        math::max(rec.scatter_g1.x + rec.absorb_g2.x, rec.scatter_g1.y + rec.absorb_g2.y),
        rec.scatter_g1.z + rec.absorb_g2.z);

    for (int bz = 0; bz < bd.z; bz++) {
      for (int by = 0; by < bd.y; by++) {
        for (int bx = 0; bx < bd.x; bx++) {
          float max_d = 0.0f, max_f = 0.0f, max_t = 0.0f, sum_flame = 0.0f;
          for (int lz = -1; lz <= 8; lz++) {
            const int gz = std::clamp(bz * 8 + lz, 0, g.dims.z - 1);
            for (int ly = -1; ly <= 8; ly++) {
              const int gy = std::clamp(by * 8 + ly, 0, g.dims.y - 1);
              for (int lx = -1; lx <= 8; lx++) {
                const int gx = std::clamp(bx * 8 + lx, 0, g.dims.x - 1);
                const size_t sidx = (size_t(gz) * size_t(g.dims.y) + size_t(gy)) * size_t(g.dims.x) +
                                    size_t(gx);
                max_d = std::max(max_d, g.density[sidx]);
                max_f = std::max(max_f, g.flame[sidx]);
                max_t = std::max(max_t, g.temperature[sidx]);
                if (lx >= 0 && lx < 8 && ly >= 0 && ly < 8 && lz >= 0 && lz < 8) {
                  sum_flame += g.flame[sidx];
                }
              }
            }
          }
          const float sig_maj = max_d * max_ext + max_f * rec.phase_soot.y;
          const float em_maj = max_f + max_t * rec.emission_bb.w;
          if (sig_maj <= 1e-4f && em_maj <= 1e-4f) {
            continue;
          }
          const uint bid = uint(active_bricks.size());
          active_bricks.append({gi, int3(bx, by, bz)});
          const size_t iidx =
              (size_t(cur_z_off + bz) * size_t(max_ind_y) + size_t(by)) * size_t(max_ind_x) +
              size_t(bx);
          ind_pixels[iidx] = float4(float(bid), sig_maj, em_maj, 1.0f);

          for (int c = 0; c < 8; c++) {
            const float3 gp(float(bx * 8 + ((c & 1) ? 8 : 0)),
                            float(by * 8 + ((c & 2) ? 8 : 0)),
                            float(bz * 8 + ((c & 4) ? 8 : 0)));
            const float3 wp = math::transform_point(g2w, gp);
            lpv_wmin = math::min(lpv_wmin, wp);
            lpv_wmax = math::max(lpv_wmax, wp);
          }

          if (emit_vvl && sum_flame > 8.0f && out_vvl_lights.size() < 32) {
            const float3 cw = math::transform_point(
                g2w, float3(float(bx * 8 + 4), float(by * 8 + 4), float(bz * 8 + 4)));
            LightRecord vvl = {};
            vvl.position_type = float4(cw, 0.0f);
            vvl.direction_power = float4(0.0f, 0.0f, -1.0f, sum_flame * 0.15f);
            vvl.color_radius = float4(1.0f, 0.42f, 0.12f, g.voxel_size * 4.0f);
            vvl.influence_shadow = float4(1.0f, 1.0f, 1.0f, 1.0f);
            vvl.extra_influence = float4(0.0f);
            out_vvl_lights.append(vvl);
          }
        }
      }
    }
    cur_z_off += bd.z;
    grids_.append(rec);
  }

  const int brick_cnt = std::max(1, int(active_bricks.size()));
  const int ab_z = std::max(1, (brick_cnt + 1023) / 1024);
  const int3 atlas_dims(32 * 10, 32 * 10, ab_z * 10);
  const size_t atlas_vox = size_t(atlas_dims.x) * size_t(atlas_dims.y) * size_t(atlas_dims.z);
  Vector<float4> atlas_px(atlas_vox, float4(0.0f));
  Vector<float4> vel_px;
  if (any_vel) {
    vel_px.resize(atlas_vox, float4(0.0f));
  }

  for (int bid = 0; bid < active_bricks.size(); bid++) {
    const BrickCopy &bc = active_bricks[bid];
    const RawVoxelGridCPU &g = cpu_grids[bc.grid_idx];
    const int bx_a = bid & 31, by_a = (bid >> 5) & 31, bz_a = bid >> 10;
    for (int lz = -1; lz <= 8; lz++) {
      const int gz = std::clamp(bc.b_coord.z * 8 + lz, 0, g.dims.z - 1);
      for (int ly = -1; ly <= 8; ly++) {
        const int gy = std::clamp(bc.b_coord.y * 8 + ly, 0, g.dims.y - 1);
        for (int lx = -1; lx <= 8; lx++) {
          const int gx = std::clamp(bc.b_coord.x * 8 + lx, 0, g.dims.x - 1);
          const size_t sidx = (size_t(gz) * size_t(g.dims.y) + size_t(gy)) * size_t(g.dims.x) +
                              size_t(gx);
          const size_t didx =
              (size_t(bz_a * 10 + lz + 1) * size_t(atlas_dims.y) + size_t(by_a * 10 + ly + 1)) *
                  size_t(atlas_dims.x) +
              size_t(bx_a * 10 + lx + 1);
          atlas_px[didx] = float4(g.density[sidx], g.flame[sidx], g.temperature[sidx], g.soot[sidx]);
          if (any_vel && g.has_velocity) {
            vel_px[didx] = float4(g.velocity[sidx], 0.0f);
          }
        }
      }
    }
  }

  brick_atlas_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                            atlas_dims,
                            GPU_TEXTURE_USAGE_SHADER_READ,
                            reinterpret_cast<const float *>(atlas_px.data()));
  GPU_texture_filter_mode(brick_atlas_tx_, true);
  has_vel_atlas_ = any_vel;
  if (any_vel) {
    vel_atlas_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                            atlas_dims,
                            GPU_TEXTURE_USAGE_SHADER_READ,
                            reinterpret_cast<const float *>(vel_px.data()));
    GPU_texture_filter_mode(vel_atlas_tx_, true);
  }
  indirection_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_32_32_32_32,
                            int3(max_ind_x, max_ind_y, std::max(total_ind_z, 1)),
                            GPU_TEXTURE_USAGE_SHADER_READ,
                            reinterpret_cast<const float *>(ind_pixels.data()));

  grid_buf_.resize(std::max<size_t>(1, grids_.size()));
  for (int i = 0; i < grids_.size(); i++) {
    grid_buf_[i] = grids_[i];
  }
  grid_buf_.push_update();

  const float3 span = math::max(lpv_wmax - lpv_wmin, float3(0.5f));
  const float lpv_vsz = math::max(math::max(span.x, math::max(span.y, span.z)) / 60.0f, 0.02f);
  const float3 snapped_min = math::floor((lpv_wmin - float3(lpv_vsz * 2.0f)) / lpv_vsz) * lpv_vsz;
  data_buf.vol_lpv_min_voxel = float4(snapped_min, lpv_vsz);
  data_buf.vol_lpv_dims_count = uint4(64u, 64u, 64u, uint(grids_.size()));
  data_buf.vol_atlas_inv_size = float4(
      1.0f / float(atlas_dims.x), 1.0f / float(atlas_dims.y), 1.0f / float(atlas_dims.z), 10.0f);
  data_buf.vol_lpv_params = uint4(6u, 0u, 0u, 0u); /* Round 1 先置 0，Round 2 开启 LPV */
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
