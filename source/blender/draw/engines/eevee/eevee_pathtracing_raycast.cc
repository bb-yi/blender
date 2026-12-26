/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Raycast named attribute packing directly against PathTracingModule instances
 * and evaluated meshes (`BKE_object_get_evaluated_mesh`).
 */

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "BKE_attribute.hh"
#include "BKE_mesh.hh"
#include "BLI_color.hh"
#include "BLI_color_types.hh"
#include "BLI_map.hh"
#include "BLI_time.hh"
#include "GPU_capabilities.hh"
#include "GPU_material.hh"

#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"
#include "eevee_pathtracing_ray_flags.h"

namespace blender::eevee {

namespace {

/** Match the word layout in HardwareRaycast::attribute. All offsets address the same SSBO. */
uint32_t pack_raycast_mesh_attributes(const Mesh &mesh,
                                      Span<UString> names,
                                      const size_t max_words,
                                      std::vector<uint32_t> &words)
{
  const Span<int> vertices = mesh.corner_verts();
  const Span<int> faces = mesh.corner_to_face_map();
  const size_t header = words.size();
  const size_t descriptors_end = header + 2 + 3 * size_t(names.size());
  if (descriptors_end > max_words || vertices.size() > (max_words - descriptors_end) / 2 ||
      faces.size() != vertices.size())
  {
    return 0;
  }
  words.resize(descriptors_end);
  words[header] = uint32_t(words.size());
  for (const int64_t corner : vertices.index_range()) {
    words.push_back(uint32_t(vertices[corner]));
    words.push_back(uint32_t(faces[corner]));
  }
  const bke::AttributeAccessor attributes = mesh.attributes();
  uint32_t count = 0;
  for (const UString name : names) {
    const bke::GAttributeReader attribute = attributes.lookup(name.ref());
    if (!attribute || !ELEM(attribute.domain,
                            bke::AttrDomain::Point,
                            bke::AttrDomain::Corner,
                            bke::AttrDomain::Face))
    {
      continue;
    }
    const size_t offset = words.size();
    auto append = [&]<typename T>(const int components, const auto convert) {
      if (size_t(attribute.varray.size()) > (max_words - offset) / size_t(components)) {
        return 0;
      }
      const VArraySpan<T> values(attribute.varray.typed<T>());
      for (const T &value : values) {
        const float4 converted = convert(value);
        for (int index = 0; index < components; index++) {
          words.push_back(std::bit_cast<uint32_t>(converted[index]));
        }
      }
      return components;
    };
    const CPPType &type = attribute.varray.type();
    int components = 0;
    if (type.is<float>()) {
      components = append.template operator()<float>(1, [](float value) { return float4(value); });
    }
    else if (type.is<float2>()) {
      components = append.template operator()<float2>(2, [](float2 value) {
        return float4(value.x, value.y, 0.0f, 1.0f);
      });
    }
    else if (type.is<float3>()) {
      components = append.template operator()<float3>(3, [](float3 value) {
        return float4(value.x, value.y, value.z, 1.0f);
      });
    }
    else if (type.is<float4>()) {
      components = append.template operator()<float4>(4, [](float4 value) { return value; });
    }
    else if (type.is<ColorGeometry4f>()) {
      components = append.template operator()<ColorGeometry4f>(4, [](ColorGeometry4f value) {
        return float4(value.r, value.g, value.b, value.a);
      });
    }
    else if (type.is<ColorGeometry4b>()) {
      components = append.template operator()<ColorGeometry4b>(4, [](ColorGeometry4b value) {
        const ColorGeometry4f decoded = color::decode(value);
        return float4(decoded.r, decoded.g, decoded.b, decoded.a);
      });
    }
    if (components == 0) {
      continue;
    }
    const uint32_t domain = attribute.domain == bke::AttrDomain::Face   ? 2u :
                            attribute.domain == bke::AttrDomain::Corner ? 1u :
                                                                          0u;
    const size_t descriptor = header + 2 + 3 * count++;
    words[descriptor] = uint32_t(GPU_raycast_attribute_id(name));
    words[descriptor + 1] = (domain << 4) | uint32_t(components);
    words[descriptor + 2] = uint32_t(offset);
  }
  if (count == 0) {
    words.resize(header);
    return 0;
  }
  words[header + 1] = count;
  return uint32_t(header);
}

}  // namespace

gpu::StorageBuf *PathTracingModule::update_raycast_attributes(Span<UString> names,
                                                              const bool geometry_dirty)
{
  auto clear_cache = [&]() {
    pt_raycast_attr_buf_.resize(1);
    pt_raycast_attr_buf_[0] = 0u;
    pt_raycast_attr_buf_.push_update();
    pt_raycast_attr_valid_ = false;
    pt_raycast_attr_names_.clear();
    pt_raycast_attr_keys_.clear();
    pt_raycast_attr_meshes_.clear();
    pt_raycast_attr_syncs_.clear();
    pt_raycast_attr_vis_.clear();
  };

  const int inst_count = base_instance_count_;
  const size_t max_words = std::min(GPU_max_storage_buffer_size() / sizeof(uint32_t),
                                    size_t(UINT32_MAX) / sizeof(uint32_t));
  if (names.is_empty() || inst_count <= 0 || max_words < 1 ||
      size_t(inst_count) > (max_words - 1) / 4)
  {
    clear_cache();
    return nullptr;
  }

  const bool measure = std::getenv("BLENDER_EEVEE_HWRT_PERF_LOG") != nullptr;
  const double start = measure ? BLI_time_now_seconds() : 0.0;

  bool cache_match = pt_raycast_attr_valid_ && !geometry_dirty &&
                     pt_raycast_attr_names_.size() == names.size() &&
                     pt_raycast_attr_keys_.size() == inst_count &&
                     pt_raycast_attr_meshes_.size() == inst_count &&
                     pt_raycast_attr_syncs_.size() == inst_count &&
                     pt_raycast_attr_vis_.size() == inst_count;
  if (cache_match) {
    for (const int i : names.index_range()) {
      if (pt_raycast_attr_names_[i] != names[i]) {
        cache_match = false;
        break;
      }
    }
  }
  if (cache_match) {
    for (int i = 0; i < inst_count; i++) {
      const bool vis = (instance_buf_[i].visibility_mask & PT_RAY_RAYCAST) != 0u;
      if (pt_raycast_attr_vis_[i] != vis) {
        cache_match = false;
        break;
      }
      if (!vis) {
        continue;
      }
      if (i >= base_instance_meshes_.size() || pt_raycast_attr_keys_[i] != base_instance_meshes_[i])
      {
        cache_match = false;
        break;
      }
      const ObjectGeometry *geom = geometry_.lookup_ptr(base_instance_meshes_[i]);
      if (geom == nullptr || geom->mesh != pt_raycast_attr_meshes_[i] ||
          geom->geometry_update_sync != pt_raycast_attr_syncs_[i])
      {
        cache_match = false;
        break;
      }
    }
  }
  if (cache_match) {
    if (measure) {
      std::fprintf(stderr,
                   "EEVEE PT raycast_attributes cache=hit upload=0 sync_ms=%.3f\n",
                   (BLI_time_now_seconds() - start) * 1000.0);
    }
    return pt_raycast_attr_buf_;
  }

  std::vector<uint32_t> words(1 + size_t(inst_count) * 4, 0u);
  words[0] = uint32_t(inst_count);

  struct PackedGeom {
    uint32_t mesh_offset = 0;
    uint32_t tri_offset = 0;
    uint32_t tri_count = 0;
  };
  Map<GeometryKey, PackedGeom> packed_geoms;
  bool has_data = false;

  pt_raycast_attr_keys_.resize(inst_count);
  pt_raycast_attr_meshes_.resize(inst_count);
  pt_raycast_attr_syncs_.resize(inst_count);
  pt_raycast_attr_vis_.resize(inst_count);

  for (int i = 0; i < inst_count; i++) {
    const bool vis = (instance_buf_[i].visibility_mask & PT_RAY_RAYCAST) != 0u;
    pt_raycast_attr_vis_[i] = vis;
    if (!vis || i >= base_instance_meshes_.size()) {
      pt_raycast_attr_keys_[i] = {};
      pt_raycast_attr_meshes_[i] = nullptr;
      pt_raycast_attr_syncs_[i] = 0;
      continue;
    }
    const GeometryKey gkey = base_instance_meshes_[i];
    const ObjectGeometry *geom = geometry_.lookup_ptr(gkey);
    pt_raycast_attr_keys_[i] = gkey;
    pt_raycast_attr_meshes_[i] = geom ? geom->mesh : nullptr;
    pt_raycast_attr_syncs_[i] = geom ? geom->geometry_update_sync : 0;
    if (geom == nullptr || geom->is_curves || geom->mesh == nullptr) {
      continue;
    }

    const PackedGeom packed = packed_geoms.lookup_or_add_cb(gkey, [&]() -> PackedGeom {
      PackedGeom pg;
      const Mesh &mesh = *geom->mesh;
      const Span<int3> corner_tris = mesh.corner_tris();
      if (corner_tris.is_empty() || int(corner_tris.size()) != geom->cached_tri_count) {
        return pg;
      }
      pg.mesh_offset = pack_raycast_mesh_attributes(mesh, names, max_words, words);
      if (pg.mesh_offset == 0u) {
        return pg;
      }
      if (size_t(corner_tris.size()) > (max_words - words.size()) / 3) {
        return PackedGeom{};
      }
      pg.tri_offset = uint32_t(words.size());
      pg.tri_count = uint32_t(corner_tris.size());
      for (const int3 &tri : corner_tris) {
        words.push_back(uint32_t(tri.x));
        words.push_back(uint32_t(tri.y));
        words.push_back(uint32_t(tri.z));
      }
      return pg;
    });

    if (packed.mesh_offset == 0u || packed.tri_count == 0u) {
      continue;
    }
    const size_t record = 1 + size_t(i) * 4;
    words[record + 0] = packed.tri_offset;
    words[record + 1] = packed.tri_count;
    words[record + 2] = packed.mesh_offset;
    words[record + 3] = 0u;
    has_data = true;
  }

  pt_raycast_attr_names_.clear();
  for (const UString name : names) {
    pt_raycast_attr_names_.append(name);
  }

  if (!has_data) {
    pt_raycast_attr_buf_.resize(1);
    pt_raycast_attr_buf_[0] = 0u;
    pt_raycast_attr_buf_.push_update();
    pt_raycast_attr_valid_ = true;
    if (measure) {
      std::fprintf(stderr,
                   "EEVEE PT raycast_attributes cache=empty upload=0 sync_ms=%.3f\n",
                   (BLI_time_now_seconds() - start) * 1000.0);
    }
    return nullptr;
  }

  pt_raycast_attr_buf_.resize(words.size());
  std::copy_n(words.data(), words.size(), pt_raycast_attr_buf_.data());
  pt_raycast_attr_buf_.push_update();
  pt_raycast_attr_valid_ = true;
  if (measure) {
    std::fprintf(stderr,
                 "EEVEE PT raycast_attributes cache=miss words=%zu sync_ms=%.3f\n",
                 words.size(),
                 (BLI_time_now_seconds() - start) * 1000.0);
  }
  return pt_raycast_attr_buf_;
}

}  // namespace blender::eevee
