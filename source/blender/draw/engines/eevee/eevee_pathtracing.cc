/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <vector>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "BKE_attribute.hh"
#include "BKE_colorband.hh"
#include "BKE_curves.hh"
#include "BKE_geometry_set.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_image_gpu.hh"
#include "BKE_light.h"
#include "BKE_material.hh"
#include "DEG_depsgraph_query.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_wrapper.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"
#include "BKE_scene_runtime.hh"

#include "DNA_curves_types.h"

#include "BLI_bounds.hh"
#include "BLI_hash_mm3.hh"
#include "BLI_listbase.hh"
#include "BLI_math_base.hh"
#include "BLI_math_color_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_task.hh"
#include "BLI_threads.hh"
#include "BLI_time.hh"
#include "BLI_utildefines.hh"
#include "BLI_vector.hh"
#include "BLI_vector_set.hh"

#include "DNA_color_types.h"
#include "DNA_light_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_particle_types.h"
#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"
#include "NOD_shader.h"

#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include "GPU_dlss_rr.hh"
#include "GPU_nrd.hh"
#include "GPU_pass.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"
#include "GPU_vertex_format.hh"

#include "RE_engine.h"

#include "WM_api.hh"
#include "WM_types.hh"

#include "draw_cache.hh"
#include "draw_common.hh"
#include "draw_manager.hh"

#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"
#include "eevee_pathtracing_ray_flags.h"

#ifdef WITH_EEVEE_PT_SER
extern "C" {
extern const char datatoc_pt_miss_spv[][4096];
extern const int datatoc_pt_miss_spv_size;
extern const char datatoc_pt_closesthit_spv[][4096];
extern const int datatoc_pt_closesthit_spv_size;
extern const char datatoc_pt_raygen_ser_spv[][4096];
extern const int datatoc_pt_raygen_ser_spv_size;
extern const char datatoc_pt_raygen_ser_surface_spv[][4096];
extern const int datatoc_pt_raygen_ser_surface_spv_size;
extern const char datatoc_pt_raygen_ser_simple_vol_spv[][4096];
extern const int datatoc_pt_raygen_ser_simple_vol_spv_size;
extern const char datatoc_pt_trace_compute_spv[][4096];
extern const int datatoc_pt_trace_compute_spv_size;
extern const char datatoc_pt_trace_compute_surface_spv[][4096];
extern const int datatoc_pt_trace_compute_surface_spv_size;
extern const char datatoc_pt_trace_compute_simple_vol_spv[][4096];
extern const int datatoc_pt_trace_compute_simple_vol_spv_size;
extern const char datatoc_pt_hardware_shadows_spv[][4096];
extern const int datatoc_pt_hardware_shadows_spv_size;
extern const char datatoc_pt_hardware_shadows_noposfetch_spv[][4096];
extern const int datatoc_pt_hardware_shadows_noposfetch_spv_size;
extern const char datatoc_pt_sharc_train_spv[][4096];
extern const int datatoc_pt_sharc_train_spv_size;
extern const char datatoc_pt_rpte_dupmap_spv[][4096];
extern const int datatoc_pt_rpte_dupmap_spv_size;
extern const char datatoc_pt_rpte_temporal_spv[][4096];
extern const int datatoc_pt_rpte_temporal_spv_size;
extern const char datatoc_pt_rpte_spatial_spv[][4096];
extern const int datatoc_pt_rpte_spatial_spv_size;
extern const char datatoc_pt_rpte_resolve_spv[][4096];
extern const int datatoc_pt_rpte_resolve_spv_size;
}
#endif

namespace blender::eevee {

static_assert(sizeof(PrimitiveRecord) == 32);
static_assert(offsetof(PrimitiveRecord, area) == 4);
static_assert(offsetof(PrimitiveRecord, material_id) == 12);
static_assert(offsetof(PrimitiveRecord, material_triangle_and_sign) == 20);
static_assert(offsetof(PrimitiveRecord, normal2_packed) == 24);
static_assert(offsetof(PrimitiveRecord, tangent_packed) == 28);
static_assert(sizeof(TriAuxRecord) == 24);
static_assert(offsetof(TriAuxRecord, uv2) == 16);
static_assert((PT_MAT_FLAG_APPEARANCE_ONLY & (PT_MAT_FLAG_SHADOW_THIN_WALLED | PT_MAT_FLAG_UNLIT)) ==
              0u);

static uint32_t pt_pack_oct_normal_snorm16x2(const float3 &n)
{
  const float l1 = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
  if (!(l1 > 1.0e-20f)) {
    return 0u;
  }
  float px = n.x / l1;
  float py = n.y / l1;
  if (n.z < 0.0f) {
    const float ox = (1.0f - std::abs(py)) * (px >= 0.0f ? 1.0f : -1.0f);
    const float oy = (1.0f - std::abs(px)) * (py >= 0.0f ? 1.0f : -1.0f);
    px = ox;
    py = oy;
  }
  auto to_snorm16 = [](const float v) -> uint32_t {
    const int32_t q = int32_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
    return uint32_t(uint16_t(int16_t(q)));
  };
  return to_snorm16(px) | (to_snorm16(py) << 16u);
}

namespace {

/* NodeReroute 只是转接点，穿透后才能真正拿到上游着色/数值节点。 */
const bNode *unwrap_reroute(const bNode *node, const bNodeSocket **r_output = nullptr)
{
  int max_hops = 16;
  while (node != nullptr && max_hops-- > 0) {
    const bNodeSocket *in_sock = nullptr;
    if (node->type_legacy == NODE_REROUTE) {
      in_sock = node->inputs.is_empty() ? nullptr : node->inputs.first();
    }
    else if (node->type_legacy == SH_NODE_CUSTOM_NPR_SURFACE && node->is_muted()) {
      /* Follow the same color bypass as the GPU graph before extracting physical inputs. */
      const auto links = node->internal_links();
      in_sock = links.is_empty() ? nullptr : links.first().in;
      if (in_sock && !in_sock->link) {
        /* The shader inliner supplies this socket's default as an RGB source. */
        return node;
      }
    }
    else {
      break;
    }
    node = (in_sock && in_sock->link && in_sock->link->is_used()) ? in_sock->link->fromnode :
                                                                    nullptr;
    if (node && r_output) {
      *r_output = in_sock->link->fromsock;
    }
  }
  return node;
}

static const bNodeSocket *ray_surface_socket(const bNodeTree &ntree)
{
  const bNode *ray_out = ntreeShaderRaySurfaceOutputNode(&ntree);
  if (!ray_out) {
    return nullptr;
  }
  const bNodeSocket *socket = bke::node_find_socket(*ray_out, SOCK_IN, UString("Surface"));
  return socket && socket->link && socket->link->is_used() ? socket : nullptr;
}

static bool output_node_socket_connected(const bNode *node, const char *socket_name)
{
  if (!node || node->is_muted()) {
    return false;
  }
  const bNodeSocket *socket = bke::node_find_socket(*node, SOCK_IN, UString(socket_name));
  return socket && socket->link && socket->link->is_used();
}

static const bNode *resolve_shader_output_node(bNodeTree &ntree,
                                               const int output_type,
                                               const char *socket_name,
                                               const bNode *output_override,
                                               const bool cycles_fallback)
{
  const bNode *output = output_override ? output_override :
                                          ntreeShaderOutputNode(&ntree, SHD_OUTPUT_EEVEE);
  if (output && output->type_legacy == output_type &&
      output_node_socket_connected(output, socket_name))
  {
    return output;
  }
  if (cycles_fallback && output_override == nullptr) {
    /* Fall back to an active Cycles output only when no active connected EEVEE/ALL output exists. */
    const bool has_eevee_output = output && output->type_legacy == output_type &&
                                  (output_node_socket_connected(output, "Surface") ||
                                   output_node_socket_connected(output, "Volume"));
    if (!has_eevee_output) {
      const bNode *cycles_out = ntreeShaderOutputNode(&ntree, SHD_OUTPUT_CYCLES);
      if (cycles_out && cycles_out->type_legacy == output_type &&
          output_node_socket_connected(cycles_out, socket_name))
      {
        return cycles_out;
      }
    }
  }
  return output;
}

const bNode *output_socket_node(bNodeTree &ntree,
                                const int output_type,
                                const char *socket_name,
                                const bNode *output_override = nullptr,
                                const bool cycles_fallback = false)
{
  const bNode *output = resolve_shader_output_node(
      ntree, output_type, socket_name, output_override, cycles_fallback);
  if (!output || output->type_legacy != output_type || output->is_muted()) {
    return nullptr;
  }
  const bNodeSocket *socket = bke::node_find_socket(*output, SOCK_IN, UString(socket_name));
  return socket && socket->link && socket->link->is_used() ?
             unwrap_reroute(socket->link->fromnode) : nullptr;
}

const bNode *surface_shader_node(bNodeTree &ntree,
                                 const int output_type,
                                 bool *r_has_ray_surface = nullptr,
                                 const bNodeSocket **r_output_socket = nullptr,
                                 const bNode *output_override = nullptr,
                                 const bool cycles_fallback = false)
{
  ntree.ensure_topology_cache();
  const bNodeSocket *socket = nullptr;
  if (output_type == SH_NODE_OUTPUT_MATERIAL) {
    socket = ray_surface_socket(ntree);
    if (r_has_ray_surface) {
      *r_has_ray_surface = socket != nullptr;
    }
  }
  if (!socket) {
    const bNode *output = resolve_shader_output_node(
        ntree, output_type, "Surface", output_override, cycles_fallback);
    if (output && output->type_legacy == output_type && !output->is_muted()) {
      socket = bke::node_find_socket(*output, SOCK_IN, UString("Surface"));
    }
  }
  const bNodeLink *link = socket && socket->link && socket->link->is_used() ? socket->link :
                                                                              nullptr;
  if (r_output_socket) {
    *r_output_socket = link ? link->fromsock : nullptr;
  }
  return link ? unwrap_reroute(link->fromnode, r_output_socket) : nullptr;
}

const bNodeSocket *find_input_socket_typed(const bNode &node, const char *name, const int type)
{
  for (const bNodeSocket &sock : node.inputs) {
    if (sock.type == type && STREQ(sock.name, name)) {
      return &sock;
    }
  }
  return bke::node_find_socket(node, SOCK_IN, UString(name));
}

static inline float sanitize_finite(const float v, const float fallback)
{
  return std::isfinite(v) ? v : fallback;
}

static inline float3 sanitize_finite3(const float3 &v, const float3 &fallback)
{
  return float3(sanitize_finite(v.x, fallback.x),
                sanitize_finite(v.y, fallback.y),
                sanitize_finite(v.z, fallback.z));
}

static inline float4 sanitize_finite4(const float4 &v, const float4 &fallback)
{
  return float4(sanitize_finite(v.x, fallback.x),
                sanitize_finite(v.y, fallback.y),
                sanitize_finite(v.z, fallback.z),
                sanitize_finite(v.w, fallback.w));
}

static const bNodeSocket *group_output_input(const bNode &instance, const bNodeSocket *output)
{
  const bNodeTree &tree = *reinterpret_cast<const bNodeTree *>(instance.id);
  tree.ensure_topology_cache();
  const bNode *active = tree.group_output_node();
  return active && output ? bke::node_find_socket(*active, SOCK_IN, UString(output->identifier)) :
                            nullptr;
}

using SurfaceGroupPath = Span<const bNode *>;

struct SurfaceInput {
  const bNodeSocket *socket;
  Vector<const bNode *, 4> group;
};

static SurfaceInput resolve_surface_input(const bNodeSocket *socket, SurfaceGroupPath group)
{
  /* A bundle may enter or leave a group between Combine and Separate. Keep the path
   * with the resolved socket so subsequent inputs use the same group instance. */
  SurfaceInput input{socket, group};
  Vector<const NodeSeparateBundleItem *, 2> fields;
  for (int hop = 0; hop < 64 && input.socket && input.socket->link; hop++) {
    const bNodeLink &link = *input.socket->link;
    if (!link.is_used() || !(link.flag & NODE_LINK_VALID)) {
      break;
    }
    const bNodeSocket *output = link.fromsock;
    const bNode *from = link.fromnode;
    if (!from || !output || from->is_muted()) {
      break;
    }
    if (from->type_legacy == NODE_REROUTE) {
      input.socket = from->inputs.first();
    }
    else if (from->type_legacy == NODE_GROUP_INPUT && !input.group.is_empty()) {
      /* Group interfaces use identifiers, including when display names repeat. */
      input.socket = bke::node_find_socket(
          *input.group.pop_last(), SOCK_IN, UString(output->identifier));
    }
    else if (from->type_legacy == NODE_GROUP && from->id) {
      input.socket = group_output_input(*from, output);
      input.group.append(from);
    }
    else if (from->type_legacy == NODE_SEPARATE_BUNDLE && from->storage) {
      const auto &data = *static_cast<const NodeSeparateBundle *>(from->storage);
      if (!IndexRange(data.items_num).contains(output->index())) {
        break;
      }
      fields.append(&data.items[output->index()]);
      input.socket = from->inputs.first();
    }
    else if (from->type_legacy == NODE_COMBINE_BUNDLE && !fields.is_empty() && from->storage) {
      /* Like the shader inliner, match full storage keys, never positions or socket IDs. */
      const auto &data = *static_cast<const NodeCombineBundle *>(from->storage);
      const NodeSeparateBundleItem &field = *fields.pop_last();
      input.socket = nullptr;
      for (const int i : IndexRange(data.items_num)) {
        const NodeCombineBundleItem &item = data.items[i];
        if (!item.name || !field.name || !STREQ(item.name, field.name)) {
          continue;
        }
        if (item.socket_type == field.socket_type &&
            (item.socket_type != SOCK_VECTOR ||
             (item.vector_socket_dimensions ? item.vector_socket_dimensions : 3) ==
                 (field.vector_socket_dimensions ? field.vector_socket_dimensions : 3)))
        {
          input.socket = &from->input_socket(i);
        }
        break;
      }
    }
    else {
      break;
    }
  }
  if (!input.socket || !fields.is_empty()) {
    /* Leave conversions and computed bundles visible to GPU channel selection. */
    return {socket, group};
  }
  return input;
}

float3 eval_vector_socket(const bNode &node,
                          const char *name,
                          const float3 fallback,
                          SurfaceGroupPath group = {})
{
  const bNodeSocket *socket =
      resolve_surface_input(find_input_socket_typed(node, name, SOCK_VECTOR), group).socket;
  if (socket && socket->type == SOCK_VECTOR && !socket->link && socket->default_value) {
    const auto *val = static_cast<const bNodeSocketValueVector *>(socket->default_value);
    return sanitize_finite3(float3(val->value[0], val->value[1], val->value[2]), fallback);
  }
  return fallback;
}

bool eval_bool_socket(const bNodeSocket *socket, const bool fallback)
{
  if (socket && socket->type == SOCK_BOOLEAN && !socket->link && socket->default_value) {
    return static_cast<const bNodeSocketValueBoolean *>(socket->default_value)->value != 0;
  }
  return fallback;
}

ImageUser *resolve_image_user(blender::Image *ima,
                              const ImageUser *src_iuser,
                              const int cfra,
                              ImageUser &r_iuser,
                              int &r_framenr)
{
  if (ima == nullptr || src_iuser == nullptr) {
    r_framenr = 0;
    return nullptr;
  }
  r_iuser = *src_iuser;
  BKE_image_user_frame_calc(ima, &r_iuser, cfra);
  r_framenr = r_iuser.framenr;
  return &r_iuser;
}

float4 image_average_linear_color(blender::Image *ima,
                                  const ImageUser *src_iuser,
                                  ImageAverageCache &cache)
{
  if (ima == nullptr) {
    return float4(0.8f, 0.8f, 0.8f, 1.0f);
  }
  ImageUser resolved_iuser = {};
  int framenr = 0;
  ImageUser *iuser_ptr = resolve_image_user(
      ima, src_iuser, cache.current_frame, resolved_iuser, framenr);
  const ImageAvgKey cache_key{ima, framenr};
  void *lock = nullptr;
  /* Do not serialize file decoding in object_sync just to estimate a material parameter.
   * The draw manager loads uncached files in parallel before the following sync. No
   * provisional material or light proposal is dispatched while images are pending. */
  const bool try_only = cache.defer && ima->source == IMA_SRC_FILE && ima->type == IMA_TYPE_IMAGE;
  bool load_failed = false;
  ImBuf *ibuf = try_only ? BKE_image_acquire_ibuf_gpu(ima, iuser_ptr, &lock, &load_failed, true) :
                           BKE_image_acquire_ibuf(ima, iuser_ptr, &lock);
  if (try_only && !ibuf && !load_failed) {
    cache.pending.add(ima);
  }
  if (try_only && ibuf && (ibuf->userflags & IB_HOST_BUFFER_INVALID)) {
    /* The cache probe does not synchronize a GPU-edited image back to its CPU pixels. */
    BKE_image_release_ibuf(ima, ibuf, lock);
    ibuf = BKE_image_acquire_ibuf(ima, iuser_ptr, &lock);
  }
  if (ibuf == nullptr || ibuf->x <= 0 || ibuf->y <= 0) {
    if (ibuf != nullptr) {
      BKE_image_release_ibuf(ima, ibuf, lock);
    }
    if (const ImageAvgEntry *cached = cache.entries.lookup_ptr(cache_key)) {
      return cached->avg;
    }
    return float4(0.8f, 0.8f, 0.8f, 1.0f);
  }

  /* 仅当图像内容实际更新（changeset_id 变化）时重算 16x16 均值，拖拽物体时零像素读取。 */
  const int64_t cs = ibuf->full_update_changeset_id.load();
  if (const ImageAvgEntry *cached = cache.entries.lookup_ptr(cache_key)) {
    if (cached->changeset_id == cs) {
      BKE_image_release_ibuf(ima, ibuf, lock);
      return cached->avg;
    }
  }

  float4 avg(0.8f, 0.8f, 0.8f, 1.0f);
  {
    const float *fdata = ibuf->float_data();
    const uint8_t *bdata = ibuf->byte_data();
    const int w = ibuf->x;
    const int h = ibuf->y;
    const int ch = (ibuf->channels > 0) ? ibuf->channels : 4;
    const bool is_data = ibuf->colorspace_is_data();
    auto srgb_to_lin = [](float c) {
      return (c <= 0.04045f) ? (c / 12.92f) : powf((c + 0.055f) / 1.055f, 2.4f);
    };
    float4 sum(0.0f);
    int count = 0;
    const int grid = 16;
    for (int gy = 0; gy < grid; gy++) {
      const int py = std::min((gy * h) / grid + h / (2 * grid), h - 1);
      for (int gx = 0; gx < grid; gx++) {
        const int px = std::min((gx * w) / grid + w / (2 * grid), w - 1);
        const size_t idx = size_t(py) * size_t(w) + size_t(px);
        float4 px_col(0.0f, 0.0f, 0.0f, 1.0f);
        if (fdata != nullptr) {
          const float *p = fdata + idx * size_t(ch);
          px_col.x = p[0];
          px_col.y = (ch >= 2) ? p[1] : p[0];
          px_col.z = (ch >= 3) ? p[2] : p[0];
          px_col.w = (ch >= 4) ? p[3] : 1.0f;
        }
        else if (bdata != nullptr) {
          const uint8_t *p = bdata + idx * 4u;
          float r = float(p[0]) / 255.0f;
          float g = float(p[1]) / 255.0f;
          float b = float(p[2]) / 255.0f;
          float a = float(p[3]) / 255.0f;
          if (!is_data) {
            r = srgb_to_lin(r);
            g = srgb_to_lin(g);
            b = srgb_to_lin(b);
          }
          px_col = float4(r, g, b, a);
        }
        sum += px_col;
        count++;
      }
    }
    if (count > 0) {
      avg = sum / float(count);
    }
  }
  BKE_image_release_ibuf(ima, ibuf, lock);
  cache.entries.add_overwrite(cache_key, ImageAvgEntry{avg, cs});
  return avg;
}

float eval_float_socket_ptr(const bNodeSocket *socket,
                            const float fallback,
                            ImageAverageCache &cache,
                            int depth = 0,
                            SurfaceGroupPath parent_group = {},
                            bool *out_resolved = nullptr);

float eval_float_socket(const bNode &node,
                        const char *name,
                        const float fallback,
                        ImageAverageCache &cache,
                        int depth = 0,
                        SurfaceGroupPath parent_group = {},
                        bool *out_resolved = nullptr);

float4 eval_color_socket_ptr(const bNodeSocket *socket,
                             const float4 fallback,
                             ImageAverageCache &cache,
                             int depth = 0,
                             bool *out_resolved = nullptr,
                             SurfaceGroupPath parent_group = {})
{
  const SurfaceInput input = resolve_surface_input(socket, parent_group);
  socket = input.socket;
  parent_group = input.group;
  if (out_resolved) {
    *out_resolved = true;
  }
  if (socket == nullptr) {
    if (out_resolved) {
      *out_resolved = false;
    }
    return fallback;
  }
  if (socket->link == nullptr || !socket->link->is_used()) {
    if (socket->type == SOCK_RGBA && socket->default_value != nullptr) {
      const auto *val = static_cast<const bNodeSocketValueRGBA *>(socket->default_value);
      return sanitize_finite4(float4(val->value[0], val->value[1], val->value[2], val->value[3]),
                              fallback);
    }
    if (socket->type == SOCK_FLOAT && socket->default_value != nullptr) {
      const float v = static_cast<const bNodeSocketValueFloat *>(socket->default_value)->value;
      return sanitize_finite4(float4(v, v, v, 1.0f), fallback);
    }
    if (out_resolved) {
      *out_resolved = false;
    }
    return fallback;
  }
  const bNodeSocket *output = socket->link->fromsock;
  const bNode *src_ptr = unwrap_reroute(socket->link->fromnode, &output);
  if (depth > 8 || src_ptr == nullptr) {
    if (out_resolved) {
      *out_resolved = false;
    }
    return fallback;
  }
  const bNode &src = *src_ptr;
  if (STREQ(src.idname, "ShaderNodeAmbientOcclusion")) {
    return eval_color_socket_ptr(
        find_input_socket_typed(src, "Color", SOCK_RGBA),
        fallback,
        cache,
        depth + 1,
        out_resolved,
        parent_group);
  }
  if (STREQ(src.idname, "ShaderNodeTexImage")) {
    const ImageUser *iuser = src.storage ? &static_cast<const NodeTexImage *>(src.storage)->iuser :
                                           nullptr;
    return image_average_linear_color(reinterpret_cast<blender::Image *>(src.id), iuser, cache);
  }
  if (STREQ(src.idname, "ShaderNodeRGB")) {
    for (const bNodeSocket &out : src.outputs) {
      if (out.type == SOCK_RGBA && out.default_value != nullptr) {
        const auto *val = static_cast<const bNodeSocketValueRGBA *>(out.default_value);
        return sanitize_finite4(float4(val->value[0], val->value[1], val->value[2], val->value[3]),
                                fallback);
      }
    }
  }
  if (STREQ(src.idname, "ShaderNodeBlackbody")) {
    const float temp = eval_float_socket(
        src, "Temperature", 6500.0f, cache, depth + 1, parent_group);
    float4 color;
    IMB_colormanagement_blackbody_temperature_to_rgb(color, temp);
    return sanitize_finite4(color, fallback);
  }
  if (STREQ(src.idname, "ShaderNodeMix") || STREQ(src.idname, "ShaderNodeMixRGB")) {
    const bool is_legacy = STREQ(src.idname, "ShaderNodeMixRGB");
    if (!is_legacy && output && output->type == SOCK_FLOAT) {
      const float v = eval_float_socket_ptr(
          socket, fallback.x, cache, depth, input.group, out_resolved);
      return float4(v, v, v, 1.0f);
    }
    const auto *mix = is_legacy ? nullptr : static_cast<const NodeShaderMix *>(src.storage);
    bool fac_ok = true;
    float fac = eval_float_socket(src, "Factor", 0.5f, cache, depth + 1, input.group, &fac_ok);
    if (!mix || mix->clamp_factor) {
      fac = std::clamp(fac, 0.0f, 1.0f);
    }
    bool a_ok = true;
    bool b_ok = true;
    float4 a = eval_color_socket_ptr(
        find_input_socket_typed(src, is_legacy ? "Color1" : "A", SOCK_RGBA),
        fallback,
        cache,
        depth + 1,
        &a_ok,
        parent_group);
    const float4 b = eval_color_socket_ptr(
        find_input_socket_typed(src, is_legacy ? "Color2" : "B", SOCK_RGBA),
        fallback,
        cache,
        depth + 1,
        &b_ok,
        parent_group);
    if (out_resolved) {
      *out_resolved = fac_ok && a_ok && b_ok;
    }
    ramp_blend(mix ? mix->blend_type : src.custom1, a, fac, b);
    if (mix ? mix->clamp_result : (src.custom2 & SHD_MIXRGB_CLAMP)) {
      a = math::clamp(a, float4(0.0f), float4(1.0f));
    }
    return sanitize_finite4(a, fallback);
  }
  if (STREQ(src.idname, "ShaderNodeValToRGB") && src.storage != nullptr) {
    const ColorBand *coba = static_cast<const ColorBand *>(src.storage);
    if (coba->tot > 0) {
      bool fac_ok = true;
      const float fac = eval_float_socket(
          src, "Factor", 0.5f, cache, depth + 1, input.group, &fac_ok);
      float4 result;
      if (!fac_ok || !BKE_colorband_evaluate(coba, fac, result)) {
        /* For spatial inputs keep the proposal estimate, but do not use it to tint a texture. */
        if (out_resolved) {
          *out_resolved = false;
        }
        result = float4(0.0f);
        for (int i = 0; i < coba->tot; i++) {
          result += float4(coba->data[i].r, coba->data[i].g, coba->data[i].b, coba->data[i].a);
        }
        result /= float(coba->tot);
      }
      if (output && output->type == SOCK_FLOAT) {
        result = float4(result.w, result.w, result.w, 1.0f);
      }
      return sanitize_finite4(result, fallback);
    }
  }
  if (STREQ(src.idname, "ShaderNodeInvert")) {
    const float fac = std::clamp(
        eval_float_socket(src, "Factor", 1.0f, cache, depth + 1, parent_group), 0.0f, 1.0f);
    const float4 c = eval_color_socket_ptr(
        find_input_socket_typed(src, "Color", SOCK_RGBA),
        fallback,
        cache,
        depth + 1,
        out_resolved,
        parent_group);
    return sanitize_finite4(c * (1.0f - fac) + (float4(1.0f) - c) * fac, fallback);
  }
  if (STREQ(src.idname, "ShaderNodeGamma")) {
    const float g = std::max(
        eval_float_socket(src, "Gamma", 1.0f, cache, depth + 1, parent_group), 0.01f);
    const float4 c = math::max(
        eval_color_socket_ptr(
            find_input_socket_typed(src, "Color", SOCK_RGBA),
            fallback,
            cache,
            depth + 1,
            out_resolved,
            parent_group),
        float4(0.0f));
    return sanitize_finite4(float4(powf(c.x, g), powf(c.y, g), powf(c.z, g), c.w), fallback);
  }
  if (STREQ(src.idname, "ShaderNodeBrightContrast")) {
    // 使用 JSON 确认过的精确插槽标识符 Brightness / Bright 均可被 find_input_socket_typed 匹配
    const float bright = eval_float_socket(
        src, "Brightness", 0.0f, cache, depth + 1, parent_group);
    const float4 c = eval_color_socket_ptr(
        find_input_socket_typed(src, "Color", SOCK_RGBA),
        fallback,
        cache,
        depth + 1,
        out_resolved,
        parent_group);
    return sanitize_finite4(math::max(c + float4(bright, bright, bright, 0.0f), float4(0.0f)),
                            fallback);
  }
  if (STREQ(src.idname, "ShaderNodeHueSaturation")) {
    const float4 c = eval_color_socket_ptr(
        find_input_socket_typed(src, "Color", SOCK_RGBA),
        fallback,
        cache,
        depth + 1,
        out_resolved,
        parent_group);
    auto parameter = [&](const char *name, float default_value) {
      bool resolved = true;
      const float v = eval_float_socket(
          src, name, default_value, cache, depth + 1, input.group, &resolved);
      if (out_resolved && !resolved) {
        *out_resolved = false;
      }
      return v;
    };
    float3 hsv, adjusted;
    rgb_to_hsv_v(c, hsv);
    hsv.x = math::fract(hsv.x + parameter("Hue", 0.5f) + 0.5f);
    hsv.y = std::clamp(hsv.y * parameter("Saturation", 1.0f), 0.0f, 1.0f);
    hsv.z *= parameter("Value", 1.0f);
    hsv_to_rgb_v(hsv, adjusted);
    const float3 rgb = math::interpolate(float3(c), adjusted, parameter("Factor", 1.0f));
    return sanitize_finite4(float4(math::max(rgb, float3(0.0f)), c.w), fallback);
  }
  if (STREQ(src.idname, "ShaderNodeCombineColor") || STREQ(src.idname, "ShaderNodeCombineRGB")) {
    const char *r_name = STREQ(src.idname, "ShaderNodeCombineRGB") ? "R" : "Red";
    const char *g_name = STREQ(src.idname, "ShaderNodeCombineRGB") ? "G" : "Green";
    const char *b_name = STREQ(src.idname, "ShaderNodeCombineRGB") ? "B" : "Blue";
    return sanitize_finite4(
        float4(eval_float_socket(src, r_name, 0.5f, cache, depth + 1, parent_group),
               eval_float_socket(src, g_name, 0.5f, cache, depth + 1, parent_group),
               eval_float_socket(src, b_name, 0.5f, cache, depth + 1, parent_group),
               1.0f),
        fallback);
  }
  /* 程序化纹理接到 Base Color / Emission Color 时给中性灰，避免整块纯黑或纯白。 */
  if (STREQ(src.idname, "ShaderNodeTexNoise") || STREQ(src.idname, "ShaderNodeTexVoronoi") ||
      STREQ(src.idname, "ShaderNodeTexWave") || STREQ(src.idname, "ShaderNodeTexChecker") ||
      STREQ(src.idname, "ShaderNodeTexGradient") || STREQ(src.idname, "ShaderNodeTexMusgrave") ||
      STREQ(src.idname, "ShaderNodeTexMagic") || STREQ(src.idname, "ShaderNodeTexWhiteNoise"))
  {
    return float4(0.5f, 0.5f, 0.5f, 1.0f);
  }
  // 遇到未支持的节点时标记为未解析，后续禁止拿默认值 0.8 除以暗贴图均值
  if (out_resolved) {
    *out_resolved = false;
  }
  return fallback;
}

float4 eval_color_socket(const bNode &node,
                         const char *name,
                         const float4 fallback,
                         ImageAverageCache &cache,
                         int depth = 0,
                         bool *out_resolved = nullptr,
                         SurfaceGroupPath parent_group = {})
{
  return eval_color_socket_ptr(find_input_socket_typed(node, name, SOCK_RGBA),
                               fallback,
                               cache,
                               depth,
                               out_resolved,
                               parent_group);
}

float eval_float_socket_ptr(const bNodeSocket *socket,
                            const float fallback,
                            ImageAverageCache &cache,
                            int depth,
                            SurfaceGroupPath parent_group,
                            bool *out_resolved)
{
  const SurfaceInput input = resolve_surface_input(socket, parent_group);
  socket = input.socket;
  parent_group = input.group;
  if (out_resolved) {
    *out_resolved = true;
  }
  if (socket == nullptr) {
    if (out_resolved) {
      *out_resolved = false;
    }
    return fallback;
  }
  if (socket->link == nullptr || !socket->link->is_used()) {
    if (socket->type == SOCK_FLOAT && socket->default_value != nullptr) {
      return sanitize_finite(
          static_cast<const bNodeSocketValueFloat *>(socket->default_value)->value, fallback);
    }
    if (out_resolved) {
      *out_resolved = false;
    }
    return fallback;
  }
  const bNodeSocket *output = socket->link->fromsock;
  const bNode *src_ptr = unwrap_reroute(socket->link->fromnode, &output);
  if (depth > 8 || src_ptr == nullptr) {
    if (out_resolved) {
      *out_resolved = false;
    }
    return fallback;
  }
  const bNode &src = *src_ptr;
  if (STREQ(src.idname, "ShaderNodeValue")) {
    for (const bNodeSocket &out : src.outputs) {
      if (out.type == SOCK_FLOAT && out.default_value != nullptr) {
        return sanitize_finite(
            static_cast<const bNodeSocketValueFloat *>(out.default_value)->value, fallback);
      }
    }
  }
  if (STREQ(src.idname, "ShaderNodeTexImage")) {
    const ImageUser *iuser = src.storage ? &static_cast<const NodeTexImage *>(src.storage)->iuser :
                                           nullptr;
    const float4 col = image_average_linear_color(
        reinterpret_cast<blender::Image *>(src.id), iuser, cache);
    return 0.2126f * col.x + 0.7152f * col.y + 0.0722f * col.z;
  }
  if (STREQ(src.idname, "ShaderNodeMath") && src.storage == nullptr) {
    float vals[3] = {0.5f, 0.5f, 0.5f};
    bool res_ok = true;
    int vi = 0;
    for (const bNodeSocket &sock : src.inputs) {
      if (sock.type == SOCK_FLOAT && vi < 3) {
        bool ok = true;
        vals[vi] = eval_float_socket_ptr(&sock, 0.5f, cache, depth + 1, parent_group, &ok);
        res_ok &= ok;
        vi++;
      }
    }
    if (out_resolved) {
      *out_resolved = res_ok;
    }
    float out_v = vals[0];
    switch (src.custom1) {
      case NODE_MATH_ADD:
        out_v = vals[0] + vals[1];
        break;
      case NODE_MATH_SUBTRACT:
        out_v = vals[0] - vals[1];
        break;
      case NODE_MATH_MULTIPLY:
        out_v = vals[0] * vals[1];
        break;
      case NODE_MATH_DIVIDE:
        out_v = (fabsf(vals[1]) > 1e-6f) ? (vals[0] / vals[1]) : 0.0f;
        break;
      case NODE_MATH_POWER:
        out_v = powf(std::max(vals[0], 0.0f), vals[1]);
        break;
      case NODE_MATH_MINIMUM:
        out_v = std::min(vals[0], vals[1]);
        break;
      case NODE_MATH_MAXIMUM:
        out_v = std::max(vals[0], vals[1]);
        break;
      case NODE_MATH_MULTIPLY_ADD:
        out_v = vals[0] * vals[1] + vals[2];
        break;
      case NODE_MATH_ABSOLUTE:
        out_v = fabsf(vals[0]);
        break;
      case NODE_MATH_LESS_THAN:
        out_v = (vals[0] < vals[1]) ? 1.0f : 0.0f;
        break;
      case NODE_MATH_GREATER_THAN:
        out_v = (vals[0] > vals[1]) ? 1.0f : 0.0f;
        break;
      default:
        out_v = vals[0];
        break;
    }
    if ((src.custom2 & SHD_MATH_CLAMP) != 0) {
      out_v = std::clamp(out_v, 0.0f, 1.0f);
    }
    return sanitize_finite(out_v, fallback);
  }
  if (STREQ(src.idname, "ShaderNodeMapRange")) {
    bool ok = true;
    const float val = eval_float_socket(src, "Value", 0.5f, cache, depth + 1, parent_group, &ok);
    const float fmin = eval_float_socket(src, "From Min", 0.0f, cache, depth + 1, parent_group);
    const float fmax = eval_float_socket(src, "From Max", 1.0f, cache, depth + 1, parent_group);
    const float tmin = eval_float_socket(src, "To Min", 0.0f, cache, depth + 1, parent_group);
    const float tmax = eval_float_socket(src, "To Max", 1.0f, cache, depth + 1, parent_group);
    if (out_resolved) {
      *out_resolved = ok;
    }
    const auto *storage = static_cast<const NodeMapRange *>(src.storage);
    const bool clamp_out = (storage != nullptr) ? (storage->clamp != 0) : (src.custom2 != 0);
    float out_v = 0.0f;
    if (fmax != fmin) {
      const float t = (val - fmin) / (fmax - fmin);
      out_v = tmin + t * (tmax - tmin);
    }
    if (clamp_out) {
      out_v = std::clamp(out_v, std::min(tmin, tmax), std::max(tmin, tmax));
    }
    return sanitize_finite(out_v, fallback);
  }
  /* Use the active color output for linked float inputs too. A color Mix has a second,
   * inactive pair of float inputs with the same display names. */
  if (src.type_legacy == SH_NODE_VALTORGB ||
      (output && output->type == SOCK_RGBA &&
       ELEM(src.type_legacy,
            SH_NODE_MIX,
            SH_NODE_MIX_RGB_LEGACY,
            SH_NODE_HUE_SAT,
            SH_NODE_INVERT,
            SH_NODE_RGB)))
  {
    const float4 color = eval_color_socket_ptr(
        socket, float4(fallback), cache, depth, out_resolved, parent_group);
    return sanitize_finite(output && output->type == SOCK_FLOAT ?
                               color.x : IMB_colormanagement_get_luminance(color),
                           fallback);
  }
  if (STREQ(src.idname, "ShaderNodeMix")) {
    bool f_ok = true, a_ok = true, b_ok = true;
    const auto *storage = static_cast<const NodeShaderMix *>(src.storage);
    const bool clamp_fac = (storage != nullptr) ? (storage->clamp_factor != 0) : true;
    float fac = eval_float_socket(src, "Factor", 0.5f, cache, depth + 1, parent_group, &f_ok);
    if (clamp_fac) {
      fac = std::clamp(fac, 0.0f, 1.0f);
    }
    const float a = eval_float_socket(src, "A", fallback, cache, depth + 1, parent_group, &a_ok);
    const float b = eval_float_socket(src, "B", fallback, cache, depth + 1, parent_group, &b_ok);
    if (out_resolved) {
      *out_resolved = f_ok && a_ok && b_ok;
    }
    return sanitize_finite(a * (1.0f - fac) + b * fac, fallback);
  }
  if (STREQ(src.idname, "ShaderNodeClamp")) {
    bool ok = true;
    const float v = eval_float_socket(src, "Value", 0.5f, cache, depth + 1, parent_group, &ok);
    const float mn = eval_float_socket(src, "Min", 0.0f, cache, depth + 1, parent_group);
    const float mx = eval_float_socket(src, "Max", 1.0f, cache, depth + 1, parent_group);
    if (out_resolved) {
      *out_resolved = ok;
    }
    const float out_v = (src.custom1 == NODE_CLAMP_RANGE && mn > mx) ?
                            std::clamp(v, mx, mn) :
                            std::min(std::max(v, mn), mx);
    return sanitize_finite(out_v, fallback);
  }
  if (STREQ(src.idname, "ShaderNodeRGBToBW")) {
    const float4 c = eval_color_socket(
        src, "Color", float4(fallback), cache, depth + 1, out_resolved, parent_group);
    return sanitize_finite(0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z, fallback);
  }
  if (STREQ(src.idname, "ShaderNodeSeparateColor") ||
      STREQ(src.idname, "ShaderNodeSeparateRGB"))
  {
    const float4 c = eval_color_socket(
        src,
        STREQ(src.idname, "ShaderNodeSeparateRGB") ? "Image" : "Color",
        float4(0.5f),
        cache,
        depth + 1,
        out_resolved,
        parent_group);
    const char *out_name = output ? output->name : "Red";
    if (STREQ(out_name, "Green") || STREQ(out_name, "G")) {
      return sanitize_finite(c.y, fallback);
    }
    if (STREQ(out_name, "Blue") || STREQ(out_name, "B")) {
      return sanitize_finite(c.z, fallback);
    }
    if (STREQ(out_name, "Alpha") || STREQ(out_name, "A")) {
      return sanitize_finite(c.w, fallback);
    }
    return sanitize_finite(c.x, fallback);
  }
  /* 程序化纹理无法在 CPU 侧求逐像素值，用中性 0.5 让参数保持在可用区间并标记未解析。 */
  if (STREQ(src.idname, "ShaderNodeTexNoise") || STREQ(src.idname, "ShaderNodeTexVoronoi") ||
      STREQ(src.idname, "ShaderNodeTexWave") || STREQ(src.idname, "ShaderNodeTexChecker") ||
      STREQ(src.idname, "ShaderNodeTexGradient") || STREQ(src.idname, "ShaderNodeTexMusgrave") ||
      STREQ(src.idname, "ShaderNodeTexMagic") || STREQ(src.idname, "ShaderNodeTexWhiteNoise") ||
      STREQ(src.idname, "ShaderNodeNewGeometry") || STREQ(src.idname, "ShaderNodeTexCoord") ||
      STREQ(src.idname, "ShaderNodeAttribute"))
  {
    if (out_resolved) {
      *out_resolved = false;
    }
    return 0.5f;
  }
  if (STREQ(src.idname, "ShaderNodeFresnel") || STREQ(src.idname, "ShaderNodeLayerWeight")) {
    if (out_resolved) {
      *out_resolved = false;
    }
    return 0.15f;
  }
  if (out_resolved) {
    *out_resolved = false;
  }
  return fallback;
}

float eval_float_socket(const bNode &node,
                        const char *name,
                        const float fallback,
                        ImageAverageCache &cache,
                        int depth,
                        SurfaceGroupPath parent_group,
                        bool *out_resolved)
{
  const bNodeSocket *socket = find_input_socket_typed(node, name, SOCK_FLOAT);
  return eval_float_socket_ptr(socket, fallback, cache, depth, parent_group, out_resolved);
}

struct TexSlotInfo {
  const blender::Image *image = nullptr;
  ImageUser iuser = {};
  bool has_iuser = false;
  bool closest = false;
  int channel = 4; /* 0=R, 1=G, 2=B, 3=A, 4=RGB/Luma */
  float2 uv_scale = float2(1.0f);
  float2 uv_offset = float2(0.0f);
  float uv_rot = 0.0f;
  float normal_strength = 1.0f;
};

void extract_uv_mapping(const bNode &tex_node, TexSlotInfo &info)
{
  const bNodeSocket *vec_sock = bke::node_find_socket(tex_node, SOCK_IN, UString("Vector"));
  if (vec_sock == nullptr || vec_sock->link == nullptr) {
    return;
  }
  const bNode *map_node = unwrap_reroute(vec_sock->link->fromnode);
  if (map_node != nullptr && STREQ(map_node->idname, "ShaderNodeMapping")) {
    const float3 loc = eval_vector_socket(*map_node, "Location", float3(0.0f));
    const float3 rot = eval_vector_socket(*map_node, "Rotation", float3(0.0f));
    const float3 scl = eval_vector_socket(*map_node, "Scale", float3(1.0f));
    info.uv_scale = float2(scl.x, scl.y);
    info.uv_offset = float2(loc.x, loc.y);
    info.uv_rot = rot.z;
  }
}

TexSlotInfo find_socket_image(const bNodeSocket *socket,
                              const int preferred_type,
                              ImageAverageCache &cache,
                              SurfaceGroupPath group,
                              int depth = 0)
{
  TexSlotInfo out;
  const SurfaceInput input = resolve_surface_input(socket, group);
  socket = input.socket;
  if (socket == nullptr || !socket->link || !socket->link->is_used() || depth > 8) {
    return out;
  }
  const bNodeSocket *output = socket->link->fromsock;
  const bNode *src = unwrap_reroute(socket->link->fromnode, &output);
  if (src == nullptr) {
    return out;
  }
  const char *from_name = output ? output->name : "";
  int link_channel = 4;
  if (STREQ(from_name, "Alpha") || STREQ(from_name, "A")) {
    link_channel = 3;
  }
  else if (STREQ(from_name, "Red") || STREQ(from_name, "R")) {
    link_channel = 0;
  }
  else if (STREQ(from_name, "Green") || STREQ(from_name, "G")) {
    link_channel = 1;
  }
  else if (STREQ(from_name, "Blue") || STREQ(from_name, "B")) {
    link_channel = 2;
  }

  if (STREQ(src->idname, "ShaderNodeTexImage")) {
    out.image = reinterpret_cast<const blender::Image *>(src->id);
    if (src->storage != nullptr) {
      const auto *tex = static_cast<const NodeTexImage *>(src->storage);
      out.iuser = tex->iuser;
      out.has_iuser = true;
      out.closest = (tex->interpolation == SHD_INTERP_CLOSEST);
    }
    out.channel = link_channel;
    extract_uv_mapping(*src, out);
    return out;
  }
  auto image = [&](const char *input_name, int type) {
    return find_socket_image(
        find_input_socket_typed(*src, input_name, type), type, cache, input.group, depth + 1);
  };
  if (STREQ(src->idname, "ShaderNodeNormalMap")) {
    out = image("Color", SOCK_RGBA);
    out.normal_strength = std::clamp(
        eval_float_socket(*src, "Strength", 1.0f, cache, 0, input.group), 0.0f, 4.0f);
    return out;
  }
  if (STREQ(src->idname, "ShaderNodeAmbientOcclusion")) {
    return image("Color", SOCK_RGBA);
  }
  if (STREQ(src->idname, "ShaderNodeSeparateColor") || STREQ(src->idname, "ShaderNodeSeparateRGB"))
  {
    out = image(STREQ(src->idname, "ShaderNodeSeparateRGB") ? "Image" : "Color", SOCK_RGBA);
    out.channel = (link_channel < 4) ? link_channel : 0;
    return out;
  }
  if (STREQ(src->idname, "ShaderNodeRGBToBW")) {
    out = image("Color", SOCK_RGBA);
    out.channel = 4;
    return out;
  }
  if (STREQ(src->idname, "ShaderNodeMapRange") || STREQ(src->idname, "ShaderNodeClamp")) {
    return image("Value", SOCK_FLOAT);
  }
  if (STREQ(src->idname, "ShaderNodeInvert") || STREQ(src->idname, "ShaderNodeGamma") ||
      STREQ(src->idname, "ShaderNodeBrightContrast") ||
      STREQ(src->idname, "ShaderNodeHueSaturation"))
  {
    return image("Color", SOCK_RGBA);
  }
  if (STREQ(src->idname, "ShaderNodeRGBCurve") || STREQ(src->idname, "ShaderNodeRGBCurves")) {
    return image("Color", SOCK_RGBA);
  }
  if (STREQ(src->idname, "ShaderNodeMix") || STREQ(src->idname, "ShaderNodeMixRGB")) {
    const bool is_legacy = STREQ(src->idname, "ShaderNodeMixRGB");
    TexSlotInfo a = image(is_legacy ? "Color1" : "A", preferred_type);
    if (a.image != nullptr) {
      return a;
    }
    return image(is_legacy ? "Color2" : "B", preferred_type);
  }
  return out;
}

struct ExtractedMaterial {
  float chiang_weight = 0.0f;
  float radial_roughness = 0.3f;
  float4 base_color = float4(0.8f, 0.8f, 0.8f, 1.0f);
  float roughness = 0.5f;
  float diffuse_roughness = 0.0f;
  float metallic = 0.0f;
  float transmission = 0.0f;
  float ior = 1.5f;
  float coat_weight = 0.0f;
  float coat_roughness = 0.03f;
  float coat_ior = 1.5f;
  float3 coat_tint = float3(1.0f);
  float specular_ior_level = 0.5f;
  float3 specular_tint = float3(1.0f);
  float anisotropic = 0.0f;
  float anisotropic_rotation = 0.0f;
  float sheen_weight = 0.0f;
  float sheen_roughness = 0.5f;
  float3 sheen_tint = float3(1.0f);
  float subsurface_weight = 0.0f;
  float3 subsurface_radius = float3(1.0f, 0.2f, 0.1f);
  float subsurface_scale = 0.005f;
  float subsurface_anisotropy = 0.0f;
  bool subsurface_legacy = false;
  float thin_film_thickness = 0.0f;
  float thin_film_ior = 1.33f;
  float alpha = 1.0f;
  float3 emission = float3(0.0f);
  float dispersion_inv_abbe = 0.0f;
  bool thin_walled = false;
  bool is_fallback = true;
  bool is_translucent = false;
  float3 translucent_color = float3(0.8f, 0.8f, 0.8f);
  bool uses_principled_npr = false;
  bool preshaded = false;
  bool dynamic_emission = false;
  bool transparent_closure = false;
  bool base_color_resolved = true;
  bool is_unlit = false;
  bool camera_ray_transparent = false;
  bool shadow_ray_transparent = false;
  bool pure_white_transparent = false;
  bool pure_emission_only = false;
  bool shadow_white_transparent_add = false;
  bool diffuse_ray_transparent = false;
  bool glossy_ray_transparent = false;
  bool transmission_ray_transparent = false;
  bool diffuse_only = false;
  uint glossy_flags = 0u;
  uint surface_channels = 0;
  const bNode *ray_length_map_node = nullptr;
  bool ray_length_invert = false;

  TexSlotInfo base_color_tex;
  TexSlotInfo roughness_tex;
  TexSlotInfo metallic_tex;
  TexSlotInfo normal_tex;
  TexSlotInfo emission_tex;
  TexSlotInfo alpha_tex;
  TexSlotInfo transmission_tex;
  float3 volume_att_color = float3(1.0f);
  float volume_att_dist = 1.0e6f;

  int texture_channels() const
  {
    return (roughness_tex.channel & 0xF) | ((metallic_tex.channel & 0xF) << 4) |
           ((alpha_tex.channel & 0xF) << 8) | ((transmission_tex.channel & 0xF) << 12) |
           (int(base_color_tex.closest) << 16) | (int(alpha_tex.closest) << 17) |
           (int(transmission_tex.closest) << 18) | (int(emission_tex.closest) << 19) |
           (int(roughness_tex.closest) << 20) | (int(metallic_tex.closest) << 21) |
           (int(normal_tex.closest) << 22);
  }
};

static void set_unconnected_black(ExtractedMaterial &em)
{
  em.base_color = float4(0.0f, 0.0f, 0.0f, 1.0f);
  em.roughness = 1.0f;
  em.metallic = 0.0f;
  em.specular_ior_level = 0.0f;
  em.emission = float3(0.0f);
  em.is_fallback = false;
  em.is_unlit = true;
}

static bool casts_transparent_shadow(const blender::Material &material, const ExtractedMaterial &em)
{
  const bool alpha_shadow = (material.blend_flag & MA_BL_TRANSPARENT_SHADOW) != 0;
  return em.transmission > 0.25f || em.transparent_closure ||
         (alpha_shadow && (em.transmission > 0.05f || em.alpha < 0.995f));
}

struct ExtractedVolume {
  float3 sigma_s = float3(0.0f);
  float3 sigma_a = float3(0.0f);
  float3 emission = float3(0.0f);
  float3 scatter_tint = float3(0.5f);
  float3 absorb_tint = float3(0.5f);
  float anisotropy = 0.0f;
  float blackbody_intensity = 0.0f;
  float3 blackbody_tint = float3(1.0f);
  float temperature_kelvin = 1000.0f;
  bool valid = false;
  bool hide_camera = false;
};

enum PtLightPathRayType {
  PT_LP_CAMERA = 0,
  PT_LP_SHADOW = 1,
  PT_LP_DIFFUSE = 2,
  PT_LP_GLOSSY = 3,
  PT_LP_TRANSMISSION = 4,
};

struct FloatInterval {
  float lo;
  float hi;
};

static bool node_tree_is_instance_dependent(const bNodeTree *ntree, int depth = 0)
{
  if (ntree == nullptr || depth > 8) {
    return false;
  }
  ntree->ensure_topology_cache();
  for (const bNode &n : ntree->nodes) {
    if (n.flag & NODE_MUTED) {
      continue;
    }
    if (ELEM(n.type_legacy,
             SH_NODE_OBJECT_INFO,
             SH_NODE_AMBIENT_OCCLUSION,
             SH_NODE_BEVEL,
             SH_NODE_CAMERA,
             SH_NODE_FRESNEL,
             SH_NODE_LAYER_WEIGHT,
             SH_NODE_WORLD_TO_TANGENT,
             SH_NODE_SHADERTORGB,
             SH_NODE_NPR_INPUT,
             SH_NODE_RENDER_INFO,
             SH_NODE_SCREENSPACE_INFO))
    {
      return true;
    }
    if (STREQ(n.idname, "ShaderNodeLightProbeColor")) {
      return true;
    }
    if (n.type_legacy == SH_NODE_NEW_GEOMETRY) {
      for (const bNodeSocket &o : n.outputs) {
        if (!o.is_directly_linked()) {
          continue;
        }
        if (STREQ(o.identifier, "Position") || STREQ(o.identifier, "Normal") ||
            STREQ(o.identifier, "True Normal") || STREQ(o.identifier, "Incoming") ||
            STREQ(o.identifier, "Tangent"))
        {
          return true;
        }
      }
    }
    if (n.type_legacy == SH_NODE_TEX_COORD) {
      for (const bNodeSocket &o : n.outputs) {
        if (!o.is_directly_linked()) {
          continue;
        }
        if (STREQ(o.identifier, "Object") || STREQ(o.identifier, "Camera") ||
            STREQ(o.identifier, "Window") || STREQ(o.identifier, "Reflection"))
        {
          return true;
        }
      }
    }
    if (n.type_legacy == SH_NODE_LIGHT_PATH) {
      for (const bNodeSocket &o : n.outputs) {
        if (o.is_directly_linked() && STREQ(o.identifier, "Ray Length")) {
          return true;
        }
      }
    }
    if (n.type_legacy == SH_NODE_VECT_TRANSFORM) {
      return true;
    }
    if (n.type_legacy == SH_NODE_ATTRIBUTE && n.storage != nullptr) {
      const auto *attr = static_cast<const NodeShaderAttribute *>(n.storage);
      if (ELEM(attr->type, SHD_ATTRIBUTE_INSTANCER, SHD_ATTRIBUTE_VIEW_LAYER)) {
        return true;
      }
    }
    if (n.type_legacy == NODE_GROUP && n.id != nullptr) {
      if (node_tree_is_instance_dependent(reinterpret_cast<const bNodeTree *>(n.id), depth + 1)) {
        return true;
      }
    }
  }
  return false;
}

static bool node_tree_socket_is_camera_view_dependent(const bNodeTree &ntree,
                                                     Span<const bNodeSocket *> start_sockets,
                                                     const int depth,
                                                     Set<const bNodeTree *> &active_trees,
                                                     Set<StringRef> *r_used_group_inputs)
{
  if (depth > 32 || start_sockets.is_empty() || !active_trees.add(&ntree)) {
    return false;
  }
  ntree.ensure_topology_cache();

  Vector<const bNodeSocket *> pending;
  Set<const bNodeSocket *> visited_sockets;
  for (const bNodeSocket *sock : start_sockets) {
    if (sock != nullptr) {
      pending.append(sock);
    }
  }

  bool result = false;
  while (!pending.is_empty()) {
    const bNodeSocket *input = pending.pop_last();
    if (!input->is_available() || !visited_sockets.add(input)) {
      continue;
    }
    for (const bNodeLink *link : input->directly_linked_links()) {
      if (link == nullptr || !link->is_used() || link->fromnode == nullptr ||
          link->fromsock == nullptr)
      {
        continue;
      }
      const bNode *node = link->fromnode;
      const bNodeSocket *from_sock = link->fromsock;
      if (node->flag & NODE_MUTED) {
        for (const bNodeInternalLink &internal_link : node->internal_links()) {
          if (internal_link.out == from_sock && internal_link.in != nullptr) {
            pending.append(internal_link.in);
          }
        }
        continue;
      }
      if (node->type_legacy == NODE_REROUTE) {
        if (!node->inputs.is_empty()) {
          pending.append(node->inputs.first());
        }
        continue;
      }
      if (node->type_legacy == NODE_GROUP_INPUT) {
        if (r_used_group_inputs != nullptr) {
          r_used_group_inputs->add(from_sock->identifier);
        }
        continue;
      }
      if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
        const auto *group_tree = reinterpret_cast<const bNodeTree *>(node->id);
        group_tree->ensure_topology_cache();
        Vector<const bNodeSocket *> group_outputs;
        for (const bNode *gnode : group_tree->all_nodes()) {
          if (gnode->type_legacy == NODE_GROUP_OUTPUT && (gnode->flag & NODE_DO_OUTPUT)) {
            for (const bNodeSocket *gsock : gnode->input_sockets()) {
              if (StringRef(gsock->identifier) == StringRef(from_sock->identifier)) {
                group_outputs.append(gsock);
              }
            }
          }
        }
        Set<StringRef> used_inputs;
        if (node_tree_socket_is_camera_view_dependent(
                *group_tree, group_outputs, depth + 1, active_trees, &used_inputs))
        {
          result = true;
          break;
        }
        for (const bNodeSocket *gsock : node->input_sockets()) {
          if (used_inputs.contains(StringRef(gsock->identifier))) {
            pending.append(gsock);
          }
        }
        continue;
      }
      if (ELEM(node->type_legacy,
               SH_NODE_CAMERA,
               SH_NODE_RENDER_INFO,
               SH_NODE_SCREENSPACE_INFO,
               SH_NODE_NPR_INPUT,
               SH_NODE_NPR_RIM,
               SH_NODE_CUSTOM_NPR_SURFACE,
               SH_NODE_PRINCIPLED_NPR))
      {
        result = true;
        break;
      }
      if (STREQ(node->idname, "ShaderNodeObjectTransform") ||
          STREQ(node->idname, "ShaderNodeLightProbeColor") ||
          STREQ(node->idname, "ShaderNodePrincipledNPRV2"))
      {
        result = true;
        break;
      }
      if (node->type_legacy == SH_NODE_TEX_COORD) {
        if (STREQ(from_sock->identifier, "Camera") || STREQ(from_sock->identifier, "Window") ||
            STREQ(from_sock->identifier, "Reflection"))
        {
          result = true;
          break;
        }
        continue;
      }
      if (node->type_legacy == SH_NODE_VECT_TRANSFORM) {
        if (node->storage != nullptr) {
          const auto *vt = static_cast<const NodeShaderVectTransform *>(node->storage);
          if (vt->convert_from == SHD_VECT_TRANSFORM_SPACE_CAMERA ||
              vt->convert_to == SHD_VECT_TRANSFORM_SPACE_CAMERA)
          {
            result = true;
            break;
          }
        }
        /* Non-camera vector transforms still depend on their input vector. */
      }
      for (const bNodeSocket *child_in : node->input_sockets()) {
        pending.append(child_in);
      }
    }
    if (result) {
      break;
    }
  }
  active_trees.remove(&ntree);
  return result;
}

static bool node_tree_is_camera_view_dependent(const bNodeTree *ntree,
                                               const bNode *output_override)
{
  if (ntree == nullptr) {
    return false;
  }
  ntree->ensure_topology_cache();
  Vector<const bNodeSocket *> root_sockets;
  if (const bNodeSocket *ray_sock = ray_surface_socket(*ntree)) {
    root_sockets.append(ray_sock);
  }
  if (const bNode *output = output_override ? output_override :
                                              ntreeShaderOutputNode(const_cast<bNodeTree *>(ntree),
                                                                    SHD_OUTPUT_EEVEE))
  {
    if (output->type_legacy == SH_NODE_OUTPUT_MATERIAL) {
      if (const bNodeSocket *surf_sock = bke::node_find_socket(
              *output, SOCK_IN, UString("Surface")))
      {
        if (surf_sock->link && surf_sock->link->is_used()) {
          root_sockets.append(surf_sock);
        }
      }
    }
  }
  if (root_sockets.is_empty()) {
    return false;
  }
  Set<const bNodeTree *> active_trees;
  return node_tree_socket_is_camera_view_dependent(*ntree, root_sockets, 0, active_trees, nullptr);
}

static bool node_tree_reads_ray_length(const bNodeTree *ntree, int depth = 0)
{
  if (ntree == nullptr || depth > 8) {
    return false;
  }
  ntree->ensure_topology_cache();
  for (const bNode &n : ntree->nodes) {
    if (n.flag & NODE_MUTED) {
      continue;
    }
    if (n.type_legacy == SH_NODE_LIGHT_PATH) {
      for (const bNodeSocket &o : n.outputs) {
        if (o.is_directly_linked() && STREQ(o.identifier, "Ray Length")) {
          return true;
        }
      }
    }
    if (n.type_legacy == NODE_GROUP && n.id != nullptr) {
      if (node_tree_reads_ray_length(reinterpret_cast<const bNodeTree *>(n.id), depth + 1)) {
        return true;
      }
    }
  }
  return false;
}

static bool socket_reads_ray_length_direct(const bNodeSocket *sock, int depth = 0)
{
  if (sock == nullptr || sock->link == nullptr || depth > 8) {
    return false;
  }
  const bNode *src = unwrap_reroute(sock->link->fromnode);
  if (src == nullptr) {
    return false;
  }
  if (src->type_legacy == SH_NODE_LIGHT_PATH && sock->link->fromsock != nullptr) {
    return STREQ(sock->link->fromsock->identifier, "Ray Length");
  }
  return false;
}

static const bNode *find_ray_length_map_range(const bNodeSocket *sock, int depth = 0)
{
  if (sock == nullptr || sock->link == nullptr || depth > 12) {
    return nullptr;
  }
  const bNode *src = unwrap_reroute(sock->link->fromnode);
  if (src == nullptr) {
    return nullptr;
  }
  if (STREQ(src->idname, "ShaderNodeMapRange")) {
    if (socket_reads_ray_length_direct(find_input_socket_typed(*src, "Value", SOCK_FLOAT))) {
      return src;
    }
    return nullptr;
  }
  if (STREQ(src->idname, "ShaderNodeMath") &&
      (src->custom1 == NODE_MATH_MULTIPLY || src->custom1 == NODE_MATH_MINIMUM))
  {
    for (const bNodeSocket &in : src->inputs) {
      if (in.type == SOCK_FLOAT) {
        if (const bNode *mr = find_ray_length_map_range(&in, depth + 1)) {
          return mr;
        }
      }
    }
  }
  return nullptr;
}

static float eval_mesh_attr_float_socket(const bNodeSocket *sock,
                                         const Mesh *mesh,
                                         ImageAverageCache &cache,
                                         int depth = 0)
{
  if (sock == nullptr || depth > 10) {
    return 0.0f;
  }
  if (sock->link == nullptr) {
    if (sock->type == SOCK_FLOAT && sock->default_value != nullptr) {
      return sanitize_finite(
          static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value, 0.0f);
    }
    return 0.0f;
  }
  const bNode *src = unwrap_reroute(sock->link->fromnode);
  if (src == nullptr) {
    return 0.0f;
  }
  if (STREQ(src->idname, "ShaderNodeValue")) {
    for (const bNodeSocket &o : src->outputs) {
      if (o.type == SOCK_FLOAT && o.default_value != nullptr) {
        return sanitize_finite(
            static_cast<const bNodeSocketValueFloat *>(o.default_value)->value, 0.0f);
      }
    }
    return 0.0f;
  }
  if (STREQ(src->idname, "ShaderNodeAttribute") && src->storage != nullptr && mesh != nullptr) {
    const auto *attr = static_cast<const NodeShaderAttribute *>(src->storage);
    if (attr->name[0] != '\0') {
      const bke::AttributeAccessor attrs = mesh->attributes();
      const bke::AttributeReader<float> va = attrs.lookup<float>(attr->name);
      if (va && !va.varray.is_empty()) {
        const int64_t n = std::min<int64_t>(va.varray.size(), 16);
        float sum = 0.0f;
        for (int64_t i = 0; i < n; i++) {
          sum += sanitize_finite(va.varray[i], 0.0f);
        }
        return sum / float(n);
      }
    }
    return 0.0f;
  }
  if (STREQ(src->idname, "ShaderNodeMath")) {
    float vals[2] = {0.0f, 0.0f};
    int vi = 0;
    for (const bNodeSocket &in : src->inputs) {
      if (in.type == SOCK_FLOAT && vi < 2) {
        vals[vi++] = eval_mesh_attr_float_socket(&in, mesh, cache, depth + 1);
      }
    }
    switch (src->custom1) {
      case NODE_MATH_ADD:
        return vals[0] + vals[1];
      case NODE_MATH_SUBTRACT:
        return vals[0] - vals[1];
      case NODE_MATH_MULTIPLY:
        return vals[0] * vals[1];
      case NODE_MATH_MINIMUM:
        return std::min(vals[0], vals[1]);
      case NODE_MATH_MAXIMUM:
        return std::max(vals[0], vals[1]);
      default:
        return vals[0];
    }
  }
  return eval_float_socket_ptr(sock, 0.0f, cache, depth + 1);
}

static bool eval_volume_emission_color_sum(const bNode *node,
                                           ImageAverageCache &cache,
                                           float3 &acc,
                                           int &count,
                                           bool &any_linked_strength,
                                           int depth = 0)
{
  node = unwrap_reroute(node);
  if (node == nullptr || depth > 8) {
    return false;
  }
  if (STREQ(node->idname, "ShaderNodeAddShader") || STREQ(node->idname, "ShaderNodeMixShader")) {
    for (const bNodeSocket &s : node->inputs) {
      if (s.type == SOCK_SHADER && s.link && s.link->fromnode) {
        eval_volume_emission_color_sum(
            s.link->fromnode, cache, acc, count, any_linked_strength, depth + 1);
      }
    }
    return count > 0;
  }
  if (STREQ(node->idname, "ShaderNodeEmission") ||
      STREQ(node->idname, "ShaderNodeVolumePrincipled"))
  {
    const char *cname = STREQ(node->idname, "ShaderNodeEmission") ? "Color" : "Emission Color";
    const char *sname = STREQ(node->idname, "ShaderNodeEmission") ? "Strength" :
                                                                    "Emission Strength";
    const bNodeSocket *es = find_input_socket_typed(*node, sname, SOCK_FLOAT);
    if (es && es->link != nullptr) {
      any_linked_strength = true;
    }
    const float4 col = sanitize_finite4(eval_color_socket(*node, cname, float4(1.0f), cache),
                                        float4(1.0f));
    acc += math::max(float3(col.x, col.y, col.z), float3(0.0f));
    count++;
    return true;
  }
  return false;
}

static std::optional<FloatInterval> eval_light_path_factor_interval(
    const bNodeSocket *sock,
    const PtLightPathRayType ray_type,
    ImageAverageCache &cache,
    bool &used_light_path,
    SurfaceGroupPath parent_group = {},
    int depth = 0)
{
  const SurfaceInput input = resolve_surface_input(sock, parent_group);
  sock = input.socket;
  parent_group = input.group;
  if (sock == nullptr || depth > 12) {
    return std::nullopt;
  }
  if (sock->link == nullptr || !sock->link->is_used()) {
    if (sock->type == SOCK_FLOAT && sock->default_value != nullptr) {
      const float v = sanitize_finite(
          static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value, 0.5f);
      return FloatInterval{v, v};
    }
    return std::nullopt;
  }
  const bNodeSocket *output = sock->link->fromsock;
  const bNode *src = unwrap_reroute(sock->link->fromnode, &output);
  if (src == nullptr) {
    return std::nullopt;
  }
  if (src->type_legacy == SH_NODE_LIGHT_PATH && output != nullptr) {
    const char *id = output->identifier;
    if (STREQ(id, "Is Camera Ray")) {
      used_light_path = true;
      const float v = (ray_type == PT_LP_CAMERA) ? 1.0f : 0.0f;
      return FloatInterval{v, v};
    }
    if (STREQ(id, "Is Shadow Ray")) {
      used_light_path = true;
      const float v = (ray_type == PT_LP_SHADOW) ? 1.0f : 0.0f;
      return FloatInterval{v, v};
    }
    if (STREQ(id, "Is Diffuse Ray")) {
      used_light_path = true;
      const float v = (ray_type == PT_LP_DIFFUSE) ? 1.0f : 0.0f;
      return FloatInterval{v, v};
    }
    if (STREQ(id, "Is Glossy Ray")) {
      used_light_path = true;
      const float v = (ray_type == PT_LP_GLOSSY) ? 1.0f : 0.0f;
      return FloatInterval{v, v};
    }
    if (STREQ(id, "Is Transmission Ray")) {
      used_light_path = true;
      const float v = (ray_type == PT_LP_TRANSMISSION) ? 1.0f : 0.0f;
      return FloatInterval{v, v};
    }
    if (STREQ(id, "Is Singular Ray") || STREQ(id, "Is Reflection Ray")) {
      used_light_path = true;
      return (ray_type == PT_LP_GLOSSY) ? FloatInterval{0.0f, 1.0f} : FloatInterval{0.0f, 0.0f};
    }
    if (STREQ(id, "Is Volume Scatter Ray")) {
      return FloatInterval{0.0f, 0.0f};
    }
    if (STREQ(id, "Ray Length") || STREQ(id, "Ray Depth") || STREQ(id, "Diffuse Depth") ||
        STREQ(id, "Glossy Depth") || STREQ(id, "Transparent Depth") ||
        STREQ(id, "Transmission Depth"))
    {
      return FloatInterval{0.0f, 1.0e6f};
    }
  }
  if (src->type_legacy == SH_NODE_VALUE) {
    for (const bNodeSocket &o : src->outputs) {
      if (o.type == SOCK_FLOAT && o.default_value != nullptr) {
        const float v = sanitize_finite(
            static_cast<const bNodeSocketValueFloat *>(o.default_value)->value, 0.0f);
        return FloatInterval{v, v};
      }
    }
    return std::nullopt;
  }
  if (STREQ(src->idname, "ShaderNodeValToRGB") && src->storage != nullptr) {
    const ColorBand *coba = static_cast<const ColorBand *>(src->storage);
    if (coba->tot > 0) {
      const bool want_alpha = output && STREQ(output->name, "Alpha");
      float lo = 1e30f;
      float hi = -1e30f;
      for (int i = 0; i < coba->tot; i++) {
        const float v = want_alpha ? coba->data[i].a :
                                     (0.2126f * coba->data[i].r + 0.7152f * coba->data[i].g +
                                      0.0722f * coba->data[i].b);
        lo = std::min(lo, v);
        hi = std::max(hi, v);
      }
      return FloatInterval{lo, hi};
    }
    return FloatInterval{0.0f, 1.0f};
  }
  if (STREQ(src->idname, "ShaderNodeFloatCurve")) {
    eval_light_path_factor_interval(
        find_input_socket_typed(*src, "Value", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    if (src->storage != nullptr) {
      const CurveMapping *cm = static_cast<const CurveMapping *>(src->storage);
      if ((cm->flag & CUMA_DO_CLIP) != 0) {
        return FloatInterval{cm->clipr.ymin, cm->clipr.ymax};
      }
    }
    return FloatInterval{0.0f, 1.0f};
  }
  if (STREQ(src->idname, "ShaderNodeTexImage") || STREQ(src->idname, "ShaderNodeTexNoise") ||
      STREQ(src->idname, "ShaderNodeTexVoronoi") || STREQ(src->idname, "ShaderNodeTexWave") ||
      STREQ(src->idname, "ShaderNodeTexMusgrave") || STREQ(src->idname, "ShaderNodeTexChecker") ||
      STREQ(src->idname, "ShaderNodeTexGradient") || STREQ(src->idname, "ShaderNodeAttribute") ||
      STREQ(src->idname, "ShaderNodeObjectInfo"))
  {
    return FloatInterval{0.0f, 1.0f};
  }
  if (STREQ(src->idname, "ShaderNodeClamp")) {
    const auto v = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "Value", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto mn = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "Min", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto mx = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "Max", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    if (v && mn && mx) {
      const float lo_b = std::min(mn->lo, mx->lo);
      const float hi_b = std::max(mn->hi, mx->hi);
      return FloatInterval{std::clamp(v->lo, lo_b, hi_b), std::clamp(v->hi, lo_b, hi_b)};
    }
    return FloatInterval{0.0f, 1.0f};
  }
  if (STREQ(src->idname, "ShaderNodeInvert")) {
    const auto c = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "Color", SOCK_RGBA),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    if (c) {
      return FloatInterval{1.0f - c->hi, 1.0f - c->lo};
    }
    return FloatInterval{0.0f, 1.0f};
  }
  if (STREQ(src->idname, "ShaderNodeMapRange")) {
    const auto v = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "Value", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto t0 = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "To Min", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto t1 = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "To Max", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto *storage = static_cast<const NodeMapRange *>(src->storage);
    const bool clamp_out = (storage != nullptr) ? (storage->clamp != 0) : (src->custom2 != 0);
    if (v && t0 && t1) {
      const auto f0 = eval_light_path_factor_interval(
          find_input_socket_typed(*src, "From Min", SOCK_FLOAT),
          ray_type, cache, used_light_path, parent_group, depth + 1);
      const auto f1 = eval_light_path_factor_interval(
          find_input_socket_typed(*src, "From Max", SOCK_FLOAT),
          ray_type, cache, used_light_path, parent_group, depth + 1);
      if (f0 && f1 && f0->lo == f0->hi && f1->lo == f1->hi) {
        FloatInterval out_iv{0.0f, 0.0f};
        if (f1->lo != f0->lo) {
          const float u0 = (v->lo - f0->lo) / (f1->lo - f0->lo);
          const float u1 = (v->hi - f0->lo) / (f1->lo - f0->lo);
          const float t0v[2] = {t0->lo, t0->hi};
          const float t1v[2] = {t1->lo, t1->hi};
          const float uv[2] = {u0, u1};
          float lo = std::numeric_limits<float>::infinity();
          float hi = -std::numeric_limits<float>::infinity();
          for (float a : t0v) {
            for (float b : t1v) {
              for (float u : uv) {
                const float r = a + u * (b - a);
                lo = std::min(lo, r);
                hi = std::max(hi, r);
              }
            }
          }
          out_iv = {lo, hi};
        }
        if (clamp_out) {
          const float cmin = std::min(t0->lo, t1->lo);
          const float cmax = std::max(t0->hi, t1->hi);
          out_iv = {std::clamp(out_iv.lo, cmin, cmax), std::clamp(out_iv.hi, cmin, cmax)};
        }
        return out_iv;
      }
    }
    if (clamp_out && t0 && t1) {
      return FloatInterval{std::min(t0->lo, t1->lo), std::max(t0->hi, t1->hi)};
    }
    return FloatInterval{0.0f, 1.0f};
  }
  if (STREQ(src->idname, "ShaderNodeMix")) {
    const auto a = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "A", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto b = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "B", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto f = eval_light_path_factor_interval(
        find_input_socket_typed(*src, "Factor", SOCK_FLOAT),
        ray_type, cache, used_light_path, parent_group, depth + 1);
    const auto *storage = static_cast<const NodeShaderMix *>(src->storage);
    const bool clamp_fac = (storage != nullptr) ? (storage->clamp_factor != 0) : true;
    if (a && b) {
      if (f && f->lo == f->hi) {
        const float t = clamp_fac ? std::clamp(f->lo, 0.0f, 1.0f) : f->lo;
        const float c0 = a->lo * (1.0f - t) + b->lo * t;
        const float c1 = a->lo * (1.0f - t) + b->hi * t;
        const float c2 = a->hi * (1.0f - t) + b->lo * t;
        const float c3 = a->hi * (1.0f - t) + b->hi * t;
        return FloatInterval{std::min({c0, c1, c2, c3}), std::max({c0, c1, c2, c3})};
      }
      if (clamp_fac) {
        return FloatInterval{std::min(a->lo, b->lo), std::max(a->hi, b->hi)};
      }
      return std::nullopt;
    }
    return FloatInterval{0.0f, 1.0f};
  }
  if (STREQ(src->idname, "ShaderNodeMath")) {
    std::optional<FloatInterval> vals[2];
    int vi = 0;
    for (const bNodeSocket &s : src->inputs) {
      if (s.type == SOCK_FLOAT && vi < 2) {
        vals[vi] = eval_light_path_factor_interval(
            &s, ray_type, cache, used_light_path, parent_group, depth + 1);
        vi++;
      }
    }
    if (!vals[0].has_value() && !vals[1].has_value()) {
      return std::nullopt;
    }
    const FloatInterval a = vals[0].value_or(FloatInterval{0.0f, 1.0f});
    const FloatInterval b = vals[1].value_or(FloatInterval{0.0f, 1.0f});
    FloatInterval out_iv{0.0f, 1.0f};
    switch (src->custom1) {
      case NODE_MATH_ADD:
        out_iv = {a.lo + b.lo, a.hi + b.hi};
        break;
      case NODE_MATH_SUBTRACT:
        out_iv = {a.lo - b.hi, a.hi - b.lo};
        break;
      case NODE_MATH_MULTIPLY: {
        const float p0 = a.lo * b.lo;
        const float p1 = a.lo * b.hi;
        const float p2 = a.hi * b.lo;
        const float p3 = a.hi * b.hi;
        out_iv = {std::min({p0, p1, p2, p3}), std::max({p0, p1, p2, p3})};
        break;
      }
      case NODE_MATH_MINIMUM:
        out_iv = {std::min(a.lo, b.lo), std::min(a.hi, b.hi)};
        break;
      case NODE_MATH_MAXIMUM:
        out_iv = {std::max(a.lo, b.lo), std::max(a.hi, b.hi)};
        break;
      case NODE_MATH_LESS_THAN:
        if (a.hi < b.lo) {
          out_iv = {1.0f, 1.0f};
        }
        else if (a.lo >= b.hi) {
          out_iv = {0.0f, 0.0f};
        }
        else {
          out_iv = {0.0f, 1.0f};
        }
        break;
      case NODE_MATH_GREATER_THAN:
        if (a.lo > b.hi) {
          out_iv = {1.0f, 1.0f};
        }
        else if (a.hi <= b.lo) {
          out_iv = {0.0f, 0.0f};
        }
        else {
          out_iv = {0.0f, 1.0f};
        }
        break;
      default:
        return std::nullopt;
    }
    if ((src->custom2 & SHD_MATH_CLAMP) != 0) {
      out_iv.lo = std::clamp(out_iv.lo, 0.0f, 1.0f);
      out_iv.hi = std::clamp(out_iv.hi, 0.0f, 1.0f);
    }
    return out_iv;
  }
  return std::nullopt;
}

static std::optional<float> eval_light_path_camera_factor(const bNodeSocket *sock,
                                                          const bool is_camera_ray,
                                                          ImageAverageCache &cache,
                                                          bool &used_camera_ray,
                                                          int depth = 0)
{
  const auto iv = eval_light_path_factor_interval(
      sock, is_camera_ray ? PT_LP_CAMERA : PT_LP_SHADOW, cache, used_camera_ray, {}, depth);
  if (!iv.has_value()) {
    return std::nullopt;
  }
  const float clo = std::clamp(iv->lo, 0.0f, 1.0f);
  const float chi = std::clamp(iv->hi, 0.0f, 1.0f);
  if (fabsf(clo - chi) <= 1e-5f) {
    return clo;
  }
  return std::nullopt;
}

void extract_full_volume_node(const bNode *node,
                              ExtractedVolume &out,
                              ImageAverageCache &cache,
                              int depth = 0)
{
  node = unwrap_reroute(node);
  if (node == nullptr || depth > 8) {
    return;
  }
  if (STREQ(node->idname, "ShaderNodeVolumeScatter")) {
    const float4 col = sanitize_finite4(
        eval_color_socket(*node, "Color", float4(0.8f, 0.8f, 0.8f, 1.0f), cache),
        float4(0.8f, 0.8f, 0.8f, 1.0f));
    const float dens = std::max(
        sanitize_finite(eval_float_socket(*node, "Density", 1.0f, cache), 1.0f), 0.0f);
    const bNodeSocket *ds = find_input_socket_typed(*node, "Density", SOCK_FLOAT);
    out.anisotropy = std::clamp(
        sanitize_finite(eval_float_socket(*node, "Anisotropy", 0.0f, cache), 0.0f), -0.99f, 0.99f);
    out.sigma_s += sanitize_finite3(math::max(float3(col.x, col.y, col.z), float3(0.0f)) * dens,
                                    float3(0.0f));
    out.valid |= (dens > 1e-6f || (ds && ds->link != nullptr));
  }
  else if (STREQ(node->idname, "ShaderNodeVolumeAbsorption")) {
    const float4 col = sanitize_finite4(
        eval_color_socket(*node, "Color", float4(0.8f, 0.8f, 0.8f, 1.0f), cache),
        float4(0.8f, 0.8f, 0.8f, 1.0f));
    const float dens = std::max(
        sanitize_finite(eval_float_socket(*node, "Density", 1.0f, cache), 1.0f), 0.0f);
    const bNodeSocket *ds = find_input_socket_typed(*node, "Density", SOCK_FLOAT);
    out.sigma_a += sanitize_finite3(
        math::max(float3(1.0f) - float3(col.x, col.y, col.z), float3(0.0f)) * dens, float3(0.0f));
    out.valid |= (dens > 1e-6f || (ds && ds->link != nullptr));
  }
  else if (STREQ(node->idname, "ShaderNodeVolumePrincipled")) {
    const float4 col = sanitize_finite4(
        eval_color_socket(*node, "Color", float4(0.5f, 0.5f, 0.5f, 1.0f), cache),
        float4(0.5f, 0.5f, 0.5f, 1.0f));
    const float dens = std::max(
        sanitize_finite(eval_float_socket(*node, "Density", 1.0f, cache), 1.0f), 0.0f);
    const bNodeSocket *ds = find_input_socket_typed(*node, "Density", SOCK_FLOAT);
    const bNodeSocket *es = find_input_socket_typed(*node, "Emission Strength", SOCK_FLOAT);
    out.anisotropy = std::clamp(
        sanitize_finite(eval_float_socket(*node, "Anisotropy", 0.0f, cache), 0.0f), -0.99f, 0.99f);
    const float3 c3 = math::clamp(float3(col.x, col.y, col.z), float3(0.0f), float3(1.0f));
    const float4 abs_col = sanitize_finite4(
        eval_color_socket(*node, "Absorption Color", float4(0.0f, 0.0f, 0.0f, 1.0f), cache),
        float4(0.0f, 0.0f, 0.0f, 1.0f));
    const float3 abs_sqrt = float3(sqrtf(std::clamp(abs_col.x, 0.0f, 1.0f)),
                                   sqrtf(std::clamp(abs_col.y, 0.0f, 1.0f)),
                                   sqrtf(std::clamp(abs_col.z, 0.0f, 1.0f)));
    out.scatter_tint = sanitize_finite3(c3 * dens, float3(0.0f));
    out.absorb_tint = sanitize_finite3(
        (float3(1.0f) - c3) * (float3(1.0f) - abs_sqrt) * dens, float3(0.0f));
    out.sigma_s += out.scatter_tint;
    out.sigma_a += out.absorb_tint;
    const float em_str = std::max(
        sanitize_finite(eval_float_socket(*node, "Emission Strength", 0.0f, cache), 0.0f), 0.0f);
    const float4 em_col = sanitize_finite4(
        eval_color_socket(*node, "Emission Color", float4(1.0f), cache), float4(1.0f));
    out.emission += sanitize_finite3(
        math::max(float3(em_col.x, em_col.y, em_col.z), float3(0.0f)) * em_str, float3(0.0f));
    out.blackbody_intensity = std::max(
        sanitize_finite(eval_float_socket(*node, "Blackbody Intensity", 0.0f, cache), 0.0f), 0.0f);
    const float4 bb_t = sanitize_finite4(
        eval_color_socket(*node, "Blackbody Tint", float4(1.0f), cache), float4(1.0f));
    out.blackbody_tint = math::max(float3(bb_t.x, bb_t.y, bb_t.z), float3(0.0f));
    out.temperature_kelvin = std::max(
        sanitize_finite(eval_float_socket(*node, "Temperature", 1000.0f, cache), 1000.0f), 0.0f);
    out.valid |= (dens > 1e-6f || em_str > 1e-6f || out.blackbody_intensity > 1e-6f ||
                  (ds && ds->link != nullptr) || (es && es->link != nullptr));
  }
  else if (STREQ(node->idname, "ShaderNodeEmission")) {
    const float4 em_col = sanitize_finite4(
        eval_color_socket(*node, "Color", float4(1.0f), cache), float4(1.0f));
    const bNodeSocket *es = find_input_socket_typed(*node, "Strength", SOCK_FLOAT);
    bool str_resolved = true;
    float em_str = std::max(
        sanitize_finite(eval_float_socket(*node, "Strength", 0.0f, cache, 0, {}, &str_resolved),
                        0.0f),
        0.0f);
    if (!str_resolved && es && es->link != nullptr) {
      /* Unresolved heterogeneous volume emission (e.g. 5.1 mist Group/Noise) must never bake
       * a giant homogeneous box to 1.0 radiance/meter. */
      em_str = std::min(em_str, 0.005f);
    }
    out.emission += sanitize_finite3(
        math::max(float3(em_col.x, em_col.y, em_col.z), float3(0.0f)) * em_str, float3(0.0f));
    out.valid |= (em_str > 1e-6f || (es && es->link != nullptr));
  }
  else if (STREQ(node->idname, "ShaderNodeAddShader") || STREQ(node->idname, "ShaderNodeMixShader"))
  {
    const bool is_mix = STREQ(node->idname, "ShaderNodeMixShader");
    const float fac = is_mix ? std::clamp(eval_float_socket(*node, "Fac", 0.5f, cache), 0.0f, 1.0f) :
                               1.0f;
    const bNode *n1 = nullptr;
    const bNode *n2 = nullptr;
    int idx = 0;
    for (const bNodeSocket &sock : node->inputs) {
      if (sock.type == SOCK_SHADER) {
        if (idx == 0 && sock.link) {
          n1 = sock.link->fromnode;
        }
        else if (idx == 1 && sock.link) {
          n2 = sock.link->fromnode;
        }
        idx++;
      }
    }
    const bNodeSocket *fac_sock = is_mix ? find_input_socket_typed(*node, "Fac", SOCK_FLOAT) : nullptr;
    bool used_cam_ray = false;
    const std::optional<float> fac_cam =
        is_mix ? eval_light_path_camera_factor(fac_sock, true, cache, used_cam_ray) : std::nullopt;
    const std::optional<float> fac_non_cam =
        is_mix ? eval_light_path_camera_factor(fac_sock, false, cache, used_cam_ray) : std::nullopt;
    ExtractedVolume v1, v2;
    extract_full_volume_node(n1, v1, cache, depth + 1);
    extract_full_volume_node(n2, v2, cache, depth + 1);
    if (is_mix && used_cam_ray && fac_cam.has_value() && fac_non_cam.has_value()) {
      const float fc = std::clamp(*fac_cam, 0.0f, 1.0f);
      const float fn = std::clamp(*fac_non_cam, 0.0f, 1.0f);
      if (fc >= 1.0f - 1e-5f && fn <= 1e-5f && !v2.valid && v1.valid) {
        out.sigma_s += v1.sigma_s;
        out.sigma_a += v1.sigma_a;
        out.emission += v1.emission;
        out.anisotropy = v1.anisotropy;
        out.blackbody_intensity = v1.blackbody_intensity;
        out.blackbody_tint = v1.blackbody_tint;
        out.temperature_kelvin = v1.temperature_kelvin;
        out.valid = true;
        out.hide_camera = true;
        return;
      }
      if (fc <= 1e-5f && fn >= 1.0f - 1e-5f && !v1.valid && v2.valid) {
        out.sigma_s += v2.sigma_s;
        out.sigma_a += v2.sigma_a;
        out.emission += v2.emission;
        out.anisotropy = v2.anisotropy;
        out.blackbody_intensity = v2.blackbody_intensity;
        out.blackbody_tint = v2.blackbody_tint;
        out.temperature_kelvin = v2.temperature_kelvin;
        out.valid = true;
        out.hide_camera = true;
        return;
      }
    }
    const float w1 = is_mix ? (1.0f - fac) : 1.0f;
    const float w2 = is_mix ? fac : 1.0f;
    out.sigma_s += v1.sigma_s * w1 + v2.sigma_s * w2;
    out.sigma_a += v1.sigma_a * w1 + v2.sigma_a * w2;
    out.emission += v1.emission * w1 + v2.emission * w2;
    out.anisotropy = (math::length(v2.sigma_s) > math::length(v1.sigma_s)) ? v2.anisotropy :
                                                                             v1.anisotropy;
    out.valid |= v1.valid || v2.valid;
    out.hide_camera |= (v1.hide_camera && v2.hide_camera);
  }
}

static bool appearance_only(const blender::Material &material,
                            const ExtractedMaterial &surface,
                            const bool has_ray_surface)
{
  if (material.pt_emission_mode != MA_PT_EMISSION_AUTO) {
    return material.pt_emission_mode == MA_PT_EMISSION_APPEARANCE;
  }
  return !has_ray_surface &&
         (surface.uses_principled_npr || surface.preshaded || npr_tree_get(material.nodetree) ||
          (surface.transparent_closure && material.surface_render_method == MA_SURFACE_METHOD_FORWARD));
}

static bool node_has_shader_output(const bNode &node)
{
  for (const bNodeSocket &o : node.outputs) {
    if (o.type == SOCK_SHADER) {
      return true;
    }
  }
  return false;
}

void extract_surface_node(const bNode *node,
                          ExtractedMaterial &out,
                          ImageAverageCache &cache,
                          int depth = 0,
                          SurfaceGroupPath group = {},
                          const bNodeSocket *group_output_socket = nullptr)
{
  node = unwrap_reroute(node, &group_output_socket);
  if (node == nullptr || depth > 8) {
    return;
  }
  if (node->type_legacy == SH_NODE_CUSTOM_NPR_SURFACE && node->is_muted()) {
    out.preshaded = true;
    out.surface_channels |= PT_SURFACE_EMISSION;
    out.dynamic_emission = true;
    return;
  }
  auto input = [&](const char *name, int type) {
    return resolve_surface_input(find_input_socket_typed(*node, name, type), group);
  };
  auto value = [&](const char *name, float fallback) {
    return eval_float_socket(*node, name, fallback, cache, 0, group);
  };
  auto color = [&](const char *name, float4 fallback, bool *resolved = nullptr) {
    return eval_color_socket(*node, name, fallback, cache, 0, resolved, group);
  };
  auto image_slot = [&](const char *name, int type) {
    return find_socket_image(find_input_socket_typed(*node, name, type), type, cache, group);
  };
  /* Direct Shading and the NPR Tree are camera shading. The PT surface shader bakes
   * Custom NPR's diffuse albedo and physical parameters, just as for Principled NPR. */
  const bool custom = node->type_legacy == SH_NODE_CUSTOM_NPR_SURFACE;
  for (const bNodeSocket &raw_socket : node->inputs) {
    if (!raw_socket.link || !raw_socket.link->is_used() || !raw_socket.link->fromnode) {
      continue;
    }
    const bool emission = STREQ(raw_socket.name, "Emission Color") ||
                          STREQ(raw_socket.name, "Emission Strength") ||
                          (node->type_legacy == SH_NODE_EMISSION &&
                           ELEM(raw_socket.type, SOCK_RGBA, SOCK_FLOAT));
    const bool base = STREQ(raw_socket.name, "Base Color") || STREQ(raw_socket.name, "Color") ||
                      (custom && STREQ(raw_socket.name, "Diffuse Color"));
    uint channel = emission ? PT_SURFACE_EMISSION : base ? PT_SURFACE_COLOR : 0u;
    if (custom || ELEM(node->type_legacy, SH_NODE_BSDF_PRINCIPLED, SH_NODE_PRINCIPLED_NPR)) {
      if (STREQ(raw_socket.name, "Alpha")) {
        channel = PT_SURFACE_ALPHA;
      }
      else if (STREQ(raw_socket.name, "Roughness")) {
        channel = PT_SURFACE_ROUGHNESS;
      }
      else if (STREQ(raw_socket.name, "Metallic")) {
        channel = PT_SURFACE_METALLIC;
      }
      else if (STREQ(raw_socket.name, custom ? "Transmission" : "Transmission Weight")) {
        channel = PT_SURFACE_TRANSMISSION;
      }
    }
    if (channel == 0u) {
      continue;
    }
    const SurfaceInput resolved = resolve_surface_input(&raw_socket, group);
    const bNodeSocket &socket = *resolved.socket;
    if (!socket.link || !socket.link->is_used() || !socket.link->fromnode) {
      continue;
    }
    const bNode &source = *socket.link->fromnode;
    if (ELEM(source.type_legacy, SH_NODE_RGB, SH_NODE_VALUE)) {
      continue;
    }
    /* Keep direct image samples (including packed RGB channels) at hit UV precision.
     * Conversion to another color space and procedural coordinates require the node graph. */
    const bool physical = channel >= 4u;
    const bNode *image = &source;
    if (physical && source.type_legacy == SH_NODE_SEPARATE_COLOR && source.storage &&
        static_cast<const NodeCombSepColor *>(source.storage)->mode == NODE_COMBSEP_COLOR_RGB)
    {
      const SurfaceInput color_input = resolve_surface_input(
          bke::node_find_socket(source, SOCK_IN, "Color"_ustr), resolved.group);
      const bNodeSocket *color = color_input.socket;
      image = color && color->link && color->link->is_used() ? color->link->fromnode : nullptr;
    }
    if (image && image->type_legacy == SH_NODE_TEX_IMAGE &&
        (physical ||
         (socket.type == SOCK_RGBA && STREQ(socket.link->fromsock->identifier, "Color"))))
    {
      const bNodeSocket *vector = bke::node_find_socket(*image, SOCK_IN, UString("Vector"));
      if (vector && !vector->link) {
        continue;
      }
    }
    out.surface_channels |= channel;
  }
  if (ELEM(node->type_legacy, SH_NODE_BSDF_PRINCIPLED, SH_NODE_PRINCIPLED_NPR)) {
    out.uses_principled_npr = node->type_legacy == SH_NODE_PRINCIPLED_NPR;
    out.base_color = color("Base Color", out.base_color, &out.base_color_resolved);
    out.base_color_tex = image_slot("Base Color", SOCK_RGBA);
    out.roughness = value("Roughness", out.roughness);
    out.roughness_tex = image_slot("Roughness", SOCK_FLOAT);
    out.diffuse_roughness = std::clamp(value("Diffuse Roughness", 0.0f), 0.0f, 1.0f);
    out.metallic = value("Metallic", out.metallic);
    out.metallic_tex = image_slot("Metallic", SOCK_FLOAT);
    out.normal_tex = image_slot("Normal", SOCK_VECTOR);
    out.transmission = value("Transmission Weight", 0.0f);
    out.transmission_tex = image_slot("Transmission Weight", SOCK_FLOAT);
    out.ior = std::max(value("IOR", 1.5f), 1.0f);
    out.thin_walled = eval_bool_socket(input("Thin Wall", SOCK_BOOLEAN).socket, false);

    out.specular_ior_level = std::clamp(value("Specular IOR Level", 0.5f), 0.0f, 1.0f);
    const float4 st = color("Specular Tint", float4(1.0f));
    out.specular_tint = float3(st.x, st.y, st.z);
    out.anisotropic = std::clamp(value("Anisotropic", 0.0f), 0.0f, 1.0f);
    out.anisotropic_rotation = value("Anisotropic Rotation", 0.0f);

    out.coat_weight = std::clamp(value("Coat Weight", 0.0f), 0.0f, 1.0f);
    out.coat_roughness = std::clamp(value("Coat Roughness", 0.03f), 0.0f, 1.0f);
    out.coat_ior = std::max(value("Coat IOR", 1.5f), 1.0f);
    const float4 ct = color("Coat Tint", float4(1.0f));
    out.coat_tint = float3(ct.x, ct.y, ct.z);

    out.sheen_weight = std::max(value("Sheen Weight", 0.0f), 0.0f);
    out.sheen_roughness = std::clamp(value("Sheen Roughness", 0.5f), 0.0f, 1.0f);
    const float4 sht = color("Sheen Tint", float4(1.0f));
    out.sheen_tint = float3(sht.x, sht.y, sht.z);

    out.subsurface_weight = std::clamp(
        sanitize_finite(value("Subsurface Weight", 0.0f), 0.0f), 0.0f, 1.0f);
    out.subsurface_radius = math::clamp(
        sanitize_finite3(
            eval_vector_socket(*node, "Subsurface Radius", float3(1.0f, 0.2f, 0.1f), group),
            float3(1.0f, 0.2f, 0.1f)),
        float3(0.0f),
        float3(1.0e4f));
    out.subsurface_scale = std::clamp(
        sanitize_finite(value("Subsurface Scale", 0.005f), 0.005f), 0.0f, 1.0e4f);
    if (node->type_legacy == SH_NODE_BSDF_PRINCIPLED &&
        ELEM(node->custom2, SHD_SUBSURFACE_BURLEY, SHD_SUBSURFACE_RANDOM_WALK_LEGACY))
    {
      out.subsurface_scale *= 0.25f / float(M_PI);
    }
    out.subsurface_anisotropy = std::clamp(
        sanitize_finite(value("Subsurface Anisotropy", 0.0f), 0.0f), -0.99f, 0.99f);
    out.subsurface_legacy = node->type_legacy == SH_NODE_BSDF_PRINCIPLED &&
                            node->custom2 == SHD_SUBSURFACE_RANDOM_WALK_LEGACY;

    out.thin_film_thickness = std::max(value("Thin Film Thickness", 0.0f), 0.0f);
    out.thin_film_ior = std::max(value("Thin Film IOR", 1.33f), 1.0f);

    out.alpha = std::clamp(value("Alpha", 1.0f), 0.0f, 1.0f);
    out.alpha_tex = image_slot("Alpha", SOCK_FLOAT);

    const float4 em_col = color("Emission Color", float4(0.0f, 0.0f, 0.0f, 1.0f));
    const float em_str = value("Emission Strength", 0.0f);
    out.emission = float3(em_col.x, em_col.y, em_col.z) * em_str;
    out.emission_tex = image_slot("Emission Color", SOCK_RGBA);
    const bNodeSocket *strength = input("Emission Strength", SOCK_FLOAT).socket;
    if (strength && !strength->link && em_str == 0.0f) {
      out.surface_channels &= ~PT_SURFACE_EMISSION;
    }
    out.dynamic_emission = (out.surface_channels & PT_SURFACE_EMISSION) != 0;

    const float disp_scale = std::clamp(value("Transmission Dispersion Scale", 0.0f), 0.0f, 1.0f);
    const float disp_abbe = std::max(value("Transmission Dispersion Abbe Number", 20.0f), 0.0f);
    out.dispersion_inv_abbe = (disp_abbe > 1e-5f) ? (disp_scale / disp_abbe) : 0.0f;
    out.is_fallback = false;
  }
  else if (node->type_legacy == SH_NODE_CUSTOM_NPR_SURFACE) {
    out.uses_principled_npr = true;
    out.base_color = color("Diffuse Color", out.base_color, &out.base_color_resolved);
    out.base_color_tex = image_slot("Diffuse Color", SOCK_RGBA);
    out.roughness = value("Roughness", out.roughness);
    out.roughness_tex = image_slot("Roughness", SOCK_FLOAT);
    out.normal_tex = image_slot("Normal", SOCK_VECTOR);
    out.transmission = value("Transmission", 0.0f);
    out.transmission_tex = image_slot("Transmission", SOCK_FLOAT);
    out.ior = std::max(value("IOR", 1.45f), 1.0f);
    out.thin_walled = (node->custom1 == 1);
    out.is_translucent = (node->custom1 == 2 && out.transmission > 0.01f);
    out.alpha = std::clamp(value("Alpha", 1.0f), 0.0f, 1.0f);
    out.alpha_tex = image_slot("Alpha", SOCK_FLOAT);
    out.metallic = 0.0f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeEmission")) {
    const float4 em_col = color("Color", float4(1.0f, 1.0f, 1.0f, 1.0f));
    const float em_str = value("Strength", 1.0f);
    out.base_color = float4(0.0f, 0.0f, 0.0f, 1.0f);
    out.emission = float3(em_col.x, em_col.y, em_col.z) * em_str;
    out.emission_tex = image_slot("Color", SOCK_RGBA);
    out.dynamic_emission = (out.surface_channels & PT_SURFACE_EMISSION) != 0;
    out.specular_ior_level = 0.0f;
    out.pure_emission_only = true;
    out.is_fallback = false;
  }
  else if (node->type_legacy == SH_NODE_BSDF_METALLIC) {
    out.base_color = color("Base Color", out.base_color);
    out.base_color_tex = image_slot("Base Color", SOCK_RGBA);
    out.roughness = value("Roughness", 0.5f);
    out.roughness_tex = image_slot("Roughness", SOCK_FLOAT);
    out.metallic = 1.0f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeBsdfDiffuse")) {
    out.base_color = color("Color", out.base_color, &out.base_color_resolved);
    out.base_color_tex = image_slot("Color", SOCK_RGBA);
    out.normal_tex = image_slot("Normal", SOCK_VECTOR);
    out.roughness = 1.0f;
    out.metallic = 0.0f;
    /* A standalone Diffuse BSDF has no dielectric specular coat. */
    out.specular_ior_level = 0.0f;
    out.diffuse_only = true;
    out.is_fallback = false;
  }
  else if (node->type_legacy == SH_NODE_BSDF_GLOSSY) {
    out.glossy_flags = PT_MAT_FLAG_COLOR_GLOSSY |
                       (node->custom1 == SHD_GLOSSY_MULTI_GGX ? 0u : PT_MAT_FLAG_SINGLE_GGX);
    out.base_color = color("Color", out.base_color, &out.base_color_resolved);
    out.base_color_tex = image_slot("Color", SOCK_RGBA);
    out.roughness = value("Roughness", 0.5f);
    out.roughness_tex = image_slot("Roughness", SOCK_FLOAT);
    out.normal_tex = image_slot("Normal", SOCK_VECTOR);
    out.metallic = 1.0f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeBsdfGlass") ||
           STREQ(node->idname, "ShaderNodeBsdfRefraction"))
  {
    out.base_color = color("Color", float4(1.0f), &out.base_color_resolved);
    out.base_color_tex = image_slot("Color", SOCK_RGBA);
    out.roughness = value("Roughness", 0.0f);
    out.roughness_tex = image_slot("Roughness", SOCK_FLOAT);
    out.normal_tex = image_slot("Normal", SOCK_VECTOR);
    out.ior = value("IOR", 1.45f);
    out.transmission = 1.0f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeBsdfTransparent")) {
    out.transparent_closure = true;
    out.base_color = color("Color", float4(1.0f), &out.base_color_resolved);
    out.base_color_tex = image_slot("Color", SOCK_RGBA);
    out.alpha = 0.0f;
    out.transmission = 1.0f;
    out.ior = 1.0f;
    out.pure_white_transparent = out.base_color_resolved &&
                                 out.base_color_tex.image == nullptr &&
                                 (out.surface_channels & PT_SURFACE_COLOR) == 0u &&
                                 out.base_color.x >= 1.0f - 1.0e-4f &&
                                 out.base_color.y >= 1.0f - 1.0e-4f &&
                                 out.base_color.z >= 1.0f - 1.0e-4f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeBsdfTranslucent")) {
    out.base_color = color("Color", float4(0.8f, 0.8f, 0.8f, 1.0f), &out.base_color_resolved);
    out.translucent_color = out.base_color.xyz();
    out.base_color_tex = image_slot("Color", SOCK_RGBA);
    out.normal_tex = image_slot("Normal", SOCK_VECTOR);
    out.is_translucent = true;
    out.metallic = 0.0f;
    out.roughness = 1.0f;
    out.transmission = 1.0f;
    out.specular_ior_level = 0.0f;
    out.ior = 1.0f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeSubsurfaceScattering")) {
    out.base_color = color("Color", float4(0.8f, 0.8f, 0.8f, 1.0f), &out.base_color_resolved);
    out.base_color_tex = image_slot("Color", SOCK_RGBA);
    out.normal_tex = image_slot("Normal", SOCK_VECTOR);
    out.roughness = value("Roughness", 1.0f);
    out.ior = std::max(value("IOR", 1.4f), 1.0f);
    out.subsurface_weight = 1.0f;
    out.subsurface_radius = math::clamp(
        sanitize_finite3(eval_vector_socket(*node, "Radius", float3(1.0f, 0.2f, 0.1f), group),
                         float3(1.0f, 0.2f, 0.1f)),
        float3(0.0f),
        float3(1.0e4f));
    out.subsurface_scale = std::clamp(sanitize_finite(value("Scale", 0.05f), 0.05f), 0.0f, 1.0e4f);
    if (ELEM(node->custom1, SHD_SUBSURFACE_BURLEY, SHD_SUBSURFACE_RANDOM_WALK_LEGACY)) {
      out.subsurface_scale *= 0.25f / float(M_PI);
    }
    out.subsurface_anisotropy = std::clamp(
        sanitize_finite(value("Anisotropy", 0.0f), 0.0f), -0.99f, 0.99f);
    out.subsurface_legacy = (node->custom1 == SHD_SUBSURFACE_RANDOM_WALK_LEGACY);
    out.metallic = 0.0f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeBsdfHairPrincipled")) {
    const auto &hair = *static_cast<const NodeShaderHairPrincipled *>(node->storage);
    const int param_mode = hair.parametrization;
    if (hair.model == SHD_PRINCIPLED_HAIR_CHIANG) {
      out.chiang_weight = 1.0f;
      out.radial_roughness = std::clamp(value("Radial Roughness", 0.3f), 0.0f, 1.0f);
    }
    if (param_mode == SHD_PRINCIPLED_HAIR_REFLECTANCE) {
      out.base_color = color("Color", float4(0.6f, 0.55f, 0.5f, 1.0f), &out.base_color_resolved);
      out.base_color_tex = image_slot("Color", SOCK_RGBA);
    }
    else {
      /* Secondary curve hits consume the same reflectance as the camera hair closure.
       * The tint adds absorption after the concentration mapping, as in Cycles. */
      const float x = out.radial_roughness;
      const float scale = ((((0.245f * x + 5.574f) * x - 10.73f) * x + 2.532f) * x - 0.215f) *
                              x +
                          5.969f;
      float3 sigma;
      if (param_mode == SHD_PRINCIPLED_HAIR_PIGMENT_CONCENTRATION) {
        const float melanin = std::clamp(value("Melanin", 0.8f), 0.0f, 1.0f);
        const float redness = std::clamp(value("Melanin Redness", 1.0f), 0.0f, 1.0f);
        const float3 tint = float3(color("Tint", float4(1.0f)));
        const float concentration = -logf(std::max(1.0f - melanin, 1e-4f));
        const float3 pigment = math::interpolate(
            float3(0.506f, 0.841f, 1.653f), float3(0.343f, 0.733f, 1.924f), redness);
        const float3 dye = math::log(math::max(tint, float3(1e-8f))) / scale;
        sigma = concentration * pigment + dye * dye;
      }
      else {
        sigma = math::max(
            eval_vector_socket(
                *node, "Absorption Coefficient", float3(0.245531f, 0.52f, 1.365f), group),
            float3(0.0f));
      }
      out.base_color = float4(math::exp(-math::sqrt(sigma) * scale), 1.0f);
    }
    out.roughness = std::clamp(value("Roughness", 0.3f), 0.05f, 1.0f);
    out.ior = std::max(value("IOR", 1.55f), 1.0f);
    out.metallic = 0.0f;
    out.is_fallback = false;
  }
  else if (STREQ(node->idname, "ShaderNodeMixShader") ||
           STREQ(node->idname, "ShaderNodeAddShader"))
  {
    const bool is_add = STREQ(node->idname, "ShaderNodeAddShader");
    const float fac = is_add ? 0.5f : std::clamp(value("Fac", 0.5f), 0.0f, 1.0f);
    const bNode *n1 = nullptr;
    const bNode *n2 = nullptr;
    const bNodeSocket *s1 = nullptr;
    const bNodeSocket *s2 = nullptr;
    int idx = 0;
    for (const bNodeSocket &sock : node->inputs) {
      if (sock.type == SOCK_SHADER) {
        if (idx == 0 && sock.link && sock.link->is_used()) {
          n1 = sock.link->fromnode;
          s1 = sock.link->fromsock;
        }
        else if (idx == 1 && sock.link && sock.link->is_used()) {
          n2 = sock.link->fromnode;
          s2 = sock.link->fromsock;
        }
        idx++;
      }
    }
    /* Camera & secondary ray visibility may be gated directly or through Math/Group on Light Path.
     */
    const SurfaceInput factor_input = is_add ? SurfaceInput{} : input("Fac", SOCK_FLOAT);
    const bNodeSocket *factor = factor_input.socket;
    bool used_lp = false;
    std::optional<FloatInterval> iv_ray[5];
    if (factor != nullptr) {
      for (int rt = 0; rt < 5; rt++) {
        iv_ray[rt] = eval_light_path_factor_interval(
            factor, PtLightPathRayType(rt), cache, used_lp, factor_input.group);
      }
    }
    ExtractedMaterial m1 = out;
    ExtractedMaterial m2 = out;
    extract_surface_node(n1, m1, cache, depth + 1, group, s1);
    extract_surface_node(n2, m2, cache, depth + 1, group, s2);
    auto is_pure_invisible = [](const ExtractedMaterial &m) -> bool {
      return m.pure_white_transparent && m.alpha <= 1e-5f &&
             math::reduce_max(m.emission) <= 1e-5f;
    };
    auto is_rt_transparent = [&](int rt) -> bool {
      if (!iv_ray[rt].has_value()) {
        return false;
      }
      const float clo = std::clamp(iv_ray[rt]->lo, 0.0f, 1.0f);
      const float chi = std::clamp(iv_ray[rt]->hi, 0.0f, 1.0f);
      return (clo >= 1.0f - 1e-5f && is_pure_invisible(m2)) ||
             (chi <= 1e-5f && is_pure_invisible(m1));
    };
    const bool cam_transparent = used_lp && is_rt_transparent(PT_LP_CAMERA);
    const bool shd_transparent = used_lp && is_rt_transparent(PT_LP_SHADOW);
    const bool dif_transparent = used_lp && is_rt_transparent(PT_LP_DIFFUSE);
    const bool gls_transparent = used_lp && is_rt_transparent(PT_LP_GLOSSY);
    const bool trn_transparent = used_lp && is_rt_transparent(PT_LP_TRANSMISSION);
    const bool all_cam_t = cam_transparent || (m1.camera_ray_transparent && m2.camera_ray_transparent);
    const bool all_shd_t = shd_transparent || (m1.shadow_ray_transparent && m2.shadow_ray_transparent);
    const bool all_dif_t = dif_transparent || (m1.diffuse_ray_transparent && m2.diffuse_ray_transparent);
    const bool all_gls_t = gls_transparent || (m1.glossy_ray_transparent && m2.glossy_ray_transparent);
    const bool all_trn_t = trn_transparent || (m1.transmission_ray_transparent && m2.transmission_ray_transparent);
    if (used_lp && iv_ray[PT_LP_SHADOW].has_value()) {
      const float slo = std::clamp(iv_ray[PT_LP_SHADOW]->lo, 0.0f, 1.0f);
      const float shi = std::clamp(iv_ray[PT_LP_SHADOW]->hi, 0.0f, 1.0f);
      if (fabsf(slo - shi) <= 1e-5f) {
        if (slo <= 1e-5f && !is_pure_invisible(m1) && is_pure_invisible(m2) &&
            iv_ray[PT_LP_CAMERA].has_value() && std::clamp(iv_ray[PT_LP_CAMERA]->lo, 0.0f, 1.0f) >= 1.0f - 1e-5f)
        {
          out = m1;
          out.camera_ray_transparent = all_cam_t;
          out.shadow_ray_transparent = all_shd_t;
          out.diffuse_ray_transparent = all_dif_t;
          out.glossy_ray_transparent = all_gls_t;
          out.transmission_ray_transparent = all_trn_t;
          return;
        }
        if (shi >= 1.0f - 1e-5f && !is_pure_invisible(m2) && is_pure_invisible(m1) &&
            iv_ray[PT_LP_CAMERA].has_value() && std::clamp(iv_ray[PT_LP_CAMERA]->hi, 0.0f, 1.0f) <= 1e-5f)
        {
          out = m2;
          out.camera_ray_transparent = all_cam_t;
          out.shadow_ray_transparent = all_shd_t;
          out.diffuse_ray_transparent = all_dif_t;
          out.glossy_ray_transparent = all_gls_t;
          out.transmission_ray_transparent = all_trn_t;
          return;
        }
      }
    }
    out.camera_ray_transparent = all_cam_t;
    out.shadow_ray_transparent = all_shd_t;
    out.diffuse_ray_transparent = all_dif_t;
    out.glossy_ray_transparent = all_gls_t;
    out.transmission_ray_transparent = all_trn_t;
    if (factor != nullptr && (is_pure_invisible(m1) != is_pure_invisible(m2))) {
      if (const bNode *mr = find_ray_length_map_range(factor)) {
        const bool inv = is_pure_invisible(m2) && !is_pure_invisible(m1);
        out = inv ? m1 : m2;
        out.camera_ray_transparent = out.camera_ray_transparent || all_cam_t;
        out.shadow_ray_transparent = out.shadow_ray_transparent || all_shd_t;
        out.diffuse_ray_transparent = out.diffuse_ray_transparent || all_dif_t;
        out.glossy_ray_transparent = out.glossy_ray_transparent || all_gls_t;
        out.transmission_ray_transparent = out.transmission_ray_transparent || all_trn_t;
        out.ray_length_map_node = mr;
        out.ray_length_invert = inv;
        return;
      }
    }
    if (out.ray_length_map_node == nullptr) {
      if (m1.ray_length_map_node != nullptr) {
        out.ray_length_map_node = m1.ray_length_map_node;
        out.ray_length_invert = m1.ray_length_invert;
      }
      else if (m2.ray_length_map_node != nullptr) {
        out.ray_length_map_node = m2.ray_length_map_node;
        out.ray_length_invert = m2.ray_length_invert;
      }
    }
    out.surface_channels |= m1.surface_channels | m2.surface_channels;
    const float hair1 = m1.chiang_weight * (is_add ? 1.0f : 1.0f - fac);
    const float hair2 = m2.chiang_weight * (is_add ? 1.0f : fac);
    out.chiang_weight = std::min(hair1 + hair2, 1.0f);
    if (out.chiang_weight > 0.0f) {
      out.radial_roughness = math::interpolate(
          m1.radial_roughness, m2.radial_roughness, hair2 / (hair1 + hair2));
    }
    out.uses_principled_npr = m1.uses_principled_npr || m2.uses_principled_npr;
    out.preshaded = m1.preshaded || m2.preshaded;
    out.dynamic_emission = m1.dynamic_emission || m2.dynamic_emission;
    out.transparent_closure = m1.transparent_closure || m2.transparent_closure;
    if (factor && factor->link && factor->link->is_used() &&
        factor->link->fromnode->type_legacy != SH_NODE_VALUE)
    {
      /* Even two constant closures can vary across the surface or between its sides.
       * Evaluate only the differing channels. Keep the CPU average as the NEE proposal. */
      if (m1.emission != m2.emission || m1.emission_tex.image || m2.emission_tex.image) {
        out.surface_channels |= PT_SURFACE_EMISSION;
        out.dynamic_emission = true;
      }
      if (m1.base_color != m2.base_color || m1.base_color_tex.image || m2.base_color_tex.image) {
        out.surface_channels |= PT_SURFACE_COLOR;
      }
      if (m1.roughness != m2.roughness) {
        out.surface_channels |= PT_SURFACE_ROUGHNESS;
      }
      if (m1.metallic != m2.metallic) {
        out.surface_channels |= PT_SURFACE_METALLIC;
      }
      if (m1.transmission != m2.transmission && !out.transparent_closure) {
        out.surface_channels |= PT_SURFACE_TRANSMISSION;
      }
      if (m1.alpha != m2.alpha) {
        out.surface_channels |= PT_SURFACE_ALPHA;
      }
    }
    if (out.transparent_closure) {
      /* The graph already weights emission and transmittance. A transparent closure is a
       * straight continuation, not a dielectric interface. Keep any actual glass lobe. */
      out.surface_channels |= PT_SURFACE_COLOR | PT_SURFACE_EMISSION | PT_SURFACE_ALPHA;
      if (m1.transparent_closure && m1.alpha == 0.0f) {
        m1.transmission = 0.0f;
      }
      if (m2.transparent_closure && m2.alpha == 0.0f) {
        m2.transmission = 0.0f;
      }
    }
    if (is_add) {
      const bool m1_passive = (n1 == nullptr) || m1.pure_emission_only || m1.pure_white_transparent;
      const bool m2_passive = (n2 == nullptr) || m2.pure_emission_only || m2.pure_white_transparent;
      if ((n1 != nullptr && m1.pure_white_transparent && m2_passive) ||
          (n2 != nullptr && m2.pure_white_transparent && m1_passive))
      {
        out.pure_white_transparent = true;
        out.shadow_white_transparent_add = true;
      }
      out.base_color = math::min(m1.base_color + m2.base_color, float4(1.0f));
      out.emission = m1.emission + m2.emission;
      out.transmission = std::max(m1.transmission, m2.transmission);
      out.coat_weight = std::max(m1.coat_weight, m2.coat_weight);
      out.alpha = std::max(m1.alpha, m2.alpha);
      out.dispersion_inv_abbe = std::max(m1.dispersion_inv_abbe, m2.dispersion_inv_abbe);
    }
    else {
      out.base_color = m1.base_color * (1.0f - fac) + m2.base_color * fac;
      out.roughness = m1.roughness * (1.0f - fac) + m2.roughness * fac;
      out.diffuse_roughness = m1.diffuse_roughness * (1.0f - fac) + m2.diffuse_roughness * fac;
      out.metallic = m1.metallic * (1.0f - fac) + m2.metallic * fac;
      out.transmission = m1.transmission * (1.0f - fac) + m2.transmission * fac;
      out.ior = m1.ior * (1.0f - fac) + m2.ior * fac;
      out.coat_weight = m1.coat_weight * (1.0f - fac) + m2.coat_weight * fac;
      out.coat_roughness = m1.coat_roughness * (1.0f - fac) + m2.coat_roughness * fac;
      out.coat_ior = m1.coat_ior * (1.0f - fac) + m2.coat_ior * fac;
      out.coat_tint = m1.coat_tint * (1.0f - fac) + m2.coat_tint * fac;
      out.specular_ior_level = m1.specular_ior_level * (1.0f - fac) +
                               m2.specular_ior_level * fac;
      out.specular_tint = m1.specular_tint * (1.0f - fac) + m2.specular_tint * fac;
      out.sheen_weight = m1.sheen_weight * (1.0f - fac) + m2.sheen_weight * fac;
      out.sheen_roughness = m1.sheen_roughness * (1.0f - fac) + m2.sheen_roughness * fac;
      out.sheen_tint = m1.sheen_tint * (1.0f - fac) + m2.sheen_tint * fac;
      out.alpha = m1.alpha * (1.0f - fac) + m2.alpha * fac;
      out.emission = m1.emission * (1.0f - fac) + m2.emission * fac;
      out.dispersion_inv_abbe = m1.dispersion_inv_abbe * (1.0f - fac) +
                                m2.dispersion_inv_abbe * fac;
    }
    const float scatter1 = m1.subsurface_weight * (is_add ? 1.0f : 1.0f - fac);
    const float scatter2 = m2.subsurface_weight * (is_add ? 1.0f : fac);
    out.subsurface_weight = std::min(scatter1 + scatter2, 1.0f);
    if (out.subsurface_weight > 0.0f) {
      const float blend = scatter2 / (scatter1 + scatter2);
      out.subsurface_radius = math::interpolate(m1.subsurface_radius * m1.subsurface_scale,
                                                m2.subsurface_radius * m2.subsurface_scale,
                                                blend);
      out.subsurface_scale = 1.0f;
      out.subsurface_anisotropy = math::interpolate(
          m1.subsurface_anisotropy, m2.subsurface_anisotropy, blend);
      out.subsurface_legacy = blend < 0.5f ? m1.subsurface_legacy : m2.subsurface_legacy;
    }
    const bool pick_m1 = (fac < 0.5f);
    out.base_color_tex = (pick_m1 && m1.base_color_tex.image) ?
                             m1.base_color_tex :
                             (m2.base_color_tex.image ? m2.base_color_tex : m1.base_color_tex);
    out.roughness_tex = (pick_m1 && m1.roughness_tex.image) ?
                            m1.roughness_tex :
                            (m2.roughness_tex.image ? m2.roughness_tex : m1.roughness_tex);
    out.metallic_tex = (pick_m1 && m1.metallic_tex.image) ?
                           m1.metallic_tex :
                           (m2.metallic_tex.image ? m2.metallic_tex : m1.metallic_tex);
    out.normal_tex = (pick_m1 && m1.normal_tex.image) ?
                         m1.normal_tex :
                         (m2.normal_tex.image ? m2.normal_tex : m1.normal_tex);
    out.emission_tex = (pick_m1 && m1.emission_tex.image) ?
                           m1.emission_tex :
                           (m2.emission_tex.image ? m2.emission_tex : m1.emission_tex);
    out.alpha_tex = (pick_m1 && m1.alpha_tex.image) ?
                        m1.alpha_tex :
                        (m2.alpha_tex.image ? m2.alpha_tex : m1.alpha_tex);
    out.transmission_tex = (pick_m1 && m1.transmission_tex.image) ?
                               m1.transmission_tex :
                               (m2.transmission_tex.image ? m2.transmission_tex :
                                                            m1.transmission_tex);
    out.thin_walled = m1.thin_walled || m2.thin_walled;
    const bool has_linked_fac = !is_add && factor != nullptr && factor->link != nullptr &&
                                factor->link->is_used();
    const bool m1_active = is_add || has_linked_fac || fac < 1.0f - 1e-5f;
    const bool m2_active = is_add || has_linked_fac || fac > 1e-5f;
    const bool m1_glass = m1_active && !m1.is_translucent && !m1.transparent_closure &&
                          m1.transmission > 0.01f;
    const bool m2_glass = m2_active && !m2.is_translucent && !m2.transparent_closure &&
                          m2.transmission > 0.01f;
    out.is_translucent = ((m1_active && m1.is_translucent) || (m2_active && m2.is_translucent)) &&
                         !(m1_glass || m2_glass);
    if (out.is_translucent) {
      const float w1 = m1_active ? (is_add ? 1.0f : (1.0f - fac)) : 0.0f;
      const float w2 = m2_active ? (is_add ? 1.0f : fac) : 0.0f;
      const float t_w1 = (m1_active && m1.is_translucent) ? w1 : 0.0f;
      const float t_w2 = (m2_active && m2.is_translucent) ? w2 : 0.0f;
      const float t_sum = t_w1 + t_w2;
      if (t_sum > 1e-6f) {
        out.translucent_color = (m1.translucent_color * t_w1 + m2.translucent_color * t_w2) /
                                t_sum;
      }
      const float d_w1 = (m1_active && !m1.is_translucent && !m1.transparent_closure) ? w1 : 0.0f;
      const float d_w2 = (m2_active && !m2.is_translucent && !m2.transparent_closure) ? w2 : 0.0f;
      const float d_sum = d_w1 + d_w2;
      if (d_sum > 1e-6f) {
        const float4 d_col = (m1.base_color * d_w1 + m2.base_color * d_w2) / d_sum;
        out.base_color = float4(d_col.xyz(), out.base_color.w);
      }
    }
    out.diffuse_only = m1.diffuse_only && m2.diffuse_only;
    if (out.diffuse_only) {
      out.specular_ior_level = 0.0f;
    }
    out.glossy_flags = (!has_linked_fac && m1.diffuse_only) ? m2.glossy_flags :
                       (!has_linked_fac && m2.diffuse_only) ? m1.glossy_flags :
                                                              (m1.glossy_flags & m2.glossy_flags);
    out.base_color_resolved = m1.base_color_resolved && m2.base_color_resolved;
    out.is_fallback = m1.is_fallback && m2.is_fallback;
  }
  else if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
    Vector<const bNode *, 4> sub_group(group);
    sub_group.append(node);
    const SurfaceInput shader = resolve_surface_input(
        group_output_input(*node, group_output_socket), sub_group);
    const bNodeSocket *socket = shader.socket;
    if (socket && socket->type == SOCK_SHADER && socket->link && socket->link->is_used()) {
      extract_surface_node(
          socket->link->fromnode, out, cache, depth + 1, shader.group, socket->link->fromsock);
    }
    else {
      out.surface_channels |= PT_SURFACE_COLOR | PT_SURFACE_EMISSION | PT_SURFACE_ROUGHNESS |
                              PT_SURFACE_METALLIC | PT_SURFACE_TRANSMISSION | PT_SURFACE_ALPHA;
    }
  }
  else if (node->type_legacy == SH_NODE_NPR_SURFACE_DIFFUSION) {
    out.surface_channels |= PT_SURFACE_COLOR | PT_SURFACE_EMISSION;
    out.preshaded = true;
  }
  else if (!node_has_shader_output(*node)) {
    /* Implicit color/value-to-closure cast directly linked to Material Output.Surface:
     * in Blender this is an opaque unlit emission surface, never alpha/transmissive.
     * Leave out.is_unlit false so secondary rays still read per-sample pt_surface_samples
     * (where eevee_surf_hit_eval_frag.glsl encodes unlit from sd.bake_color_weight). */
    out.surface_channels |= PT_SURFACE_EMISSION;
    out.dynamic_emission = true;
  }
  else {
    /* Unrecognized shader node evaluated by the GPU node compiler. */
    out.surface_channels |= PT_SURFACE_COLOR | PT_SURFACE_EMISSION | PT_SURFACE_ROUGHNESS |
                            PT_SURFACE_METALLIC | PT_SURFACE_TRANSMISSION | PT_SURFACE_ALPHA;
  }
}
/* Extract World Background (supports MixShader + LightPath IsCameraRay, Mapping rotation,
 * and Environment Texture HDRI for indirect bounces). */
struct ExtractedWorld {
  bool use_capture = false;
  float3 fallback_color = float3(0.0f);
  blender::Image *env_image = nullptr;
  ImageUser env_iuser = {};
  bool has_env_iuser = false;
  float env_strength = 1.0f;
  float4x4 world_to_env = float4x4::identity();
};

const bNode *find_world_env_tex_node(const bNode *node,
                                    int depth = 0,
                                    const bNode *parent_group = nullptr,
                                    const bNodeSocket *group_output_socket = nullptr)
{
  node = unwrap_reroute(node);
  if (node == nullptr || depth > 8) {
    return nullptr;
  }
  if (node->type_legacy == NODE_GROUP_INPUT && parent_group != nullptr &&
      group_output_socket != nullptr)
  {
    const char *in_id = group_output_socket->identifier;
    const char *in_name = group_output_socket->name;
    const bNodeSocket *matched = nullptr;
    for (const bNodeSocket &gs : parent_group->inputs) {
      if (STREQ(gs.identifier, in_id)) {
        matched = &gs;
        break;
      }
    }
    if (matched == nullptr) {
      for (const bNodeSocket &gs : parent_group->inputs) {
        if (STREQ(gs.name, in_name)) {
          matched = &gs;
          break;
        }
      }
    }
    return (matched && matched->link) ?
               find_world_env_tex_node(
                   matched->link->fromnode, depth + 1, nullptr, matched->link->fromsock) :
               nullptr;
  }
  if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
    const bNodeTree *group_ntree = reinterpret_cast<const bNodeTree *>(node->id);
    const bNode *active_out = nullptr;
    for (const bNode &gn : group_ntree->nodes) {
      if (gn.type_legacy == NODE_GROUP_OUTPUT) {
        if ((gn.flag & NODE_DO_OUTPUT) != 0) {
          active_out = &gn;
          break;
        }
        if (active_out == nullptr) {
          active_out = &gn;
        }
      }
    }
    if (active_out != nullptr) {
      const bNodeSocket *matched = nullptr;
      if (group_output_socket != nullptr) {
        for (const bNodeSocket &in : active_out->inputs) {
          if (STREQ(in.identifier, group_output_socket->identifier)) {
            if (in.link && in.link->is_used() && in.link->fromnode) {
              matched = &in;
            }
            break;
          }
        }
      }
      if (matched == nullptr) {
        for (const bNodeSocket &in : active_out->inputs) {
          if (in.type == SOCK_RGBA && in.link && in.link->is_used() && in.link->fromnode) {
            matched = &in;
            break;
          }
        }
      }
      if (matched != nullptr) {
        return find_world_env_tex_node(
            matched->link->fromnode, depth + 1, node, matched->link->fromsock);
      }
    }
    return nullptr;
  }
  if (STREQ(node->idname, "ShaderNodeTexEnvironment") || STREQ(node->idname, "ShaderNodeTexSky")) {
    return node;
  }
  if (STREQ(node->idname, "ShaderNodeMix") || STREQ(node->idname, "ShaderNodeMixRGB")) {
    const bool is_legacy = STREQ(node->idname, "ShaderNodeMixRGB");
    const bNodeSocket *sa = find_input_socket_typed(*node, is_legacy ? "Color1" : "A", SOCK_RGBA);
    if (sa && sa->link) {
      if (const bNode *a = find_world_env_tex_node(
              sa->link->fromnode, depth + 1, parent_group, sa->link->fromsock))
      {
        return a;
      }
    }
    const bNodeSocket *sb = find_input_socket_typed(*node, is_legacy ? "Color2" : "B", SOCK_RGBA);
    return (sb && sb->link) ?
               find_world_env_tex_node(
                   sb->link->fromnode, depth + 1, parent_group, sb->link->fromsock) :
               nullptr;
  }
  if (STREQ(node->idname, "ShaderNodeHueSaturation") ||
      STREQ(node->idname, "ShaderNodeBrightContrast") || STREQ(node->idname, "ShaderNodeGamma") ||
      STREQ(node->idname, "ShaderNodeInvert"))
  {
    const bNodeSocket *sc = find_input_socket_typed(*node, "Color", SOCK_RGBA);
    return (sc && sc->link) ?
               find_world_env_tex_node(
                   sc->link->fromnode, depth + 1, parent_group, sc->link->fromsock) :
               nullptr;
  }
  return nullptr;
}

void extract_world_node(const bNode *node,
                        ExtractedWorld &out,
                        ImageAverageCache &cache,
                        int depth = 0,
                        bool cycles_align = false,
                        SurfaceGroupPath parent_group = {},
                        const bNodeSocket *group_output_socket = nullptr)
{
  node = unwrap_reroute(node);
  if (node == nullptr || depth > 8) {
    return;
  }
  if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
    const bNodeTree *group_ntree = reinterpret_cast<const bNodeTree *>(node->id);
    const bNode *active_out = nullptr;
    for (const bNode &gn : group_ntree->nodes) {
      if (gn.type_legacy == NODE_GROUP_OUTPUT) {
        if ((gn.flag & NODE_DO_OUTPUT) != 0) {
          active_out = &gn;
          break;
        }
        if (active_out == nullptr) {
          active_out = &gn;
        }
      }
    }
    const bNode *shader_src = nullptr;
    const bNodeSocket *shader_src_sock = nullptr;
    if (active_out != nullptr) {
      if (group_output_socket != nullptr) {
        for (const bNodeSocket &in : active_out->inputs) {
          if (STREQ(in.identifier, group_output_socket->identifier)) {
            if (in.type == SOCK_SHADER && in.link && in.link->is_used() && in.link->fromnode) {
              shader_src = in.link->fromnode;
              shader_src_sock = in.link->fromsock;
            }
            break;
          }
        }
      }
      if (shader_src == nullptr) {
        for (const bNodeSocket &in : active_out->inputs) {
          if (in.type == SOCK_SHADER && in.link && in.link->is_used() && in.link->fromnode) {
            shader_src = in.link->fromnode;
            shader_src_sock = in.link->fromsock;
            break;
          }
        }
      }
    }
    if (shader_src != nullptr) {
      Vector<const bNode *, 4> sub_group(parent_group);
      sub_group.append(node);
      extract_world_node(
          shader_src, out, cache, depth + 1, cycles_align, sub_group, shader_src_sock);
    }
    return;
  }
  if (STREQ(node->idname, "ShaderNodeMixShader")) {
    const bNodeLink *shaders[2] = {};
    int index = 0;
    for (const bNodeSocket &socket : node->inputs) {
      if (socket.type == SOCK_SHADER && index < 2) {
        shaders[index++] = socket.link && socket.link->is_used() ? socket.link : nullptr;
      }
    }
    /* The camera has its own world pass. For the shared indirect environment, resolve
     * a definite diffuse branch even when Math or a node group combines ray flags. */
    bool used_light_path = false;
    const auto factor = eval_light_path_factor_interval(
        find_input_socket_typed(*node, "Fac", SOCK_FLOAT),
        PT_LP_DIFFUSE,
        cache,
        used_light_path,
        parent_group);
    const bNodeLink *selected = shaders[1] ? shaders[1] : shaders[0];
    if (used_light_path && factor && (factor->hi <= 0.0f || factor->lo >= 1.0f)) {
      selected = shaders[factor->lo >= 1.0f ? 1 : 0];
    }
    if (selected) {
      extract_world_node(
          selected->fromnode, out, cache, depth + 1, cycles_align, parent_group, selected->fromsock);
    }
    return;
  }
  if (STREQ(node->idname, "ShaderNodeBackground")) {
    out.env_strength = eval_float_socket(*node, "Strength", 1.0f, cache, 0, parent_group);
    const bNodeSocket *col_sock = find_input_socket_typed(*node, "Color", SOCK_RGBA);
    const bNode *col_src = (col_sock && col_sock->link) ?
                               unwrap_reroute(col_sock->link->fromnode) :
                               nullptr;
    const bNodeSocket *col_from_sock = (col_sock && col_sock->link) ? col_sock->link->fromsock :
                                                                      nullptr;
    if (col_src != nullptr) {
      if (const bNode *env_node = find_world_env_tex_node(
              col_src, 0, parent_group.is_empty() ? nullptr : parent_group.last(), col_from_sock))
      {
        /* Preserve the evaluated sky, including its sun and any color corrections. */
        if (STREQ(env_node->idname, "ShaderNodeTexSky")) {
          out.use_capture = true;
          out.env_strength = 1.0f;
          return;
        }
        out.env_image = reinterpret_cast<blender::Image *>(env_node->id);
        if (STREQ(env_node->idname, "ShaderNodeTexEnvironment") && env_node->storage != nullptr) {
          out.env_iuser = static_cast<const NodeTexEnvironment *>(env_node->storage)->iuser;
          out.has_env_iuser = true;
        }
        const ImageUser *env_iuser_ptr = out.has_env_iuser ? &out.env_iuser : nullptr;
        /* 若中间接了 HueSat/Mix/BrightContrast 调亮调暗，按求值均值缩放 env_strength */
        if (env_node != col_src) {
          const float4 mod_c = eval_color_socket(
              *node, "Color", float4(1.0f), cache, 0, nullptr, parent_group);
          const float4 raw_c = image_average_linear_color(out.env_image, env_iuser_ptr, cache);
          const float mod_l = 0.2126f * mod_c.x + 0.7152f * mod_c.y + 0.0722f * mod_c.z;
          const float raw_l = 0.2126f * raw_c.x + 0.7152f * raw_c.y + 0.0722f * raw_c.z;
          if (raw_l > 1e-5f) {
            out.env_strength *= std::clamp(mod_l / raw_l, 0.0f, 16.0f);
          }
        }
        out.fallback_color = float3(image_average_linear_color(out.env_image, env_iuser_ptr, cache).xyz()) *
                             out.env_strength;
        const bNodeSocket *vec_sock = bke::node_find_socket(*env_node, SOCK_IN, UString("Vector"));
        const bNode *vec_src = (vec_sock && vec_sock->link) ? unwrap_reroute(vec_sock->link->fromnode) :
                                                             nullptr;
        if (vec_src != nullptr && STREQ(vec_src->idname, "ShaderNodeMapping")) {
          const float3 rotation = eval_vector_socket(*vec_src, "Rotation", float3(0.0f));
          const float4x4 transform = math::from_rotation<float4x4>(math::EulerXYZ(rotation));
          /* As in the Mapping shader, only texture coordinates use the inverse transform. */
          out.world_to_env = vec_src->custom1 == NODE_MAPPING_TYPE_TEXTURE ?
                                 math::transpose(transform) :
                                 transform;
        }
        return;
      }
    }
    bool col_resolved = true;
    const float4 c = eval_color_socket(
        *node, "Color", float4(0.05f, 0.05f, 0.05f, 1.0f), cache, 0, &col_resolved, parent_group);
    out.fallback_color = float3(c.x, c.y, c.z) * out.env_strength;
    /* The material estimator returns a mean of the ramp stops. A linked factor can
     * instead vary over the sky and must be evaluated in the directional capture. */
    const bNodeSocket *ramp_factor = col_src && STREQ(col_src->idname, "ShaderNodeValToRGB") ?
                                         find_input_socket_typed(*col_src, "Fac", SOCK_FLOAT) :
                                         nullptr;
    const bool linked_ramp = ramp_factor && ramp_factor->link && ramp_factor->link->is_used();
    if (cycles_align && col_src && (!col_resolved || linked_ramp)) {
      out.use_capture = true;
      out.env_strength = 1.0f;
    }
  }
}

std::string json_escape(const std::string &value)
{
  std::string escaped;
  escaped.reserve(value.size());
  for (const char c : value) {
    switch (c) {
      case '\\':
        escaped += "\\\\";
        break;
      case '"':
        escaped += "\\\"";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '\t':
        escaped += "\\t";
        break;
      default:
        escaped += c;
        break;
    }
  }
  return escaped;
}

}  // namespace

void PathTracingModule::retire_gpu_resources_tick()
{
  for (int64_t i = retired_tlas_.size() - 1; i >= 0; i--) {
    if (--retired_tlas_[i].frames_left <= 0) {
      retired_tlas_.remove_and_reorder(i);
    }
  }
  for (int64_t i = retired_textures_.size() - 1; i >= 0; i--) {
    if (--retired_textures_[i].frames_left <= 0) {
      if (retired_textures_[i].tex != nullptr) {
        GPU_texture_free(retired_textures_[i].tex);
      }
      retired_textures_.remove_and_reorder(i);
    }
  }
  for (int64_t i = retired_geometry_.size() - 1; i >= 0; i--) {
    if (--retired_geometry_[i].frames_left <= 0) {
      retired_geometry_.remove_and_reorder(i);
    }
  }
}

PathTracingModule::~PathTracingModule()
{
  if ((!retired_tlas_.is_empty() || !retired_textures_.is_empty() ||
       !retired_geometry_.is_empty() || !geometry_.is_empty() ||
       world_env_gpu_tx_ != nullptr || !active_mat_textures_.is_empty()) &&
      GPU_context_active_get() != nullptr)
  {
    GPU_finish();
  }
  retired_tlas_.clear();
  retired_geometry_.clear();
  geometry_.clear();
  shell_geometry_.clear();
  empty_tlas_.reset();
  for (RetiredTexture &rt : retired_textures_) {
    if (rt.tex != nullptr) {
      GPU_texture_free(rt.tex);
    }
  }
  retired_textures_.clear();
  if (world_env_gpu_tx_ != nullptr) {
    GPU_texture_free(world_env_gpu_tx_);
    world_env_gpu_tx_ = nullptr;
  }
  for (gpu::Texture *texture : active_mat_textures_) {
    GPU_TEXTURE_FREE_SAFE(texture);
  }
#ifdef WITH_VULKAN_BACKEND
  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    if (!animation_slot_) {
      gpu::dlss_rr_destroy_viewport(this);
      gpu::oidn3_destroy_viewport(this);
      gpu::nrd_destroy_viewport(this);
    }
    for (int f = 0; f < 6; f++) {
      gpu::dlss_rr_destroy_viewport(&pano_face_tokens_[f]);
      gpu::oidn3_destroy_viewport(&pano_face_tokens_[f]);
      gpu::nrd_destroy_viewport(&pano_face_tokens_[f]);
    }
  }
#endif
#ifdef WITH_VULKAN_BACKEND
  if (rt_pipeline_) {
    gpu::GPU_rt_pipeline_free(rt_pipeline_);
    rt_pipeline_ = nullptr;
  }
  if (rt_ser_surface_pipeline_) {
    gpu::GPU_rt_pipeline_free(rt_ser_surface_pipeline_);
    rt_ser_surface_pipeline_ = nullptr;
  }
  if (rt_ser_simple_vol_pipeline_) {
    gpu::GPU_rt_pipeline_free(rt_ser_simple_vol_pipeline_);
    rt_ser_simple_vol_pipeline_ = nullptr;
  }
  if (rt_compute_pipeline_) {
    gpu::GPU_rt_pipeline_free(rt_compute_pipeline_);
    rt_compute_pipeline_ = nullptr;
  }
  if (rt_surface_pipeline_) {
    gpu::GPU_rt_pipeline_free(rt_surface_pipeline_);
    rt_surface_pipeline_ = nullptr;
  }
  if (rt_simple_vol_pipeline_) {
    gpu::GPU_rt_pipeline_free(rt_simple_vol_pipeline_);
    rt_simple_vol_pipeline_ = nullptr;
  }
  if (rt_shadow_pipeline_) {
    gpu::GPU_rt_pipeline_free(rt_shadow_pipeline_);
    rt_shadow_pipeline_ = nullptr;
  }
  if (sharc_train_pipeline_) {
    gpu::GPU_rt_pipeline_free(sharc_train_pipeline_);
    sharc_train_pipeline_ = nullptr;
  }
  auto free_rpte = [](gpu::RTPipeline *&pipe) {
    if (pipe) {
      gpu::GPU_rt_pipeline_free(pipe);
      pipe = nullptr;
    }
  };
  free_rpte(rpte_dupmap_pipe_);
  free_rpte(rpte_temporal_pipe_);
  free_rpte(rpte_spatial_pipe_);
  free_rpte(rpte_resolve_pipe_);
#endif
}

static int path_tracing_features(const SceneEEVEE &settings)
{
  int features = settings.pathtracing_feature_initialized ?
                     settings.pathtracing_feature_flags :
                     (PATHTRACING_EEVEE_FEATURE_SHARC | PATHTRACING_EEVEE_FEATURE_NEEAT |
                      PATHTRACING_EEVEE_FEATURE_CAUSTICS | PATHTRACING_EEVEE_FEATURE_SSS |
                      PATHTRACING_EEVEE_FEATURE_VOLUME | PATHTRACING_EEVEE_FEATURE_HAIR |
                      PATHTRACING_EEVEE_FEATURE_PSR | PATHTRACING_EEVEE_FEATURE_RR);
  /* Keep viewport shader requests and dispatches consistent for direct-only renders.
   * A zero value in older files selects the default segment count. */
  if (settings.pathtracing_max_bounces == 1) {
    features &= ~(PATHTRACING_EEVEE_FEATURE_SHARC | PATHTRACING_EEVEE_FEATURE_RESTIR_GI |
                  PATHTRACING_EEVEE_FEATURE_PSR);
  }
  /* There is no temporal checkerboard reconstruction in this pipeline yet.
   * Keep old DNA values readable, but never let the dormant flag affect PT. */
  return features & ~PATHTRACING_EEVEE_FEATURE_CHECKERBOARD;
}

static int active_path_tracing_features(const SceneEEVEE &settings, const PathTracingModule &pt)
{
  /* Prewarm and dispatch must agree. A final render waits for every requested pipeline. */
  int features = path_tracing_features(settings);
  if (settings.pathtracing_preset == PATHTRACING_EEVEE_PRESET_REFERENCE ||
      pt.sequence_unbiased_final())
  {
    features &= ~(PATHTRACING_EEVEE_FEATURE_SHARC | PATHTRACING_EEVEE_FEATURE_RESTIR_GI);
  }
  else if (pt.sequence_render_active() &&
           settings.pathtracing_seq_sharc_policy == PATHTRACING_EEVEE_SEQ_SHARC_DISABLED)
  {
    features &= ~PATHTRACING_EEVEE_FEATURE_SHARC;
  }
  return features;
}

bool PathTracingModule::needs_gpu_froxel_volume() const
{
  return enabled_ && has_gpu_froxel_volumes_ && !has_real_vdb_volumes_ && inst_.volume.enabled();
}

#ifdef WITH_EEVEE_PT_SER
bool PathTracingModule::use_surface_shader() const
{
  /* VDB shadow rays test the grid count independently of the volume scattering flag. */
  if (!has_volumes_ && data_buf_.vol_lpv_dims_count.w == 0u) {
    return true;
  }
  /* When raster volume handles primary camera scattering and there are no VDB or procedural
   * GPU froxel volumes, secondary bounces only need lightweight analytic Beer-Lambert
   * attenuation (b_vsteps == 0), so viewport AUTO can stay on the fast Compute Surface kernel. */
  const bool is_ref_preset =
      (inst_.scene->eevee.pathtracing_preset == PATHTRACING_EEVEE_PRESET_REFERENCE) ||
      sequence_unbiased_final();
  return !is_ref_preset && data_buf_.vol_lpv_dims_count.w == 0u && !has_gpu_froxel_volumes_ &&
         inst_.volume.enabled() && inst_.volume.use_raster_volume();
}

bool PathTracingModule::use_simple_vol_shader() const
{
  return !use_surface_shader() && has_volumes_ && data_buf_.vol_lpv_dims_count.w == 0u;
}

bool PathTracingModule::use_ser_pipeline() const
{
  const SceneEEVEE &settings = inst_.scene->eevee;
  if (!settings.pathtracing_feature_initialized || !GPU_ser_nv_support()) {
    return false;
  }
  if (settings.pathtracing_tracing_backend == PATHTRACING_EEVEE_TRACE_AUTO) {
    if (!use_surface_shader() || mat_tex_list_.size() > 16) {
      return true;
    }
    /* Count the synchronized scene, not the shadow shells added during dispatch. */
    if (inst_.is_viewport() && !inst_.is_viewport_image_render && base_instance_count_ <= 64) {
      return false;
    }
    /* Instance count alone does not imply divergent shading. Keep the inline surface
     * kernel for opaque NRD renders, but retain SER for glass and alpha traversal. */
    return has_caustic_glass_ || has_deferred_alpha_ || !denoise_enabled() ||
           settings.pathtracing_denoiser_backend != PATHTRACING_EEVEE_DENOISER_NRD_SH;
  }
  return settings.pathtracing_tracing_backend == PATHTRACING_EEVEE_TRACE_RAYGEN_SER;
}

PathTracingModule::SerShader PathTracingModule::trace_ser_shader()
{
  if (use_surface_shader()) {
    return {"EEVEE_PT_SER_SURFACE",
            {reinterpret_cast<const uint32_t *>(&datatoc_pt_raygen_ser_surface_spv[0][0]),
             datatoc_pt_raygen_ser_surface_spv_size / 4},
            rt_ser_surface_pipeline_};
  }
  if (use_simple_vol_shader()) {
    return {"EEVEE_PT_SER_SIMPLE_VOL",
            {reinterpret_cast<const uint32_t *>(&datatoc_pt_raygen_ser_simple_vol_spv[0][0]),
             datatoc_pt_raygen_ser_simple_vol_spv_size / 4},
            rt_ser_simple_vol_pipeline_};
  }
  return {"EEVEE_PT_SER",
          {reinterpret_cast<const uint32_t *>(&datatoc_pt_raygen_ser_spv[0][0]),
           datatoc_pt_raygen_ser_spv_size / 4},
          rt_pipeline_};
}

PathTracingModule::ComputeShader PathTracingModule::trace_compute_shader()
{
  if (use_surface_shader()) {
    return {"EEVEE_PT_COMPUTE_SURFACE",
            {reinterpret_cast<const uint32_t *>(&datatoc_pt_trace_compute_surface_spv[0][0]),
             datatoc_pt_trace_compute_surface_spv_size / 4},
            rt_surface_pipeline_};
  }
  if (use_simple_vol_shader()) {
    return {"EEVEE_PT_COMPUTE_SIMPLE_VOL",
            {reinterpret_cast<const uint32_t *>(&datatoc_pt_trace_compute_simple_vol_spv[0][0]),
             datatoc_pt_trace_compute_simple_vol_spv_size / 4},
            rt_simple_vol_pipeline_};
  }
  return {"EEVEE_PT_COMPUTE",
          {reinterpret_cast<const uint32_t *>(&datatoc_pt_trace_compute_spv[0][0]),
           datatoc_pt_trace_compute_spv_size / 4},
          rt_compute_pipeline_};
}

static Span<uint32_t> sharc_train_spv()
{
  return {reinterpret_cast<const uint32_t *>(&datatoc_pt_sharc_train_spv[0][0]),
          datatoc_pt_sharc_train_spv_size / 4};
}

static Span<uint32_t> shadow_spv(const bool pos_fetch)
{
  if (pos_fetch) {
    return {reinterpret_cast<const uint32_t *>(&datatoc_pt_hardware_shadows_spv[0][0]),
            datatoc_pt_hardware_shadows_spv_size / 4};
  }
  return {reinterpret_cast<const uint32_t *>(&datatoc_pt_hardware_shadows_noposfetch_spv[0][0]),
          datatoc_pt_hardware_shadows_noposfetch_spv_size / 4};
}
#endif

bool PathTracingModule::ensure_shadow_pipeline(bool wait_ready)
{
#ifdef WITH_EEVEE_PT_SER
  if (rt_shadow_pipeline_ != nullptr || !GPU_ray_query_support()) {
    return false;
  }
  const bool pos_fetch = GPU_ray_tracing_position_fetch_support();
  const char *pipe_name = pos_fetch ? "EEVEE_PT_HardwareShadows" :
                                      "EEVEE_PT_HardwareShadows_NoPosFetch";
  const Span<uint32_t> spv = shadow_spv(pos_fetch);
  if (wait_ready) {
    rt_shadow_pipeline_ = gpu::GPU_rt_compute_pipeline_create(pipe_name, spv);
    if (shadow_pipeline_pending_ && rt_shadow_pipeline_ != nullptr) {
      shadow_pipeline_pending_ = false;
      return true;
    }
    shadow_pipeline_pending_ = false;
    return false;
  }
  if (gpu::GPU_rt_compute_pipeline_request(pipe_name, spv)) {
    rt_shadow_pipeline_ = gpu::GPU_rt_compute_pipeline_create(pipe_name, spv);
    if (rt_shadow_pipeline_ != nullptr) {
      if (shadow_pipeline_pending_) {
        shadow_pipeline_pending_ = false;
        return true;
      }
      return false;
    }
    shadow_pipeline_pending_ = false;
    return false;
  }
  shadow_pipeline_pending_ = true;
  if (inst_.is_viewport()) {
    DRW_viewport_request_redraw();
  }
  return false;
#else
  UNUSED_VARS(wait_ready);
  return false;
#endif
}

bool PathTracingModule::poll_pipelines_ready(int *r_done, int *r_total, const bool wait_aux)
{
  int done = 0;
  int total = 0;
  bool ready = true;
#ifdef WITH_EEVEE_PT_SER
  const SceneEEVEE &settings = inst_.scene->eevee;
  const int features = active_path_tracing_features(settings, *this);
  total++;
  bool pending;
  trace_pipeline_get(&pending);
  if (pending) {
    ready = false;
  }
  else {
    done++;
  }
  if ((features & PATHTRACING_EEVEE_FEATURE_SHARC) != 0) {
    const bool sharc_ready =
        sharc_train_pipeline_ != nullptr ||
        gpu::GPU_rt_compute_pipeline_request("EEVEE_PT_SHARC_TRAIN", sharc_train_spv());
    if (wait_aux) {
      total++;
      if (sharc_ready) {
        done++;
      }
      else {
        ready = false;
      }
    }
  }
  if ((features & PATHTRACING_EEVEE_FEATURE_RESTIR_GI) != 0) {
    auto req_rpte = [&](gpu::RTPipeline *slot,
                        const char *pname,
                        const char *spv_ptr,
                        int spv_sz) {
      const bool rpte_ready =
          slot != nullptr ||
          gpu::GPU_rt_compute_pipeline_request(
              pname, Span<uint32_t>(reinterpret_cast<const uint32_t *>(spv_ptr), spv_sz / 4));
      if (wait_aux) {
        total++;
        if (rpte_ready) {
          done++;
        }
        else {
          ready = false;
        }
      }
    };
    req_rpte(rpte_dupmap_pipe_, "EEVEE_RPTE_DUP", &datatoc_pt_rpte_dupmap_spv[0][0], datatoc_pt_rpte_dupmap_spv_size);
    req_rpte(rpte_temporal_pipe_, "EEVEE_RPTE_TMP", &datatoc_pt_rpte_temporal_spv[0][0], datatoc_pt_rpte_temporal_spv_size);
    req_rpte(rpte_spatial_pipe_, "EEVEE_RPTE_SPA", &datatoc_pt_rpte_spatial_spv[0][0], datatoc_pt_rpte_spatial_spv_size);
    req_rpte(rpte_resolve_pipe_, "EEVEE_RPTE_RES", &datatoc_pt_rpte_resolve_spv[0][0], datatoc_pt_rpte_resolve_spv_size);
  }
#else
  UNUSED_VARS(wait_aux);
#endif
  if (r_done != nullptr) {
    *r_done = done;
  }
  if (r_total != nullptr) {
    *r_total = total;
  }
  return ready;
}

bool PathTracingModule::request_viewport_pipelines()
{
  const bool defer_wait = inst_.is_viewport() && !inst_.is_viewport_image_render;
  /* In viewport, gate first-frame readiness only on the primary trace kernel while SHaRC/RPTE
   * still compile asynchronously in the background. Final renders wait for all enabled passes. */
  const bool ready = poll_pipelines_ready(&compile_done_, &compile_total_, !defer_wait);
  /* Final renders prewarm RT/Compute pipelines asynchronously in parallel with shader compilation,
   * without deferring the actual render frame. */
  return !defer_wait || (ready && !reconstruction_pending_);
}

std::string PathTracingModule::compile_status_message() const
{
  if (reconstruction_pending_ && compile_total_ > 0 && compile_done_ >= compile_total_) {
    return (inst_.scene != nullptr &&
            inst_.scene->eevee.pathtracing_denoiser_backend == PATHTRACING_EEVEE_DENOISER_OIDN3) ?
               "Initializing Open Image Denoise 3..." :
               "Initializing DLSS Ray Reconstruction...";
  }
  if (compile_total_ > 0) {
    return fmt::format(
        "Compiling EEVEE Path Tracing pipelines ({}/{})...", compile_done_, compile_total_);
  }
  return "Compiling EEVEE Path Tracing pipelines...";
}

bool PathTracingModule::wait_render_pipelines(RenderEngine *engine)
{
  if (!enabled_) {
    return true;
  }
  while (true) {
    const bool ready = poll_pipelines_ready(&compile_done_, &compile_total_);
    if (reconstruction_pending_) {
      resolve_denoiser(true);
    }
    if (ready && !reconstruction_pending_) {
      return true;
    }
    if (engine != nullptr) {
      RE_engine_update_stats(engine, nullptr, compile_status_message().c_str());
      if (RE_engine_test_break(engine)) {
        return false;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

bool PathTracingModule::init()
{
  const bool was_enabled = enabled_;
  const bool was_pending = pipeline_pending_;
  pipeline_pending_ = false;
  if (inst_.scene == nullptr || inst_.is_baking() || inst_.is_color_bake) {
    enabled_ = false;
    if (inst_.is_baking()) {
      scene_only_ = false;
    }
    return true;
  }
  const bool raytracing_enabled = (inst_.scene->eevee.flag & SCE_EEVEE_SSR_ENABLED) != 0;
  const bool pathtracing_selected = inst_.scene->eevee.ray_tracing_method ==
                                    RAYTRACE_EEVEE_METHOD_PATH_TRACING;
#ifdef WITH_EEVEE_PT_SER
  const bool ray_query_supported = GPU_backend_get_type() == GPU_BACKEND_VULKAN &&
                                   GPU_pt_ray_query_support();
#else
  const bool ray_query_supported = false;
#endif
  const bool requested = raytracing_enabled && pathtracing_selected;
  enabled_ = requested && ray_query_supported;
#ifdef WITH_EEVEE_PT_SER
  /* Poll only work requested by the last complete PT sync. A Screen Trace preview does not
   * register split light inputs, so it must not trigger a new Auto denoiser selection. */
  if (enabled_ && was_pending) {
    if (reconstruction_pending_) {
      resolve_denoiser(true);
    }
    pipeline_pending_ = !request_viewport_pipelines();
  }
  else if (enabled_ && !was_pending) {
    /* Kick off RT/Compute pipeline and explicit reconstruction denoiser prewarm asynchronously
     * without deferring Frame 1, so end_sync() still builds scene state before pipeline_pending_
     * is latched. Skip eager SURFACE prewarm when volume shading may be active so end_sync()
     * compiles the exact SIMPLE_VOL / full kernel directly on Frame 1 instead of two kernels. */
    bool may_have_volume = has_volumes_ ||
                           (inst_.depsgraph != nullptr &&
                            DEG_id_type_any_exists(inst_.depsgraph, ID_VO));
    if (!may_have_volume &&
        (path_tracing_features(inst_.scene->eevee) & PATHTRACING_EEVEE_FEATURE_VOLUME) != 0)
    {
      blender::World *bl_world = inst_.scene->world;
      if (inst_.view_layer != nullptr && inst_.depsgraph != nullptr) {
        if (blender::World *world_override = DEG_get_evaluated(
                inst_.depsgraph, inst_.view_layer->world_override))
        {
          bl_world = world_override;
        }
      }
      if (bl_world != nullptr && bl_world->nodetree != nullptr &&
          output_socket_node(*bl_world->nodetree, SH_NODE_OUTPUT_WORLD, "Volume", nullptr, true) !=
              nullptr)
      {
        may_have_volume = true;
      }
    }
    if (!may_have_volume) {
      const bool defer_wait = inst_.is_viewport() && !inst_.is_viewport_image_render;
      /* AUTO on SER devices needs this sync's instance and material counts.
       * end_sync requests the actual pipeline before the first sample. */
      const bool needs_scene_counts =
          inst_.scene->eevee.pathtracing_tracing_backend == PATHTRACING_EEVEE_TRACE_AUTO &&
          GPU_ser_nv_support();
      if (!needs_scene_counts) {
        poll_pipelines_ready(&compile_done_, &compile_total_, !defer_wait);
      }
    }
#  ifdef WITH_VULKAN_BACKEND
    if (denoise_enabled()) {
      const int backend = inst_.scene->eevee.pathtracing_feature_initialized ?
                              inst_.scene->eevee.pathtracing_denoiser_backend :
                              PATHTRACING_EEVEE_DENOISER_AUTO;
      if (backend == PATHTRACING_EEVEE_DENOISER_DLSS_RR && !dlss_rr_runtime_failed_) {
        gpu::dlss_rr_request(false);
      }
      else if (backend == PATHTRACING_EEVEE_DENOISER_OIDN3 && !oidn3_runtime_failed_) {
        gpu::oidn3_request(false);
      }
    }
#  endif
  }
#endif
  /* Preview with the normal EEVEE pipeline while the driver compiles. Keep the requested
   * scene method intact so final renders always use the selected tracing backend. */
  enabled_ = enabled_ && !pipeline_pending_;
  if (was_pending && enabled_) {
    inst_.sampling.reset();
  }
  if (!enabled_) {
    use_captured_world_ = false;
    request_world_capture_ = false;
    const bool keep_scene_cache = pipeline_pending_ || (scene_only_ && !was_enabled);
    if (!keep_scene_cache) {
      last_depsgraph_update_ = 0;
      persistent_material_cache_.clear();
      mat_textures_dirty_ = true;
      for (gpu::Texture *texture : active_mat_textures_) {
        if (texture != nullptr) {
          retired_textures_.append({texture, 4});
        }
      }
      active_mat_textures_.clear();
      active_mat_tex_keys_.clear();
    }
    image_avg_cache_.pending.clear();
    image_avg_cache_.defer = false;
    skip_sync_ = false;
    if (!keep_scene_cache) {
      has_moving_instance_ = false;
    }
    has_view_dependent_surfaces_ = false;
    refresh_view_surfaces_ = false;
    has_surface_view_ = false;
    prev_composed_valid_ = false;
    history_.nrd_session_started = false;
    components_history_valid_ = false;
    prev_components_tx_.free();
    history_.has_prev = false;
  for (PanoFaceHistory &pf : pano_face_history_) {
    pf.has_prev = false;
  }
    prev_motion_valid_ = false;
    hist_age_ping_ = 0;
    taa_history_valid_ = false;
    sharc_reset_pending_ = true;
  }
  if (requested && !ray_query_supported) {
    inst_.info_append_i18n("EEVEE Path Tracing requires a Vulkan build with hardware ray queries");
    return false;
  }
  return true;
}

/* Reuse one solid-angle-weighted proposal for image and evaluated worlds. */
void PathTracingModule::update_world_alias_table(MutableSpan<float4> pixels, int dst_w, int dst_h)
{
  constexpr int max_width = 256, max_height = 128;
  const int width = std::min(dst_w, max_width);
  const int height = std::min(dst_h, max_height);
  const int count = width * height;
  data_buf_.sharc_auto_params.z = float(width);
  data_buf_.sharc_auto_params.w = float(height);

  /* Integrate the bilinear footprint over each bin, including the half texel outside it.
   * In particular a black bin beside a bright source can still return nonzero radiance. */
  auto tent_integral = [](const float x) {
    const float t = std::max(1.0f - std::abs(x), 0.0f);
    return x < 0.0f ? 0.5f * t * t : 1.0f - 0.5f * t * t;
  };
  auto bin_weight = [&](const int cx, const int cy, const int nx, const int ny) {
    const float dx = float(dst_w) / float(nx);
    const float dy = float(dst_h) / float(ny);
    const float x0 = float(cx) * dx;
    const float x1 = float(cx + 1) * dx;
    const float y0 = float(cy) * dy;
    const float y1 = float(cy + 1) * dy;
    double luminance = 0.0;
    for (int sy = int(floorf(y0 - 0.5f)); sy < int(ceilf(y1 + 0.5f)); sy++) {
      const float y = float(sy) + 0.5f;
      const float wy = tent_integral(y1 - y) - tent_integral(y0 - y);
      const int row = std::clamp(sy, 0, dst_h - 1) * dst_w;
      for (int sx = int(floorf(x0 - 0.5f)); sx < int(ceilf(x1 + 0.5f)); sx++) {
        const float x = float(sx) + 0.5f;
        const float wx = tent_integral(x1 - x) - tent_integral(x0 - x);
        const float4 &c = pixels[row + (sx < 0 ? dst_w - 1 : sx == dst_w ? 0 : sx)];
        const float lum = math::dot(c.xyz(), float3(0.2126f, 0.7152f, 0.0722f));
        luminance += double(wx * wy) * std::max(0.0f, lum);
      }
    }
    return luminance * sinf((float(cy) + 0.5f) * float(M_PI) / float(ny));
  };

  Vector<double> weights(count);
  double sum_w = 0.0;
  for (int cy = 0; cy < height; cy++) {
    for (int cx = 0; cx < width; cx++) {
      const double weight = bin_weight(cx, cy, width, height);
      weights[cy * width + cx] = weight;
      sum_w += weight;
    }
  }

  /* Resolve narrow solar discs without a full-resolution table. Only refine bins with
   * more than one subtable's worth of average flux, so storage cannot exceed 2x. */
  constexpr int side = PT_ENV_ALIAS_SUBDIV;
  constexpr int sub_count = side * side;
  Vector<int> bright_bins;
  if (dst_w > width || dst_h > height) {
    const double threshold = sum_w * double(sub_count) / double(count);
    for (int i = 0; i < count; i++) {
      if (weights[i] > threshold) {
        bright_bins.append(i);
      }
    }
  }

  /* Alias indices are local. Store the joint density in every leaf for both NEE and MIS. */
  auto build_table = [](MutableSpan<EnvAliasRecord> table,
                        MutableSpan<double> scaled,
                        const double sum,
                        const double parent_pdf) {
    Vector<int, sub_count> small_stk, large_stk;
    for (const int i : table.index_range()) {
      scaled[i] *= double(table.size()) / sum;
      table[i] = {1.0f, uint32_t(i), float(scaled[i] * parent_pdf), 0u};
      (scaled[i] < 1.0 ? small_stk : large_stk).append(i);
    }
    while (!small_stk.is_empty() && !large_stk.is_empty()) {
      const int l = small_stk.pop_last();
      const int g = large_stk.pop_last();
      table[l].prob = float(scaled[l]);
      table[l].alias_idx = uint32_t(g);
      scaled[g] = (scaled[g] + scaled[l]) - 1.0;
      (scaled[g] < 1.0 ? small_stk : large_stk).append(g);
    }
  };

  world_env_cdf_valid_ = sum_w > 1e-12;
  world_sun_table_ = int2(0);
  if (world_env_cdf_valid_) {
    /* A compact HDR source can dominate diffuse visibility on an otherwise smooth receiver.
     * Sample it once per pixel, independently of the ordinary sky proposal. Restrict the extra
     * ray to a source contributing at least 1/16 of the flux in a single 256x128 bin. Include
     * neighbors so the disc can straddle a bin or the longitude seam. */
    const int peak = int(std::max_element(weights.begin(), weights.end()) - weights.begin());
    const int sky_count = count + sub_count * int(bright_bins.size());
    Vector<int> sun_texels;
    Vector<double> sun_weights;
    double sun_sum = 0.0;
    if (width == max_width && height == max_height && weights[peak] * 16.0 >= sum_w) {
      const int cx = peak % width, cy = peak / width;
      const float dx = float(dst_w) / width, dy = float(dst_h) / height;
      const int x0 = int(floorf((cx - 1) * dx));
      const int x1 = int(ceilf((cx + 2) * dx));
      const int y0 = std::max(0, int(floorf((cy - 1) * dy)));
      const int y1 = std::min(dst_h, int(ceilf((cy + 2) * dy)));
      for (int y = y0; y < y1; y++) {
        for (int i = x0; i < x1; i++) {
          const int index = y * dst_w + (i + dst_w) % dst_w;
          float4 &pixel = pixels[index];
          /* Alpha in this private RGB texture carries just the selected luminance. Hardware
           * bilinear filtering then gives the exact overlap of the two proposals. */
          pixel.w = std::max(0.0f, math::dot(pixel.xyz(), float3(0.2126f, 0.7152f, 0.0722f)));
          if (pixel.w > 0.0f) {
            sun_texels.append(index);
            sun_weights.append(pixel.w);
            sun_sum += pixel.w;
          }
        }
      }
    }
    world_env_cdf_buf_.resize(sky_count + sun_texels.size());
    MutableSpan<EnvAliasRecord> records = world_env_cdf_buf_.as_span();
    build_table(records.take_front(count), weights, sum_w, 1.0 / (2.0 * M_PI * M_PI));
    int offset = count;
    for (const int bin : bright_bins) {
      const int x = (bin % width) * side;
      const int y = (bin / width) * side;
      double sub_weights[sub_count];
      double sub_sum = 0.0;
      for (int j = 0; j < sub_count; j++) {
        sub_weights[j] = bin_weight(
            x + j % side, y + j / side, width * side, height * side);
        sub_sum += sub_weights[j];
      }
      BLI_assert(sub_sum > 0.0);
      records[bin].subtable_offset = uint32_t(offset);
      build_table(
          records.slice(offset, sub_count), {sub_weights, sub_count}, sub_sum, records[bin].pdf);
      offset += sub_count;
    }
    if (!sun_texels.is_empty()) {
      world_sun_table_ = int2(sky_count, int(sun_texels.size()));
      MutableSpan<EnvAliasRecord> sun = records.drop_front(sky_count);
      build_table(sun, sun_weights, sun_sum, 1.0);
      /* The texel tent integrates to one in pixel space. The latitude Jacobian is
       * evaluated at the sampled direction, not at the center of the selected texel. */
      const float integral = float(sun_sum * (2.0 * M_PI * M_PI) / (dst_w * dst_h));
      for (const int i : sun.index_range()) {
        sun[i].subtable_offset = uint32_t(sun_texels[i]);
        sun[i].pdf = integral;
      }
    }
  }
  else {
    world_env_cdf_buf_.resize(1);
    world_env_cdf_buf_[0] = {1.0f, 0u, 0.0f, 0u};
  }
  world_env_cdf_buf_.push_update();
}

void PathTracingModule::capture_world(gpu::Texture *cubemap)
{
  /* Keep the same projection, resolution cap and binding as the HDRI path. */
  constexpr int width = 1024;
  constexpr int height = 512;
  constexpr int mip = 4;
  if (world_env_image_ != nullptr && world_env_gpu_tx_ != nullptr) {
    retired_textures_.append({world_env_gpu_tx_, 4});
    world_env_gpu_tx_ = nullptr;
  }
  world_env_image_ = nullptr;
  if (world_env_gpu_tx_ == nullptr) {
    const eGPUTextureUsage usage = eGPUTextureUsage(
        GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_HOST_READ);
    world_env_gpu_tx_ = GPU_texture_create_2d("PathTracingWorldEnv",
                                             width,
                                             height,
                                             11,
                                             gpu::TextureFormat::SFLOAT_32_32_32_32,
                                             usage,
                                             nullptr);
    if (!world_env_gpu_tx_) {
      data_buf_.world_env_params.x = 0.0f;
      world_env_cdf_valid_ = false;
      history_.last_world_capture.clear();
      invalidate_lighting_history();
      inst_.info_append_i18n("Failed to allocate path tracing world texture");
      return;
    }
    GPU_texture_mipmap_mode(world_env_gpu_tx_, true, true);
    GPU_texture_extend_mode(world_env_gpu_tx_, GPU_SAMPLER_EXTEND_MODE_REPEAT);
  }

  draw::PassSimple pass = {"PathTracing.World"};
  pass.shader_set(inst_.shaders.static_shader_get(PATHTRACING_WORLD));
  pass.bind_texture("cubemap_tx", cubemap, GPUSamplerState{GPU_SAMPLER_FILTERING_LINEAR});
  pass.bind_image("world_img", world_env_gpu_tx_);
  pass.dispatch(int3(width / 8, height / 8, 1));
  pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  inst_.manager->submit(pass);
  GPU_texture_update_mipmap_chain(world_env_gpu_tx_);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE);

  /* Mip 4 averages exactly the texels of each 64x32 bin. Read only those 32 KiB
   * when the lighting changes. Camera motion and successive samples reuse both. */
  Vector<float4> pixels((width >> mip) * (height >> mip));
  GPU_texture_read(world_env_gpu_tx_, GPU_DATA_FLOAT, mip, pixels.data());
  update_world_alias_table(pixels, width >> mip, height >> mip);
  data_buf_.world_env_params.x = 1.0f;
  request_world_capture_ = false;
  /* Motion blur recreates the instance even for a static world. Compare the 64x32
   * radiance bins already read for the alias table before discarding animation history. */
  const bool changed = !animation_slot_ || history_.last_world_capture.as_span() != pixels.as_span();
  if (changed) {
    invalidate_lighting_history();
  }
  if (animation_slot_) {
    history_.last_world_capture = std::move(pixels);
  }
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf("PTDBG world_capture=%dx%d cdf=%d changed=%d\n",
           width,
           height,
           int(world_env_cdf_valid_),
           int(changed));
  }
}

void PathTracingModule::begin_sync()
{
  geometry_upload_failed_ = false;
  sync_curve_triangles_ = 0;
  static_mesh_inputs_.clear();
  retire_gpu_resources_tick();
  const bool prev_scene_only = scene_only_;
  replay_commands_.clear();
  replay_duplis_.clear();
  incremental_replay_surfaces_.clear();
  incremental_replay_curves_.clear();
#ifdef WITH_EEVEE_PT_SER
  scene_only_ = !enabled_ &&
                (inst_.raytracing.use_hardware_shadows() ||
                 inst_.raytracing.use_hardware_raycast()) &&
                GPU_backend_get_type() == GPU_BACKEND_VULKAN && GPU_ray_query_support() &&
                !inst_.is_light_bake;
#else
  scene_only_ = false;
#endif
  if ((!enabled_ && !scene_only_) || inst_.scene == nullptr || inst_.view_layer == nullptr ||
      inst_.depsgraph == nullptr)
  {
    if (!pipeline_pending_ &&
        (last_depsgraph_update_ != 0 || !persistent_material_cache_.is_empty() ||
         !active_mat_textures_.is_empty()))
    {
      last_depsgraph_update_ = 0;
      has_moving_instance_ = false;
      persistent_material_cache_.clear();
      mat_textures_dirty_ = true;
      for (gpu::Texture *texture : active_mat_textures_) {
        if (texture != nullptr) {
          retired_textures_.append({texture, 4});
        }
      }
      active_mat_textures_.clear();
      active_mat_tex_keys_.clear();
    }
    return;
  }
  if (prev_scene_only != scene_only_) {
    last_depsgraph_update_ = 0;
    /* The same material can use a different output in PT and SCREEN shadow replay. */
    persistent_material_cache_.clear();
  }

  /* Static-scene caching: only rebuild the TLAS / upload scene buffers when the dependency
   * graph changes. Camera navigation does not touch the depsgraph, so orbiting skips the
   * entire sync. Object transforms, geometry, materials and lights all bump this counter. */
  const uint64_t deg_update = DEG_get_update_count(inst_.depsgraph);
  if (scene_only_) {
    const bool surface_compile_finished =
        surface_compile_pending_ &&
        (!inst_.is_viewport() ||
         surface_compile_generation_ != GPU_pass_global_compilation_count());
    skip_sync_ = !surface_compile_finished && (tlas_ != nullptr) &&
                 (last_depsgraph_update_ != 0) && (deg_update == last_depsgraph_update_) &&
                 !has_moving_instance_;
    if (surface_compile_finished) {
      inst_.sampling.reset();
    }
    if (skip_sync_) {
      return;
    }
    surface_compile_pending_ = false;
    surface_compile_generation_ = GPU_pass_global_compilation_count();
    last_depsgraph_update_ = deg_update;
    has_moving_instance_ = false;
    has_transparent_shadows_ = false;
    has_shadow_catcher_ = false;
    max_shadow_terminator_cutoff_ = 0.0f;
    sync_id_++;
    image_avg_cache_.defer = inst_.is_viewport() && !inst_.is_viewport_image_render;
    current_object_to_world_.clear();
    instances_.clear();
    active_meshes_.clear();
    surface_batches_.clear();
    synced_surface_material_indices_.clear();
    surface_object_map_.clear();
    has_view_dependent_surfaces_ = false;
    refresh_view_surfaces_ = false;
    surface_global_dirty_ = !has_surface_view_ || surface_compile_finished;
    surface_lighting_dirty_ = false;
    instance_meshes_.clear();
    instance_object_keys_.clear();
    instance_base_vis_masks_.clear();
    primitives_layout_dirty_ = !prim_buf_valid_;
    primitives_dirty_ = primitives_layout_dirty_;
    curve_segs_layout_dirty_ = !curve_seg_buf_valid_;
    curve_segs_dirty_ = curve_segs_layout_dirty_;
    mat_cache_hits_ = 0;
    mat_cache_misses_ = 0;
    mat_tex_list_.clear();
    mat_tex_slices_.clear();
    synced_material_cache_.clear();
    shared_material_tables_.clear();
    materials_.clear();
    MaterialRecord default_material = {};
    default_material.base_color = float4(0.8f, 0.8f, 0.8f, 1.0f);
    default_material.params = float4(0.5f, 0.0f, 0.0f, 1.5f);
    default_material.extra_params = float4(0.0f, 0.03f, 0.5f, 1.0f);
    default_material.specular_tint = float4(1.0f, 1.0f, 1.0f, 0.0f);
    default_material.coat_tint = float4(1.0f, 1.0f, 1.0f, 1.5f);
    default_material.sheen_params = float4(1.0f, 1.0f, 1.0f, 0.0f);
    default_material.sss_params = float4(1.0f, 0.2f, 0.1f, 0.0f);
    default_material.film_params = float4(0.0f, 1.33f, 0.5f, 0.0f);
    default_material.volume_params = float4(1.0f, 1.0f, 1.0f, 1e6f);
    default_material.tex_tint = float4(1.0f, 1.0f, 1.0f, 1.0f);
    default_material.tex_uv_st = float4(1.0f, 1.0f, 0.0f, 0.0f);
    default_material.flags = PT_MAT_FLAG_IS_FALLBACK | (14u << PT_MAT_NESTED_SHIFT);
    default_material.tex_indices0 = int4(-1, -1, -1, -1);
    default_material.tex_indices1 = int4(-1, -1, -1, 0);
    materials_.append(default_material);
    return;
  }
  const bool vol_mode_changed = prev_volume_mode_ != inst_.scene->eevee.pathtracing_volume_mode;
  prev_volume_mode_ = inst_.scene->eevee.pathtracing_volume_mode;
  const bool shadows = (inst_.scene->eevee.flag & SCE_EEVEE_SHADOW_ENABLED) != 0;
  const bool shadows_changed = shadows != history_.shadows_enabled;
  history_.shadows_enabled = shadows;
  if (shadows_changed) {
    lighting_reset_pending_ = true;
    sharc_reset_pending_ = true;
  }
  const int budget = inst_.scene->eevee.pathtracing_max_emissive_triangles;
  const bool budget_changed = (mesh_light_budget_ != budget);
  mesh_light_budget_ = budget;
  image_avg_cache_.current_frame = inst_.scene->r.cfra;
  const bool animated_frame_changed = has_animated_image_tex_ &&
                                      (inst_.scene->r.cfra != last_sync_frame_);
  skip_sync_ = !budget_changed && !animated_frame_changed && (tlas_ != nullptr) &&
               (last_depsgraph_update_ != 0) && (deg_update == last_depsgraph_update_) &&
               !has_moving_instance_ &&
               !vol_mode_changed && !shadows_changed;
  const bool loaded_images = images_pending();
  if (loaded_images) {
    skip_sync_ = false;
    image_avg_cache_.pending.clear();
    inst_.sampling.reset();
  }
  if (animated_frame_changed) {
    mat_textures_dirty_ = true;
  }
  /* A background compilation can finish without tagging the depsgraph. Do not retain
   * pointers to queued shaders across edits, or upload the scene on every redraw. */
  const bool surface_compile_finished =
      surface_compile_pending_ &&
      (!inst_.is_viewport() ||
       surface_compile_generation_ != GPU_pass_global_compilation_count());
  if (surface_compile_finished) {
    skip_sync_ = false;
    inst_.sampling.reset();
  }
  if (!skip_sync_) {
    surface_compile_pending_ = false;
    surface_compile_generation_ = GPU_pass_global_compilation_count();
  }

  /* denoising_range_ 推迟到 end_sync()（velocity/camera.sync() 之后）计算，避免首帧断言失败。 */

  /* Zero is the value of newly added DNA fields in files saved before the field existed.
   * It is also outside the RNA range, so treat it as the default instead of disabling
   * all indirect bounces (which makes world lighting and shadowed areas completely black).
   * These are updated every frame (even when skipping sync) so UI changes take effect; the
   * render() path pushes data_buf_ each frame. */
  const int feat_init = inst_.scene->eevee.pathtracing_feature_initialized;
  const int scene_bounces = inst_.scene->eevee.pathtracing_max_bounces;
  data_buf_.max_bounces = uint(std::clamp(scene_bounces > 0 ? scene_bounces : 8, 1, 64));
  int diff_bounces = (feat_init && inst_.scene->eevee.pathtracing_diffuse_bounces > 0) ?
                         inst_.scene->eevee.pathtracing_diffuse_bounces :
                         4;
  /* In Cycles-aligned offline renders, the DNA default diffuse_bounces=4 truncates bounces
   * 5..8 in enclosed multi-bounce rooms before cold-start SHaRC converges. Match max_bounces
   * (up to 8) while preserving any explicit non-default pathtracing_diffuse_bounces limit. */
  if (!feat_init && !inst_.is_viewport() && inst_.scene->eevee.pathtracing_cycles_alignment != 0 &&
      diff_bounces == 4 && data_buf_.max_bounces > 4u)
  {
    diff_bounces = std::min<int>(int(data_buf_.max_bounces), 8);
  }
  /* 不再强压 diff_bounces=2：命中 SHaRC 时本身会提前 break，未命中时保留后续反弹避免能量丢失变暗 */
  const int neeat_cand = (feat_init && inst_.scene->eevee.pathtracing_neeat_candidates > 0) ?
                             inst_.scene->eevee.pathtracing_neeat_candidates :
                             4;
  const int caustic_grid = (feat_init && inst_.scene->eevee.pathtracing_caustic_grid > 0) ?
                               inst_.scene->eevee.pathtracing_caustic_grid :
                               256;
  const int vol_steps = (feat_init && inst_.scene->eevee.pathtracing_volume_steps > 0) ?
                            inst_.scene->eevee.pathtracing_volume_steps :
                            2;
  const bool has_sharc_tuning = feat_init && (inst_.scene->eevee.pathtracing_sharc_scale > 0.0f);
  const float sharc_scl = has_sharc_tuning ? inst_.scene->eevee.pathtracing_sharc_scale : 1.0f;
  const float sharc_rough = has_sharc_tuning ? inst_.scene->eevee.pathtracing_sharc_roughness :
                                               0.35f;
  data_buf_.pt_tuning = uint4(uint(std::clamp(diff_bounces, 1, 32)),
                              uint(std::clamp(neeat_cand, 2, 8)),
                              uint(std::clamp(caustic_grid, 64, 512)),
                              uint(std::clamp(vol_steps, 1, 8)));
  /* 场景曝光乘子 * 手动 Pre-Exp Boost 写入 pt_tuning_f.w，让 DLSS-RR 在极暗室内也能跑在中灰甜区 */
  const float dlss_boost = (inst_.scene->eevee.pathtracing_dlss_exp_boost > 0.0f) ?
                               std::clamp(inst_.scene->eevee.pathtracing_dlss_exp_boost, 0.25f, 16.0f) :
                               1.0f;
  const float dlss_exp_scale =
      (resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_DLSS_RR) ?
          exp2f(std::clamp(inst_.scene->view_settings.exposure, -8.0f, 8.0f)) * dlss_boost :
          1.0f;
  const char *debug_view_env = std::getenv("EEVEE_PT_DEBUG_VIEW");
  debug_view_ = debug_view_env ? float(std::atoi(debug_view_env)) :
                                 float(inst_.scene->eevee.pathtracing_debug_view);
  data_buf_.pt_tuning_f = float4(
      sharc_scl, std::clamp(sharc_rough, 0.0f, 1.0f), debug_view_, dlss_exp_scale);
  data_buf_.clamp_direct = max_ff(inst_.scene->eevee.clamp_surface_direct, 0.0f);
  data_buf_.clamp_indirect = max_ff(inst_.scene->eevee.clamp_surface_indirect, 0.0f);

  if (skip_sync_) {
    const CameraData &cam = inst_.camera.data_get();
    refresh_view_surfaces_ = has_view_dependent_surfaces_ &&
                             (!has_surface_view_ ||
                              cam.viewmat != last_surface_viewmat_ ||
                              cam.winmat != last_surface_winmat_ ||
                              cam.uv_scale != last_surface_uv_scale_ ||
                              cam.uv_bias != last_surface_uv_bias_ ||
                              inst_.film.film_extent_get() != last_surface_film_extent_ ||
                              inst_.film.render_extent_original_get() != last_surface_render_extent_);
    if (refresh_view_surfaces_) {
      surface_batches_.clear();
    }
    if (surface_compile_pending_) {
      inst_.materials.queued_shaders_count++;
    }
    if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
      printf("PTDBG mesh_lights=reuse\n");
    }
    /* 视角纯旋转/平移时跳过 World 节点树与 HDRI 查询，确保 0 CPU 同步开销。 */
    return;
  }

  /* Transform-only incremental sync: when only ID_OB transforms updated (e.g. rigid object
   * animation in a 17M+ tri scene), update matching TLAS instance transforms & InstanceRecord
   * without rebuilding BLAS, triangle buffers, materials, or the Light BVH. */
  const bool non_ob_updated =
      DEG_id_type_updated(inst_.depsgraph, ID_ME) ||
      DEG_id_type_updated(inst_.depsgraph, ID_MA) ||
      DEG_id_type_updated(inst_.depsgraph, ID_LA) ||
      DEG_id_type_updated(inst_.depsgraph, ID_WO) ||
      DEG_id_type_updated(inst_.depsgraph, ID_VO) ||
      DEG_id_type_updated(inst_.depsgraph, ID_IM) ||
      DEG_id_type_updated(inst_.depsgraph, ID_NT) ||
      DEG_id_type_updated(inst_.depsgraph, ID_CU_LEGACY) ||
      DEG_id_type_updated(inst_.depsgraph, ID_CV) ||
      DEG_id_type_updated(inst_.depsgraph, ID_PA) ||
      DEG_id_type_updated(inst_.depsgraph, ID_AR) ||
      DEG_id_type_updated(inst_.depsgraph, ID_KE) ||
      DEG_id_type_updated(inst_.depsgraph, ID_GR) ||
      DEG_id_type_updated(inst_.depsgraph, ID_LT);
  blender::World *world_chk = inst_.scene->world;
  if (blender::World *wo_chk = DEG_get_evaluated(inst_.depsgraph, inst_.view_layer->world_override))
  {
    world_chk = wo_chk;
  }
  const bool world_dirty_chk = (world_chk != nullptr) && (inst_.get_recalc_flags(*world_chk) != 0);
  const bool can_try_incremental =
      !scene_only_ && !budget_changed && !animated_frame_changed && !vol_mode_changed &&
      !shadows_changed && !loaded_images && !surface_compile_finished && !non_ob_updated &&
      !world_dirty_chk && !last_sync_had_curves_ && !has_volumes_ && !has_shell_instances_ &&
      !has_view_dependent_surfaces_ && (tlas_ != nullptr) && prim_buf_valid_ &&
      (base_instance_count_ > 0) && (base_instance_count_ == int(instance_object_keys_.size())) &&
      !object_to_instance_idx_.is_empty() && (inst_.materials.queued_shaders_count == 0) &&
      (inst_.materials.queued_textures_count == 0);
  if (can_try_incremental) {
    incremental_transform_sync_ = true;
    incremental_aborted_ = false;
    synced_incremental_instances_ = 0;
    has_moving_instance_ = false;
    sync_id_++;
    return;
  }
  incremental_transform_sync_ = false;
  incremental_aborted_ = false;
  begin_full_sync_state(deg_update, loaded_images, surface_compile_finished);
}

void PathTracingModule::begin_full_sync_state(const uint64_t deg_update,
                                              const bool loaded_images,
                                              const bool surface_compile_finished)
{
  has_animated_image_tex_ = false;
  last_sync_frame_ = inst_.scene->r.cfra;

  /* Parse the World node tree once and upload its HDRI (if any) for indirect bounces.
   * The primary camera ray still sees the native background rendered by background.render();
   * this path only supplies the environment radiance for secondary rays (and the fallback
   * average color when no HDRI is present). */
  /* 支持 ViewLayer 的 World Override，与原生 eevee_world.cc 保持一致。 */
  ExtractedWorld world_info;
  blender::World *bl_world = inst_.scene->world;
  if (blender::World *world_override = DEG_get_evaluated(
          inst_.depsgraph, inst_.view_layer->world_override))
  {
    bl_world = world_override;
  }
  ExtractedVolume world_vol;
  const bool cycles_align = (inst_.scene->eevee.pathtracing_cycles_alignment != 0);
  if (bl_world != nullptr && bl_world->nodetree != nullptr) {
    const bNodeSocket *w_from_sock = nullptr;
    if (const bNode *w_node = surface_shader_node(
            *bl_world->nodetree, SH_NODE_OUTPUT_WORLD, nullptr, &w_from_sock, nullptr, true))
    {
      extract_world_node(
          w_node, world_info, image_avg_cache_, 0, cycles_align, {}, w_from_sock);
    }
    if (const bNode *wv_node = output_socket_node(
            *bl_world->nodetree, SH_NODE_OUTPUT_WORLD, "Volume", nullptr, true))
    {
      extract_full_volume_node(wv_node, world_vol, image_avg_cache_);
    }
  }
  else if (bl_world != nullptr) {
    world_info.fallback_color = float3(bl_world->horr, bl_world->horg, bl_world->horb);
  }
  if (enabled_ && inst_.is_viewport() && history_.nrd_session_started) {
    const bool had_image = !use_captured_world_ && data_buf_.world_env_params.x > 0.5f;
    const blender::Image *previous = had_image ? world_env_image_ : nullptr;
    bool changed = previous != world_info.env_image;
    if (previous && !changed) {
      /* The trace of a relative rotation is 1 + 2 cos(angle). Only a jump of at least
       * a quarter turn constitutes a cut. Keep denoiser history on smooth animation. */
      const float4x4 &a = data_buf_.world_to_env;
      const float4x4 &b = world_info.world_to_env;
      changed = math::dot(a[0], b[0]) + math::dot(a[1], b[1]) + math::dot(a[2], b[2]) <= 1.0f;
    }
    if (changed) {
      invalidate_lighting_history();
      inst_.film.discard_history();
    }
  }
  data_buf_.background = float4(world_info.fallback_color, 1.0f);
  data_buf_.world_to_env = world_info.world_to_env;
  data_buf_.world_vol_scatter_g = float4(world_vol.sigma_s, world_vol.anisotropy);
  data_buf_.world_vol_absorb_em = float4(world_vol.sigma_a, 0.0f);
  data_buf_.world_vol_emission = float4(world_vol.emission, 120.0f);

  /* A viewport can switch from SCREEN to PT without changing the world. Its previous
   * capture has already been released, so explicitly request the first PT capture. */
  const bool capture = world_info.use_capture && !inst_.use_studio_light() &&
                       (inst_.view_layer->layflag & SCE_LAY_SKY) != 0 &&
                       !inst_.world.has_volume_absorption();
  if (capture && (!use_captured_world_ || world_env_gpu_tx_ == nullptr ||
                  (bl_world && inst_.get_recalc_flags(*bl_world) != 0)))
  {
    request_world_capture_ = true;
  }
  use_captured_world_ = capture;
  if (!capture) {
    request_world_capture_ = false;
    if (!history_.last_world_capture.is_empty()) {
      history_.last_world_capture.clear();
      invalidate_lighting_history();
    }
  }
  bool has_world_env = false;
  if (world_info.env_image != nullptr) {
    if (ELEM(world_info.env_image->source, IMA_SRC_SEQUENCE, IMA_SRC_MOVIE)) {
      has_animated_image_tex_ = true;
    }
    ImageUser resolved_env_iuser = {};
    int env_framenr = 0;
    ImageUser *env_iuser_ptr = resolve_image_user(world_info.env_image,
                                                  world_info.has_env_iuser ? &world_info.env_iuser :
                                                                             nullptr,
                                                  inst_.scene->r.cfra,
                                                  resolved_env_iuser,
                                                  env_framenr);
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(world_info.env_image, env_iuser_ptr, &lock);
    if (ibuf != nullptr && ibuf->x > 0 && ibuf->y > 0) {
      const int64_t cs = ibuf->full_update_changeset_id.load();
      if (world_env_gpu_tx_ == nullptr || world_env_image_ != world_info.env_image ||
          world_env_changeset_ != cs || world_env_frame_ != env_framenr)
      {
        if (world_env_gpu_tx_ != nullptr) {
          retired_textures_.append({world_env_gpu_tx_, 4});
          world_env_gpu_tx_ = nullptr;
        }
        /* Upload HDRI (capped to max 1024x512 for fast indirect sampling). */
        const int dst_w = std::min(ibuf->x, 1024);
        const int dst_h = std::min(ibuf->y, 512);
        Vector<float4> pixels(size_t(dst_w) * size_t(dst_h));
        const float *fdata = ibuf->float_data();
        const uint8_t *bdata = ibuf->byte_data();
        const int ch = (ibuf->channels > 0) ? ibuf->channels : 4;
        /* Point decimation can skip a high-energy texel entirely. Reduce scene-linear
         * HDR data once per image change before constructing both the PDF and mip chain. */
        Vector<float> filtered;
        if (fdata && (dst_w != ibuf->x || dst_h != ibuf->y)) {
          filtered.resize(int64_t(dst_w) * dst_h * ch);
          IMB_scale_box(
              fdata, int2(ibuf->x, ibuf->y), ch, filtered.data(), int2(dst_w, dst_h), true);
          fdata = filtered.data();
        }
        const bool is_data = ibuf->colorspace_is_data();
        auto srgb_to_lin = [](float c) {
          return (c <= 0.04045f) ? (c / 12.92f) : powf((c + 0.055f) / 1.055f, 2.4f);
        };
        float3 env_avg_col(0.0f);
        float d_omega_base = (2.0f * float(M_PI) / float(dst_w)) *
                             (float(M_PI) / float(dst_h));
        for (int y = 0; y < dst_h; y++) {
          const float v = (float(y) + 0.5f) / float(dst_h);
          const float sin_t = sinf((1.0f - v) * float(M_PI));
          const float w_om = d_omega_base * sin_t;
          for (int x = 0; x < dst_w; x++) {
            float4 col(0.0f, 0.0f, 0.0f, 1.0f);
            if (fdata != nullptr) {
              const float *p = fdata + (y * dst_w + x) * ch;
              col = float4(p[0], (ch >= 2) ? p[1] : p[0], (ch >= 3) ? p[2] : p[0], 1.0f);
            }
            else if (bdata != nullptr) {
              const int sx = (x * ibuf->x) / dst_w;
              const int sy = (y * ibuf->y) / dst_h;
              const size_t sidx = size_t(sy) * size_t(ibuf->x) + size_t(sx);
              const uint8_t *p = bdata + sidx * 4u;
              float r = float(p[0]) / 255.0f;
              float g = float(p[1]) / 255.0f;
              float b = float(p[2]) / 255.0f;
              if (!is_data) {
                r = srgb_to_lin(r);
                g = srgb_to_lin(g);
                b = srgb_to_lin(b);
              }
              col = float4(r, g, b, 1.0f);
            }
            pixels[size_t(y) * size_t(dst_w) + size_t(x)] = float4(col.xyz(), 0.0f);
            env_avg_col += math::max(float3(col.x, col.y, col.z), float3(0.0f)) * w_om;
          }
        }
        env_avg_col /= (4.0f * float(M_PI));
        const float avg_luma = 0.2126f * env_avg_col.x + 0.7152f * env_avg_col.y +
                               0.0722f * env_avg_col.z;
        float3 hotspot_dir_sum(0.0f);
        float3 hotspot_flux(0.0f);
        for (int y = 0; y < dst_h; y++) {
          const float v = (float(y) + 0.5f) / float(dst_h);
          const float theta = (1.0f - v) * float(M_PI);
          const float sin_t = sinf(theta);
          const float cos_t = cosf(theta);
          const float w_om = d_omega_base * sin_t;
          for (int x = 0; x < dst_w; x++) {
            const float4 &c4 = pixels[size_t(y) * size_t(dst_w) + size_t(x)];
            const float3 c3 = math::max(float3(c4.x, c4.y, c4.z), float3(0.0f));
            const float clum = 0.2126f * c3.x + 0.7152f * c3.y + 0.0722f * c3.z;
            if (clum > avg_luma * 2.5f) {
              const float u = (float(x) + 0.5f) / float(dst_w);
              const float phi = (0.5f - u) * 2.0f * float(M_PI);
              const float3 d_env(sin_t * cosf(phi), sin_t * sinf(phi), cos_t);
              const float ex_l = (clum - avg_luma) * w_om;
              hotspot_dir_sum += d_env * ex_l;
              hotspot_flux += math::max(c3 - env_avg_col, float3(0.0f)) * w_om;
            }
          }
        }
        if (math::length_squared(hotspot_dir_sum) > 1e-10f) {
          world_caustic_local_dir_ = math::normalize(hotspot_dir_sum);
          world_caustic_local_flux_ = hotspot_flux;
        }
        else {
          world_caustic_local_dir_ = float3(0.0f, 0.0f, 1.0f);
          world_caustic_local_flux_ = float3(0.0f);
        }


        update_world_alias_table(pixels, dst_w, dst_h);
        int env_mip_len = 1;
        for (int m = std::max(dst_w, dst_h); m > 1; m >>= 1) {
          env_mip_len++;
        }
        world_env_gpu_tx_ = GPU_texture_create_2d("PathTracingWorldEnv",
                                                  dst_w,
                                                  dst_h,
                                                  env_mip_len,
                                                  gpu::TextureFormat::SFLOAT_32_32_32_32,
                                                  GPU_TEXTURE_USAGE_SHADER_READ,
                                                  nullptr);
        if (world_env_gpu_tx_ != nullptr) {
          GPU_texture_update(world_env_gpu_tx_, GPU_DATA_FLOAT, pixels.data());
          int pw = dst_w;
          int ph = dst_h;
          for (int mip = 1; mip < env_mip_len; mip++) {
            const int nw = std::max(1, pw >> 1);
            const int nh = std::max(1, ph >> 1);
            Vector<float4> mip_next(size_t(nw) * size_t(nh));
            for (int y = 0; y < nh; y++) {
              const int y0 = std::min(y * 2, ph - 1);
              const int y1 = std::min(y * 2 + 1, ph - 1);
              for (int x = 0; x < nw; x++) {
                const int x0 = std::min(x * 2, pw - 1);
                const int x1 = std::min(x * 2 + 1, pw - 1);
                const float4 c00 = pixels[size_t(y0) * size_t(pw) + size_t(x0)];
                const float4 c10 = pixels[size_t(y0) * size_t(pw) + size_t(x1)];
                const float4 c01 = pixels[size_t(y1) * size_t(pw) + size_t(x0)];
                const float4 c11 = pixels[size_t(y1) * size_t(pw) + size_t(x1)];
                mip_next[size_t(y) * size_t(nw) + size_t(x)] = (c00 + c10 + c01 + c11) * 0.25f;
              }
            }
            GPU_texture_update_mipmap(world_env_gpu_tx_, mip, GPU_DATA_FLOAT, mip_next.data());
            pixels = std::move(mip_next);
            pw = nw;
            ph = nh;
          }
          GPU_texture_mipmap_mode(world_env_gpu_tx_, true, true);
          GPU_texture_extend_mode(world_env_gpu_tx_, GPU_SAMPLER_EXTEND_MODE_REPEAT);
        }
        world_env_image_ = world_info.env_image;
        world_env_changeset_ = cs;
        world_env_frame_ = env_framenr;
      }
      has_world_env = (world_env_gpu_tx_ != nullptr);
    }
    if (ibuf != nullptr) {
      BKE_image_release_ibuf(world_info.env_image, ibuf, lock);
    }
  }
  data_buf_.world_env_params = float4(
      (has_world_env || capture) ? 1.0f : 0.0f, world_info.env_strength, 0.0f, 0.0f);
  if (has_world_env) {
    const float3 w_dir = math::normalize(
        math::transform_direction(math::transpose(world_info.world_to_env),
                                  world_caustic_local_dir_));
    const float3 w_flux = world_caustic_local_flux_ * world_info.env_strength;
    const float fl = 0.2126f * w_flux.x + 0.7152f * w_flux.y + 0.0722f * w_flux.z;
    data_buf_.world_caustic_dir = float4(w_dir, (fl > 0.02f) ? 1.0f : 0.0f);
    data_buf_.world_caustic_flux = float4(w_flux, 0.0f);
  }
  else {
    data_buf_.world_caustic_dir = float4(0.0f, 0.0f, 1.0f, 0.0f);
    data_buf_.world_caustic_flux = float4(0.0f);
  }

  last_depsgraph_update_ = deg_update;
  has_moving_instance_ = false;
  has_transparent_shadows_ = false;
  has_shadow_catcher_ = false;
  has_light_linking_ = false;
  has_gpu_froxel_volumes_ = false;
  rejected_volume_objects_.clear();
  gpu_froxel_emit_cam_only_ = false;
  gpu_froxel_emit_cam_only_count_ = 0;
  has_real_vdb_volumes_ = false;
  gpu_froxel_anisotropy_sum_ = 0.0f;
  gpu_froxel_anisotropy_count_ = 0;
  deferred_proc_volumes_.clear();
  max_shadow_terminator_cutoff_ = 0.0f;
  has_caustic_glass_ = false;
  caustic_bounds_min_ = float3(1e30f);
  caustic_bounds_max_ = float3(-1e30f);
  scene_bounds_min_ = float3(1e30f);
  scene_bounds_max_ = float3(-1e30f);
  sync_id_++;
  /* A second pass resolves any failed or evicted file synchronously, avoiding redraw loops. */
  image_avg_cache_.defer = !loaded_images && inst_.is_viewport() && !inst_.is_viewport_image_render;
  current_object_to_world_.clear();
  instances_.clear();
  active_meshes_.clear();
  surface_batches_.clear();
  synced_surface_material_indices_.clear();
  surface_object_map_.clear();
  has_view_dependent_surfaces_ = false;
  refresh_view_surfaces_ = false;
  instance_meshes_.clear();
  instance_object_keys_.clear();
  instance_base_vis_masks_.clear();
  dupli_proto_slots_.clear();
  dupli_proto_counts_.clear();
  primitives_layout_dirty_ = !prim_buf_valid_;
  primitives_dirty_ = primitives_layout_dirty_;
  curve_segs_layout_dirty_ = !curve_seg_buf_valid_;
  curve_segs_dirty_ = curve_segs_layout_dirty_;
  if (loaded_images) {
    persistent_material_cache_.clear();
    mat_textures_dirty_ = true;
    for (gpu::Texture *texture : active_mat_textures_) {
      if (texture != nullptr) {
        retired_textures_.append({texture, 4});
      }
    }
    active_mat_textures_.clear();
    active_mat_tex_keys_.clear();
  }
  const bool world_updated = (inst_.scene->world != nullptr) &&
                             (inst_.get_recalc_flags(*inst_.scene->world) != 0);
  const bool probes_updated = DEG_id_type_updated(inst_.depsgraph, ID_LP);
  surface_global_dirty_ = loaded_images || !has_surface_view_ || surface_compile_finished;
  surface_lighting_dirty_ = world_updated || probes_updated;
  mat_cache_hits_ = 0;
  mat_cache_misses_ = 0;
  mat_tex_list_.clear();
  mat_tex_slices_.clear();
  synced_material_cache_.clear();
  shared_material_tables_.clear();
  materials_.clear();
  lights_.clear();
  volumes_.clear();
  pt_volume_.reset_sync();
  cpu_vdb_grids_.clear();
  vdb_meta_records_.clear();
  vvl_lights_.clear();
  mesh_light_instances_.clear();
  emissive_lights_.clear();
  emissive_light_bounds_.clear();
  emissive_clusters_.clear();
  emissive_cluster_bounds_.clear();
  material_names_.clear();
  material_is_fallback_.clear();
  local_unshadowed_bounds_.clear();
  local_shadowed_bounds_.clear();
  sun_light_indices_.clear();
  light_bvh_nodes_.clear();
  light_bvh_indices_.clear();

  MaterialRecord default_material = {};
  default_material.base_color = float4(0.8f, 0.8f, 0.8f, 1.0f);
  default_material.params = float4(0.5f, 0.0f, 0.0f, 1.5f);
  default_material.extra_params = float4(0.0f, 0.03f, 0.5f, 1.0f);
  default_material.specular_tint = float4(1.0f, 1.0f, 1.0f, 0.0f);
  default_material.coat_tint = float4(1.0f, 1.0f, 1.0f, 1.5f);
  default_material.sheen_params = float4(1.0f, 1.0f, 1.0f, 0.0f);
  default_material.sss_params = float4(1.0f, 0.2f, 0.1f, 0.0f);
  default_material.film_params = float4(0.0f, 1.33f, 0.5f, 0.0f);
  default_material.volume_params = float4(1.0f, 1.0f, 1.0f, 1e6f);
  default_material.tex_tint = float4(1.0f, 1.0f, 1.0f, 1.0f);
  default_material.tex_uv_st = float4(1.0f, 1.0f, 0.0f, 0.0f);
  default_material.flags = PT_MAT_FLAG_IS_FALLBACK | (14u << PT_MAT_NESTED_SHIFT);
  default_material.tex_indices0 = int4(-1, -1, -1, -1);
  default_material.tex_indices1 = int4(-1, -1, -1, 0);
  materials_.append(default_material);
  if (std::getenv("EEVEE_PT_DUMP_MATERIALS") != nullptr) {
    material_names_.append("<default>");
    material_is_fallback_.append(1);
  }
}

/* Compile the distance fade used by light shaders into a signed inverse range. The two
 * orientations of Mix Shader correspond to fading out and fading in respectively. */
static const bNode *light_emission_node(const bNode &surface, float &inverse_range)
{
  if (surface.type_legacy == SH_NODE_EMISSION) {
    return &surface;
  }
  if (surface.type_legacy != SH_NODE_MIX_SHADER) {
    return nullptr;
  }
  const auto input = [](const bNode &node, const char *id) -> const bNodeLink * {
    const bNodeSocket *socket = bke::node_find_socket(node, SOCK_IN, UString(id));
    return socket && socket->link && socket->link->is_used() ? socket->link : nullptr;
  };
  const bNodeLink *first = input(surface, "Shader");
  const bNodeLink *second = input(surface, "Shader_001");
  const bNodeLink *factor = input(surface, "Fac");
  if (bool(first) == bool(second) || !factor || factor->fromnode->type_legacy != SH_NODE_MAP_RANGE) {
    return nullptr;
  }
  const bNode *emission = (first ? first : second)->fromnode;
  const bNode &map = *factor->fromnode;
  const NodeMapRange *range = static_cast<const NodeMapRange *>(map.storage);
  const bNodeLink *value = input(map, "Value");
  if (emission->type_legacy != SH_NODE_EMISSION || !range ||
      range->interpolation_type != NODE_MAP_RANGE_SMOOTHERSTEP || !value ||
      value->fromnode->type_legacy != SH_NODE_MATH || value->fromnode->custom1 != NODE_MATH_DIVIDE)
  {
    return nullptr;
  }
  const auto constant = [](const bNode &node, const char *id) -> float {
    const bNodeSocket *socket = bke::node_find_socket(node, SOCK_IN, UString(id));
    return socket && !socket->link && socket->type == SOCK_FLOAT ?
               socket->default_value_typed<bNodeSocketValueFloat>()->value : -1.0f;
  };
  const bNode &divide = *value->fromnode;
  const bNodeLink *length = input(divide, "Value");
  const float distance = constant(divide, "Value_001");
  if (!length || length->fromnode->type_legacy != SH_NODE_LIGHT_PATH ||
      !STREQ(length->fromsock->identifier, "Ray Length") || !(distance > 0.0f) ||
      constant(map, "From Min") != 0.0f || constant(map, "From Max") != 1.0f ||
      constant(map, "To Min") != 0.0f || constant(map, "To Max") != 1.0f)
  {
    return nullptr;
  }
  inverse_range = (first ? 1.0f : -1.0f) / distance;
  return emission;
}

void PathTracingModule::light_sync(draw::ObjectRef &ob_ref, const int instance_index)
{
  if (!inst_.use_scene_lights()) {
    return;
  }

  const blender::Light *light = reinterpret_cast<const blender::Light *>(ob_ref.object->data);
  if (light == nullptr) {
    return;
  }

  /* Cycles stores portal status as an ID property, not an LA_* flag. A portal guides
   * environment sampling and is not a separate emitter, regardless of its saved wattage. */
  if (light->type == LA_AREA) {
    const IDProperty *cycles = light->id.system_properties ?
                                   IDP_GetPropertyTypeFromGroup(
                                       light->id.system_properties, "cycles", IDP_GROUP) :
                                   nullptr;
    if (cycles == nullptr && light->id.properties != nullptr) {
      cycles = IDP_GetPropertyTypeFromGroup(light->id.properties, "cycles", IDP_GROUP);
    }
    const IDProperty *portal = IDP_GetPropertyFromGroup_null(cycles, "is_portal");
    if (portal && ELEM(portal->type, IDP_BOOLEAN, IDP_INT) && IDP_int_or_bool_get(portal)) {
      return;
    }
  }

  const float4x4 object_to_world = ob_ref.object_to_world(instance_index);
  const float3 position = object_to_world.location();
  const float3 forward = math::normalize(
      math::transform_direction(object_to_world, float3(0.0f, 0.0f, -1.0f)));
  const float3 area_right = math::normalize(
      math::transform_direction(object_to_world, float3(1.0f, 0.0f, 0.0f)));
  const float3 area_up = math::normalize(
      math::transform_direction(object_to_world, float3(0.0f, 1.0f, 0.0f)));
  const float scale_x = math::length(
      math::transform_direction(object_to_world, float3(1.0f, 0.0f, 0.0f)));
  const float scale_y = math::length(
      math::transform_direction(object_to_world, float3(0.0f, 1.0f, 0.0f)));
  const bool is_area = light->type == LA_AREA;
  const bool is_irregular = is_area &&
                            ELEM(light->area_shape, LA_AREA_RECT, LA_AREA_ELLIPSE);
  const float area_size_x = max_ff(light->area_size * scale_x, 0.003f);
  const float area_size_y = max_ff((is_irregular ? light->area_sizey : light->area_size) *
                                       scale_y,
                                   0.003f);
  /* A zero radius is a delta light. Do not jitter its visibility or run SIGMA. */
  const float radius = is_area ? 0.0f : max_ff(light->radius, 0.0f);
  const float sun_angle = light->type == LA_SUN ? max_ff(light->sun_angle, 0.0f) : 0.0f;
  const float tan_sun_radius = tanf(sun_angle * 0.5f);

  float3 light_color = BKE_light_color(*light);
  float light_power = BKE_light_power(*light);
  if (light->mode & LA_UNNORMALIZED) {
    light_power *= BKE_light_area(*light, object_to_world);
  }

  LightRecord record = {};
  record.shader_slot = -1;
  if (const Light *synced = inst_.lights.synced_light(ob_ref)) {
    record.shader_slot = synced->front_shader_slot();
    if (record.shader_slot != -1 && light->type != LA_SUN) {
      record.shader_inv_sqr_range = synced->local.local.influence_radius_invsqr_surface;
    }
    if (record.shader_slot != -1) {
      const uint recalc = inst_.get_recalc_flags(ob_ref);
      if (inst_.is_viewport()) {
        /* Interactive light-shader edits in the viewport do not alter CPU LightRecord fields.
         * Reset history on explicit shading/parameter/nodetree edits, but only decay SHaRC
         * during playback so animated light shaders do not wipe NRD/DLSS-RR and SHaRC. */
        constexpr uint kLightShaderEditFlags = ID_RECALC_SHADING | ID_RECALC_PARAMETERS |
                                               ID_RECALC_NTREE_OUTPUT;
        if (!inst_.is_playback && (recalc & kLightShaderEditFlags) != 0u) {
          lighting_reset_pending_ = true;
          sharc_reset_pending_ = true;
        }
        else if (history_.nrd_session_started &&
                 (recalc & (kLightShaderEditFlags | ID_RECALC_ANIMATION)) != 0u)
        {
          sharc_decay_pending_ = true;
        }
      }
      else if (history_.nrd_session_started) {
        /* Consecutive F12 animation frames recreate/re-sync Instance with ID_RECALC_ALL; never
         * hard-reset denoiser/SHaRC history from recalc flags. Decay SHaRC when light shaders
         * depend on scene time or carry animation data (keyframes/drivers). */
        const bool has_animated_light_shader = inst_.lights.has_time_dependent_light_shaders() ||
                                               (light->nodetree != nullptr &&
                                                light->nodetree->adt != nullptr);
        if (has_animated_light_shader) {
          sharc_decay_pending_ = true;
        }
      }
    }
  }
  /* New lights always use nodes. The deprecated DNA use_nodes flag is set on file write. */
  if (record.shader_slot == -1 && light->nodetree != nullptr) {
    if (const bNode *surface = surface_shader_node(*light->nodetree, SH_NODE_OUTPUT_LIGHT)) {
      if (const bNode *lnode = light_emission_node(*surface, record.fade_inverse_range)) {
        const float4 em_col = eval_color_socket(
            *lnode, "Color", float4(1.0f, 1.0f, 1.0f, 1.0f), image_avg_cache_);
        light_color *= float3(em_col.x, em_col.y, em_col.z);
        /* Preserve the output socket through reroutes. The Light Falloff strength is
         * independent of distance and belongs in both the light tree and radiance. */
        const bNodeSocket *strength = find_input_socket_typed(*lnode, "Strength", SOCK_FLOAT);
        const bNodeLink *link = strength ? strength->link : nullptr;
        for (int i = 0; i < 16 && link && link->is_used() && link->fromnode != nullptr &&
                        link->fromnode->type_legacy == NODE_REROUTE;
             i++)
        {
          link = link->fromnode->inputs.is_empty() ? nullptr : link->fromnode->inputs.first()->link;
        }
        if (link && link->is_used() && link->fromnode != nullptr && link->fromsock != nullptr &&
            link->fromnode->type_legacy == SH_NODE_LIGHT_FALLOFF)
        {
          const char *output = link->fromsock->identifier;
          if (STREQ(output, "Quadratic") || STREQ(output, "Linear") || STREQ(output, "Constant")) {
            lnode = link->fromnode;
            if (!lnode->is_muted() && light->type != LA_SUN) {
              record.falloff_exponent = STREQ(output, "Constant") ? 2u :
                                        STREQ(output, "Linear")   ? 1u : 0u;
              record.falloff_smooth = std::max(
                  0.0f, eval_float_socket(*lnode, "Smooth", 0.0f, image_avg_cache_));
            }
          }
        }
        light_power *= eval_float_socket(*lnode, "Strength", 1.0f, image_avg_cache_);
      }
    }
  }

  /* 面光源 Spread < 180° 时按 Blender 规范收束光束并保持通量守恒。 */
  float area_tan_spread = -1.0f;
  float area_spread_norm = 1.0f;
  if (is_area && light->area_spread < float(M_PI) - 1e-3f) {
    const float half_s = std::clamp(light->area_spread * 0.5f,
                                    1e-3f,
                                    float(M_PI) * 0.5f - 1e-3f);
    /* Normalized flux is 1 - a/tan(a). Evaluate in double precision to avoid
     * cancellation at narrow angles without a 64-step integration loop. */
    const double a = double(half_s);
    const double tan_a = std::tan(a);
    area_tan_spread = float(tan_a);
    const double denom = tan_a - a;
    area_spread_norm = float(denom > 1e-12 ? (tan_a / denom) : (3.0 / (a * a)));
  }

  float custom_att_inv_sqr = 0.0f;
  if (light->type != LA_SUN && (light->mode & LA_CUSTOM_ATTENUATION) != 0) {
    custom_att_inv_sqr = (light->att_dist > 1e-6f) ?
                             (1.0f / (light->att_dist * light->att_dist)) :
                             1.0e12f;
  }

  const bool diffuse_vis = (ob_ref.object->visibility_flag & OB_HIDE_DIFFUSE) == 0;
  const bool glossy_vis = (ob_ref.object->visibility_flag & OB_HIDE_GLOSSY) == 0;
  const bool transmission_vis = (ob_ref.object->visibility_flag & OB_HIDE_TRANSMISSION) == 0;
  const bool volume_vis = (ob_ref.object->visibility_flag & OB_HIDE_VOLUME_SCATTER) == 0;

  record.position_type = float4(position, float(light->type));
  record.direction_power = float4(forward, light_power);
  record.color_radius = float4(light_color, radius);
  record.spot_flags = float4(is_area ? area_spread_norm : light->spotsize,
                             is_area ? area_tan_spread : light->spotblend,
                             light->type == LA_SUN ? tan_sun_radius : area_size_x,
                             area_size_y);
  record.area_right = float4(area_right, float(light->area_shape));
  record.area_up = float4(area_up, custom_att_inv_sqr);
  record.influence_shadow = float4(light->diff_fac * float(diffuse_vis),
                                   light->spec_fac * float(glossy_vis),
                                   (light->mode & LA_SHADOW) ? 1.0f : 0.0f,
                                   light->transmission_fac * float(transmission_vis));
  record.volume_factor = std::max(light->volume_fac, 0.0f) * float(volume_vis);
  const bool surface_enabled = (record.influence_shadow.x > 0.0f || record.influence_shadow.y > 0.0f);
  const bool casts_shadow = (record.influence_shadow.z > 0.5f) && history_.shadows_enabled;
  record.light_flags =
      ((record.influence_shadow.x > 0.0f) ? PT_LIGHT_FLAG_SURFACE_DIFFUSE : 0u) |
      ((record.influence_shadow.y > 0.0f) ? PT_LIGHT_FLAG_SURFACE_SPECULAR : 0u) |
      ((record.volume_factor > 0.0f) ? PT_LIGHT_FLAG_VOLUME : 0u) |
      (casts_shadow ? PT_LIGHT_FLAG_CASTS_SHADOW : 0u) |
      ((record.shader_slot >= 0) ? PT_LIGHT_FLAG_POINT_DEPENDENT : 0u) |
      ((record.shader_slot < -1) ? PT_LIGHT_FLAG_UNIFORM_NODE : 0u) |
      ((custom_att_inv_sqr > 0.0f) ? PT_LIGHT_FLAG_HAS_CUTOFF : 0u) |
      (is_area ? PT_LIGHT_FLAG_AREA : 0u);
  /* Zero-initialized emission and volume lights affect all blocker sets. */
  const uint64_t excluded = ~ob_ref.get_shadow_set_membership();
  record.excluded_shadow_sets = uint2(uint(excluded), uint(excluded >> 32));
  const uint64_t excluded_ll = ~ob_ref.get_light_set_membership();
  record.excluded_light_sets = uint2(uint(excluded_ll), uint(excluded_ll >> 32));
  if (excluded_ll != 0u || excluded != 0u) {
    has_light_linking_ = true;
  }
  lights_.append(record);

  const uint lidx = uint(lights_.size() - 1);
  if (light->type == LA_SUN) {
    sun_light_indices_.append(lidx);
  }
  else if (surface_enabled) {
    const float luma = 0.2126f * light_color.x + 0.7152f * light_color.y + 0.0722f * light_color.z;
    const float raw_flux = luma * light_power;
    if (record.shader_slot == -1 && raw_flux <= 1e-8f) {
      return;
    }
    const float flux = (record.shader_slot != -1) ? std::max(raw_flux, 1.0f) : raw_flux;
    float3 bmin = position - float3(radius);
    float3 bmax = position + float3(radius);
    float3 axis = float3(0.0f, 0.0f, 1.0f);
    float theta_o = float(M_PI);
    float theta_e = float(M_PI);
    if (is_area) {
      const float3 ex = area_right * (0.5f * area_size_x);
      const float3 ey = area_up * (0.5f * area_size_y);
      const float3 c0 = position - ex - ey;
      const float3 c1 = position + ex - ey;
      const float3 c2 = position - ex + ey;
      const float3 c3 = position + ex + ey;
      bmin = math::min(math::min(c0, c1), math::min(c2, c3));
      bmax = math::max(math::max(c0, c1), math::max(c2, c3));
      axis = forward;
      theta_o = 0.0f;
      theta_e = (area_tan_spread > 0.0f) ?
                    std::clamp(light->area_spread * 0.5f, 1e-3f, float(M_PI_2)) :
                    float(M_PI_2);
    }
    else if (light->type == LA_SPOT) {
      axis = forward;
      theta_o = 0.0f;
      theta_e = std::clamp(light->spotsize * 0.5f, 1e-3f, float(M_PI));
    }
    const LocalLightBounds b{bmin, bmax, position, axis, theta_o, theta_e, flux, lidx};
    if (casts_shadow) {
      local_shadowed_bounds_.append(b);
    }
    else {
      local_unshadowed_bounds_.append(b);
    }
  }
}

static uint ray_visibility_mask(const Object &object, const bool transparent)
{
  const int hidden = object.visibility_flag;
  /* Bit 0: opaque shadow, Bit 1: transparent shadow, Bit 2: PT_RAY_CAMERA.
   * Respect OB_HIDE_CAMERA and BASE_INDIRECT_ONLY so hidden/indirect-only casters
   * are hardware-culled on camera rays without affecting shadows or GI. */
  const bool hide_camera = ((hidden & OB_HIDE_CAMERA) != 0) ||
                           ((object.base_flag & BASE_INDIRECT_ONLY) != 0);
  uint mask = hide_camera ? 0u : PT_RAY_CAMERA;
  if (!(hidden & OB_HIDE_SHADOW)) {
    mask |= transparent ? 0x02u : 0x01u;
    if (hidden & OB_SHADOW_CATCHER) {
      mask |= PT_RAY_MATTE_SHADOW;
    }
  }
  mask |= (hidden & OB_HIDE_DIFFUSE) ? 0u : PT_RAY_DIFFUSE;
  mask |= (hidden & OB_HIDE_GLOSSY) ? 0u : PT_RAY_GLOSSY;
  mask |= (hidden & OB_HIDE_TRANSMISSION) ? 0u : PT_RAY_TRANSMISSION;
  return mask;
}

void PathTracingModule::defer_sync(const draw::ObjectRef &ref, ReplayKind kind, int index)
{
  if (ref.is_dupli()) {
    const int dupli = replay_duplis_.size();
    replay_duplis_.append(ReplayKey(ref));
    replay_commands_.append({nullptr, dupli, kind, index});
  }
  else {
    replay_commands_.append({ref.object, -1, kind, index});
  }
}

void PathTracingModule::replay_sync()
{
  BLI_assert((enabled_ || scene_only_) && !incremental_transform_sync_ && !skip_sync_);
  auto replay = [&](draw::ObjectRef &ref, const ReplayCommand &command) {
    switch (command.kind) {
      case ReplayKind::Object:
        object_sync(ref);
        break;
      case ReplayKind::Surface: {
        const IncrementalReplaySurface &s = incremental_replay_surfaces_[command.index];
        sync_surface(ObjectHandle(ref, s.res_handle, s.recalc), s.slot, s.batch, s.material);
        break;
      }
      case ReplayKind::Curves: {
        const IncrementalReplayCurves &c = incremental_replay_curves_[command.index];
        if (c.has_hair_particle) {
          HairParticleInfo info{*c.md, *c.psys, c.recalc_flags, c.sub_key};
          curves_sync(draw::ObjectRef(ref, c.sub_key), &info);
        }
        else {
          curves_sync(ref, nullptr);
        }
        break;
      }
    }
  };
  if (replay_duplis_.is_empty()) {
    for (const ReplayCommand &command : replay_commands_) {
      draw::ObjectRef ref(command.object);
      replay(ref, command);
    }
    return;
  }

  /* Revisit only on a failed refit or a late hardware raycast request. Match the groups
   * accepted by EEVEE in the first traversal, preserving slot and particle order within
   * each group. Never rely on traversal order for resource handle assignment. */
  Map<ReplayKey, Vector<int, 1>> commands;
  for (const int i : replay_commands_.index_range()) {
    const ReplayCommand &command = replay_commands_[i];
    const ReplayKey key = command.object ? ReplayKey(draw::ObjectRef(command.object)) :
                                           replay_duplis_[command.dupli];
    commands.lookup_or_add_default(key).append(i);
  }
  DRW_foreach_visible_object([&](draw::ObjectRef &ref) {
    const ReplayKey key(ref);
    if (const auto *indices = commands.lookup_ptr(key)) {
      for (const int i : *indices) {
        replay(ref, replay_commands_[i]);
      }
      commands.remove(key);
    }
  });
  if (!commands.is_empty()) {
    inst_.info_append_i18n("Path tracing instance groups changed during sync");
    last_depsgraph_update_ = 0;
    invalidate_all_temporal_history();
  }
}

void PathTracingModule::object_sync(draw::ObjectRef &ob_ref)
{
  sync_mesh_instance_ = -1;
  if (geometry_upload_failed_) {
    return;
  }
  if (!enabled_ && !scene_only_) {
    if (ob_ref.object != nullptr && ob_ref.object->type == OB_MESH && !inst_.is_light_bake) {
      defer_sync(ob_ref, ReplayKind::Object);
    }
    return;
  }
  if (skip_sync_) {
    return;
  }
  if (incremental_transform_sync_) {
    defer_sync(ob_ref, ReplayKind::Object);
    if (incremental_aborted_ || ob_ref.object == nullptr) {
      return;
    }
    if (ob_ref.object->type == OB_LAMP) {
      if (inst_.get_recalc_flags(ob_ref) != 0u) {
        incremental_aborted_ = true;
      }
      return;
    }
    if (ob_ref.object->type == OB_VOLUME) {
      incremental_aborted_ = true;
      return;
    }
    if (ob_ref.object->type != OB_MESH) {
      return;
    }
    const uint recalc = inst_.get_recalc_flags(ob_ref);
    if ((recalc & ~(ID_RECALC_TRANSFORM | ID_RECALC_SELECT)) != 0u) {
      incremental_aborted_ = true;
      return;
    }
    const int inst_count = ob_ref.instances_count();
    for (int i = 0; i < inst_count; i++) {
      const draw::ObjectKey hkey(ob_ref, i);
      const int *idx_ptr = object_to_instance_idx_.lookup_ptr(hkey);
      if (idx_ptr == nullptr) {
        incremental_aborted_ = true;
        return;
      }
      const int idx = *idx_ptr;
      if (idx < 0 || idx >= base_instance_count_) {
        incremental_aborted_ = true;
        return;
      }
      synced_incremental_instances_++;
      const float4x4 o2w = ob_ref.object_to_world(i);
      InstanceRecord &ir = instance_buf_[idx];
      if (o2w != ir.object_to_world) {
        if (ir.emissive_end > 0u) {
          incremental_aborted_ = true;
          return;
        }
        ir.prev_object_to_world = ir.object_to_world;
        ir.object_to_world = o2w;
        current_object_to_world_.add_overwrite(hkey, o2w);
        tlas_->update_instance({idx}, o2w, uint8_t(ir.visibility_mask & 0xFFu));
        has_moving_instance_ = true;
      }
      else if (ir.prev_object_to_world != ir.object_to_world) {
        ir.prev_object_to_world = ir.object_to_world;
      }
    }
    return;
  }
  if (scene_only_ && ob_ref.object->type != OB_MESH) {
    return;
  }

  if (ob_ref.object->type == OB_LAMP) {
    for (int i = 0; i < ob_ref.instances_count(); i++) {
      light_sync(ob_ref, i);
    }
    return;
  }

  if (ob_ref.object->type == OB_VOLUME) {
    const blender::Material *vmat = inst_.materials.material_override ?
                                        inst_.materials.material_override :
                                        BKE_object_material_get_eval(ob_ref.object, 1);
    const std::optional<Bounds<float3>> vbounds = BKE_object_boundbox_get(ob_ref.object);
    ExtractedVolume ev;
    bool has_mat = false;
    if (vmat && vmat->nodetree) {
      if (const bNode *vn = output_socket_node(
              *vmat->nodetree, SH_NODE_OUTPUT_MATERIAL, "Volume", nullptr, true))
      {
        extract_full_volume_node(vn, ev, image_avg_cache_);
        has_mat = ev.valid;
      }
    }
    const bool use_sparse_vdb =
        (inst_.scene->eevee.pathtracing_volume_mode == PATHTRACING_EEVEE_VOLUME_SPARSE_LPV);
    if (use_sparse_vdb) {
      VolumeShaderMeta smeta;
      if (has_mat) {
        smeta.scatter_rgb = ev.sigma_s;
        smeta.absorb_rgb = ev.sigma_a;
        smeta.emission_rgb = ev.emission;
        smeta.blackbody_intensity = ev.blackbody_intensity;
        smeta.blackbody_tint = ev.blackbody_tint;
        smeta.temperature_kelvin = ev.temperature_kelvin;
        smeta.anisotropy = ev.anisotropy;
      }
      else {
        /* 刚导入 .vdb 还没赋材质时给出物理默认值，开箱即可直接渲染烟与黑体火 */
        smeta.scatter_rgb = float3(0.85f);
        smeta.absorb_rgb = float3(0.15f);
        smeta.blackbody_intensity = 1.0f;
      }
      bool vdb_ok = false;
      for (int i = 0; i < ob_ref.instances_count(); i++) {
        const float4x4 o2w = ob_ref.object_to_world(i);
        const draw::ObjectKey hkey(ob_ref, i);
        const float4x4 *prev_tf = history_.prev_object_to_world.lookup_ptr(hkey);
        const float4x4 prev_o2w = prev_tf ? *prev_tf : o2w;
        if (prev_o2w != o2w) {
          has_moving_instance_ = true;
        }
        current_object_to_world_.add_overwrite(hkey, o2w);
        RawVoxelGridCPU cpu_g;
        VolumeGridRecord grecord;
        const float scene_fps_vol = float(inst_.scene->r.frs_sec) /
                                    std::max(1.0f, float(inst_.scene->r.frs_sec_base));
        if (pt_volume_.extract_blender_volume_grids(
                ob_ref.object, inst_.depsgraph, o2w, prev_o2w, smeta, cpu_g, grecord, scene_fps_vol))
        {
          const LightLinking *ll = ob_ref.light_linking();
          const uint world_off = (ll != nullptr && ll->runtime.world_environment_disabled != 0) ?
                                     1u :
                                     0u;
          const uint recv_ls = uint(ob_ref.get_receiver_light_set()) & 0xFFu;
          grecord.link_pad.x = recv_ls;
          grecord.link_pad.y = world_off;
          if (recv_ls != 0u || world_off != 0u) {
            has_light_linking_ = true;
          }
          cpu_vdb_grids_.append(std::move(cpu_g));
          vdb_meta_records_.append(grecord);
          vdb_ok = true;
        }
      }
      if (vdb_ok) {
        has_real_vdb_volumes_ = true;
        return;
      }
    }
    if (has_mat && vbounds.has_value()) {
      if (!std::isfinite(vbounds->min.x) || !std::isfinite(vbounds->min.y) ||
          !std::isfinite(vbounds->min.z) || !std::isfinite(vbounds->max.x) ||
          !std::isfinite(vbounds->max.y) || !std::isfinite(vbounds->max.z) ||
          math::reduce_max(vbounds->max - vbounds->min) <= 1e-6f)
      {
        return;
      }
      const LightLinking *ll = ob_ref.light_linking();
      const uint world_off = (ll != nullptr && ll->runtime.world_environment_disabled != 0) ?
                                 1u :
                                 0u;
      const uint recv_ls = uint(ob_ref.get_receiver_light_set()) & 0xFFu;
      if (recv_ls != 0u || world_off != 0u) {
        has_light_linking_ = true;
      }
      for (int i = 0; i < ob_ref.instances_count(); i++) {
        bool invertible = false;
        const float4x4 inv_o2w = math::invert(ob_ref.object_to_world(i), invertible);
        if (!invertible) {
          continue;
        }
        VolumeRecord vr = {};
        vr.world_to_local = inv_o2w;
        vr.local_min = float4(vbounds->min, ev.anisotropy);
        vr.local_max = float4(vbounds->max, 1.0f);
        vr.sigma_s = float4(ev.sigma_s, 0.0f);
        vr.sigma_a = float4(ev.sigma_a, 0.0f);
        vr.emission = float4(ev.emission, 0.0f);
        const uint vol_hide_cam = (ev.hide_camera || (ob_ref.object->visibility_flag & OB_HIDE_CAMERA) ||
                                   (ob_ref.object->base_flag & BASE_INDIRECT_ONLY)) ?
                                      PT_VOL_FLAG_HIDE_CAMERA :
                                      0u;
        vr.link_pad = uint4(recv_ls, world_off, vol_hide_cam, 0u);
        volumes_.append(vr);
      }
    }
    return;
  }

  if (ob_ref.object->type != OB_MESH) {
    return;
  }

  Object *ob = ob_ref.object;
  Mesh *mesh = BKE_object_get_evaluated_mesh(ob);
  if (mesh == nullptr) {
    return;
  }
  if (mesh->runtime && mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_BMESH) {
    BKE_mesh_wrapper_ensure_mdata(mesh);
  }

  /* 若 Mesh 仅连接了 Volume 输出且未连接 Surface 输出，则作为局域体积盒加入 volume_buf_，
   * 绝不加入不透明 TLAS 遮挡光线。 */
  {
    const blender::Material *mat0 = inst_.materials.material_override ?
                                        inst_.materials.material_override :
                                        BKE_object_material_get_eval(ob, 1);
    if (mat0 != nullptr && mat0->nodetree != nullptr) {
      const bNode *sn = surface_shader_node(
          *mat0->nodetree, SH_NODE_OUTPUT_MATERIAL, nullptr, nullptr, nullptr, true);
      const bNode *vn = output_socket_node(
          *mat0->nodetree, SH_NODE_OUTPUT_MATERIAL, "Volume", nullptr, true);
      if (sn == nullptr && vn != nullptr) {
        ExtractedVolume ev;
        extract_full_volume_node(vn, ev, image_avg_cache_);
        if (ev.valid) {
          const Span<float3> pos = mesh->vert_positions();
          if (!pos.is_empty()) {
            /* Validate before selecting a representation. A failed grid extraction also
             * requests a homogeneous box for valid meshes, which must never inherit bad bounds. */
            constexpr float kMaxMeshVolumeCoord = 1.0e7f;
            float3 lmin(1e30f), lmax(-1e30f);
            for (const float3 &p : pos) {
              if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
                std::fprintf(
                    stderr,
                    "EEVEE PT Volume: mesh volume vertex non-finite or excessive; skipped.\n");
                rejected_volume_objects_.add(ob);
                return;
              }
              lmin = math::min(lmin, p);
              lmax = math::max(lmax, p);
            }
            if (math::reduce_max(math::max(math::abs(lmin), math::abs(lmax))) >
                kMaxMeshVolumeCoord)
            {
              std::fprintf(
                  stderr, "EEVEE PT Volume: mesh volume bounds non-finite or excessive; skipped.\n");
              rejected_volume_objects_.add(ob);
              return;
            }
            if (math::reduce_max(lmax - lmin) <= 1e-6f) {
              rejected_volume_objects_.add(ob);
              return;
            }
            const bool pt_vol_enabled =
                inst_.use_volumes &&
                ((path_tracing_features(inst_.scene->eevee) & PATHTRACING_EEVEE_FEATURE_VOLUME) !=
                 0);
            if (pt_vol_enabled && PTVolumeSubsystem::has_procedural_field(vn) &&
                (std::getenv("EEVEE_PT_FORCE_CPU_PROC_VOLUME") == nullptr))
            {
              /* Defer procedural mesh volume classification until end_sync() so object sync
               * order relative to real VDB volumes can never drop procedural fog. */
              DeferredProcVolume entry;
              entry.ob = ob;
              entry.mesh = mesh;
              entry.vn = vn;
              entry.lmin = lmin;
              entry.lmax = lmax;
              entry.anisotropy = ev.anisotropy;
              entry.sigma_s = ev.sigma_s;
              entry.sigma_a = ev.sigma_a;
              entry.emission = ev.emission;
              entry.blackbody_intensity = ev.blackbody_intensity;
              entry.blackbody_tint = ev.blackbody_tint;
              entry.temperature_kelvin = ev.temperature_kelvin;
              entry.hide_camera = ev.hide_camera ||
                                  (ob->visibility_flag & OB_HIDE_CAMERA) ||
                                  (ob->base_flag & BASE_INDIRECT_ONLY);
              entry.emit_cam_only = PTVolumeSubsystem::uses_camera_ray_emission(vn);
              entry.mesh_geo_dirty = (inst_.get_recalc_flags(ob_ref) & ID_RECALC_GEOMETRY) != 0;
              const LightLinking *ll = ob_ref.light_linking();
              entry.world_off = (ll != nullptr && ll->runtime.world_environment_disabled != 0) ?
                                    1u :
                                    0u;
              entry.recv_ls = uint(ob_ref.get_receiver_light_set()) & 0xFFu;
              if (entry.recv_ls != 0u || entry.world_off != 0u) {
                has_light_linking_ = true;
              }
              for (int i = 0; i < ob_ref.instances_count(); i++) {
                const float4x4 o2w = ob_ref.object_to_world(i);
                const draw::ObjectKey hkey(ob_ref, i);
                const float4x4 *prev_tf = history_.prev_object_to_world.lookup_ptr(hkey);
                if (prev_tf && *prev_tf != o2w) {
                  has_moving_instance_ = true;
                }
                current_object_to_world_.add_overwrite(hkey, o2w);
                entry.instances.append({hkey, o2w});
              }
              deferred_proc_volumes_.append(std::move(entry));
              return;
            }
            const bool use_sparse_vdb =
                (inst_.scene->eevee.pathtracing_volume_mode == PATHTRACING_EEVEE_VOLUME_SPARSE_LPV);
            if (use_sparse_vdb) {
              VolumeShaderMeta smeta;
              const bool is_principled = STREQ(vn->idname, "ShaderNodeVolumePrincipled");
              /* 当 Density 连了程序化节点时不再乘 CPU 占位均值 0.5，避免整体密度被减半 */
              const bNodeSocket *ds = find_input_socket_typed(*vn, "Density", SOCK_FLOAT);
              const bool dens_linked = (ds && ds->link != nullptr);
              const bNodeSocket *es = is_principled ?
                                          find_input_socket_typed(
                                              *vn, "Emission Strength", SOCK_FLOAT) :
                                          nullptr;
              const bool em_linked = (es && es->link != nullptr);
              if (dens_linked && is_principled) {
                const float4 col = eval_color_socket(
                    *vn, "Color", float4(0.5f, 0.5f, 0.5f, 1.0f), image_avg_cache_);
                const float3 c3 = math::clamp(
                    float3(col.x, col.y, col.z), float3(0.0f), float3(1.0f));
                const float4 abs_col = eval_color_socket(
                    *vn, "Absorption Color", float4(0.0f, 0.0f, 0.0f, 1.0f), image_avg_cache_);
                const float3 abs_sqrt = float3(sqrtf(std::clamp(abs_col.x, 0.0f, 1.0f)),
                                               sqrtf(std::clamp(abs_col.y, 0.0f, 1.0f)),
                                               sqrtf(std::clamp(abs_col.z, 0.0f, 1.0f)));
                smeta.scatter_rgb = c3;
                smeta.absorb_rgb = (float3(1.0f) - c3) * (float3(1.0f) - abs_sqrt);
              }
              else if (dens_linked && STREQ(vn->idname, "ShaderNodeVolumeScatter")) {
                const float4 col = eval_color_socket(
                    *vn, "Color", float4(0.8f, 0.8f, 0.8f, 1.0f), image_avg_cache_);
                smeta.scatter_rgb = math::max(float3(col.x, col.y, col.z), float3(0.0f));
                smeta.absorb_rgb = float3(0.0f);
              }
              else if (dens_linked && STREQ(vn->idname, "ShaderNodeVolumeAbsorption")) {
                const float4 col = eval_color_socket(
                    *vn, "Color", float4(0.8f, 0.8f, 0.8f, 1.0f), image_avg_cache_);
                smeta.scatter_rgb = float3(0.0f);
                smeta.absorb_rgb = math::max(
                    float3(1.0f) - float3(col.x, col.y, col.z), float3(0.0f));
              }
              else {
                smeta.scatter_rgb = ev.sigma_s;
                smeta.absorb_rgb = ev.sigma_a;
              }
              if (em_linked && is_principled) {
                const float4 em_col = eval_color_socket(
                    *vn, "Emission Color", float4(1.0f), image_avg_cache_);
                smeta.emission_rgb = math::max(
                    float3(em_col.x, em_col.y, em_col.z), float3(0.0f));
              }
              else if (STREQ(vn->idname, "ShaderNodeAddShader") ||
                       STREQ(vn->idname, "ShaderNodeMixShader"))
              {
                float3 col_acc(0.0f);
                int col_cnt = 0;
                bool any_em_lnk = false;
                if (eval_volume_emission_color_sum(
                        vn, image_avg_cache_, col_acc, col_cnt, any_em_lnk) &&
                    any_em_lnk && col_cnt > 0)
                {
                  smeta.emission_rgb = col_acc / float(col_cnt);
                }
                else {
                  smeta.emission_rgb = ev.emission;
                }
              }
              else {
                smeta.emission_rgb = ev.emission;
              }
              smeta.blackbody_intensity = ev.blackbody_intensity;
              smeta.blackbody_tint = ev.blackbody_tint;
              smeta.temperature_kelvin = ev.temperature_kelvin;
              smeta.anisotropy = ev.anisotropy;
              const bool mesh_geo_dirty = (inst_.get_recalc_flags(ob_ref) & ID_RECALC_GEOMETRY) != 0;
              bool proc_ok = false;
              for (int i = 0; i < ob_ref.instances_count(); i++) {
                const float4x4 o2w = ob_ref.object_to_world(i);
                const draw::ObjectKey hkey(ob_ref, i);
                const float4x4 *prev_tf = history_.prev_object_to_world.lookup_ptr(hkey);
                const float4x4 prev_o2w = prev_tf ? *prev_tf : o2w;
                if (prev_o2w != o2w) {
                  has_moving_instance_ = true;
                }
                current_object_to_world_.add_overwrite(hkey, o2w);
                RawVoxelGridCPU cpu_g;
                VolumeGridRecord grecord;
                if (pt_volume_.extract_mesh_volume_grid(ob,
                                                        mesh_geo_dirty && (i == 0),
                                                        pos,
                                                        mesh->corner_verts(),
                                                        mesh->corner_tris(),
                                                        vn,
                                                        lmin,
                                                        lmax,
                                                        o2w,
                                                        prev_o2w,
                                                        smeta,
                                                        cpu_g,
                                                        grecord))
                {
                  const LightLinking *ll = ob_ref.light_linking();
                  const uint world_off =
                      (ll != nullptr && ll->runtime.world_environment_disabled != 0) ? 1u : 0u;
                  const uint recv_ls = uint(ob_ref.get_receiver_light_set()) & 0xFFu;
                  grecord.link_pad.x = recv_ls;
                  grecord.link_pad.y = world_off;
                  if (ev.hide_camera || (ob->visibility_flag & OB_HIDE_CAMERA) ||
                      (ob->base_flag & BASE_INDIRECT_ONLY))
                  {
                    grecord.link_pad.z |= PT_VDB_FLAG_HIDE_CAMERA;
                  }
                  if (recv_ls != 0u || world_off != 0u) {
                    has_light_linking_ = true;
                  }
                  cpu_vdb_grids_.append(std::move(cpu_g));
                  vdb_meta_records_.append(grecord);
                  proc_ok = true;
                }
              }
              if (proc_ok) {
                return;
              }
            }
            const LightLinking *ll = ob_ref.light_linking();
            const uint world_off =
                (ll != nullptr && ll->runtime.world_environment_disabled != 0) ? 1u : 0u;
            const uint recv_ls = uint(ob_ref.get_receiver_light_set()) & 0xFFu;
            if (recv_ls != 0u || world_off != 0u) {
              has_light_linking_ = true;
            }
            for (int i = 0; i < ob_ref.instances_count(); i++) {
              VolumeRecord vr = {};
              vr.world_to_local = math::invert(ob_ref.object_to_world(i));
              vr.local_min = float4(lmin, ev.anisotropy);
              vr.local_max = float4(lmax, 1.0f);
              vr.sigma_s = float4(ev.sigma_s, 0.0f);
              vr.sigma_a = float4(ev.sigma_a, 0.0f);
              vr.emission = float4(ev.emission, 0.0f);
              const uint vol_hide_cam = (ev.hide_camera || (ob->visibility_flag & OB_HIDE_CAMERA) ||
                                         (ob->base_flag & BASE_INDIRECT_ONLY)) ?
                                            PT_VOL_FLAG_HIDE_CAMERA :
                                            0u;
              vr.link_pad = uint4(recv_ls, world_off, vol_hide_cam, 0u);
              volumes_.append(vr);
            }
          }
        }
        return;
      }
    }
  }

  const bool debug_mesh = std::getenv("EEVEE_PT_DEBUG_RESET") != nullptr;
  const double mesh_start = debug_mesh ? BLI_time_now_seconds() : 0.0;
  const Span<int3> corner_tris = mesh->corner_tris();
  const int triangle_count = corner_tris.size();
  if (triangle_count <= 0) {
    return;
  }

  const Span<float3> positions = mesh->vert_positions();

  /* The draw manager's BLAS is built from the face-sorted final IBO, while the primitive
   * table below follows `corner_tris()`. Build a dedicated triangle BLAS in the same
   * order so `primitive_index` from the ray query indexes the matching normal/material.
   * Keyed by stable GeometryKey: static shared meshes reuse one BLAS, while modified or
   * shape-keyed objects keep a stable object-level key so eval Mesh* churn hits BLAS refit
   * and dirty-mesh sub-range uploads instead of rebuilding the entire TLAS/SSBO. */
  const Object *orig_ob = ob->id.orig_id ? reinterpret_cast<const Object *>(ob->id.orig_id) : ob;
  const Mesh *orig_mesh = (orig_ob->data != nullptr && orig_ob->type == OB_MESH) ?
                              id_cast<const Mesh *>(orig_ob->data) :
                              nullptr;
  const bool has_orig_match = (orig_mesh != nullptr) &&
                              (mesh == orig_mesh || mesh->id.orig_id == &orig_mesh->id);
  const bool ob_has_deform_or_mod = !BLI_listbase_is_empty(&orig_ob->modifiers) ||
                                    (orig_mesh != nullptr && orig_mesh->key != nullptr);
  const uint32_t ob_uid = orig_ob->id.session_uid;
  GeometryKey geom_key;
  if (ob_ref.is_dupli()) {
    if (has_orig_match && !ob_has_deform_or_mod && orig_mesh->id.session_uid != 0u) {
      geom_key = GeometryKey{0u, uint64_t(orig_mesh->id.session_uid)};
    }
    else {
      const Object *dp = ob_ref.dupli_parent();
      const Object *orig_dp = (dp && dp->id.orig_id) ? reinterpret_cast<const Object *>(dp->id.orig_id) : dp;
      const uint32_t parent_uid = orig_dp ? orig_dp->id.session_uid : 0u;
      if (parent_uid != 0u) {
        const std::pair<uint32_t, uintptr_t> pkey{parent_uid, reinterpret_cast<uintptr_t>(mesh)};
        uint32_t slot = 0u;
        if (const uint32_t *existing_slot = dupli_proto_slots_.lookup_ptr(pkey)) {
          slot = *existing_slot;
        }
        else {
          uint32_t &next_slot = dupli_proto_counts_.lookup_or_add(parent_uid, 0u);
          slot = next_slot++;
          dupli_proto_slots_.add_new(pkey, slot);
        }
        geom_key = GeometryKey{7u, (uint64_t(parent_uid) << 32u) | uint64_t(slot)};
      }
      else {
        geom_key = GeometryKey{4u, uint64_t(reinterpret_cast<uintptr_t>(mesh))};
      }
    }
  }
  else {
    geom_key = (ob_has_deform_or_mod || !has_orig_match) ?
                   (ob_uid != 0u ? GeometryKey{1u, uint64_t(ob_uid)} :
                                   GeometryKey{0u, uint64_t(reinterpret_cast<uintptr_t>(mesh))}) :
                   GeometryKey{0u,
                               orig_mesh->id.session_uid != 0u ?
                                   uint64_t(orig_mesh->id.session_uid) :
                                   uint64_t(reinterpret_cast<uintptr_t>(orig_mesh))};
  }
  if (const ObjectGeometry *existing = geometry_.lookup_ptr(geom_key);
      existing != nullptr && existing->last_used_sync == sync_id_ && existing->mesh != mesh)
  {
    /* Guard against a single orig_ob emitting multiple distinct evaluated Mesh* in one sync. */
    geom_key = GeometryKey{4u, uint64_t(reinterpret_cast<uintptr_t>(mesh))};
  }
  ObjectGeometry &geometry = geometry_.lookup_or_add(geom_key, ObjectGeometry{});
  const bool first_use_this_sync = geometry.last_used_sync != sync_id_;
  const bool geometry_dirty = first_use_this_sync &&
                              (inst_.get_recalc_flags(ob_ref) & ID_RECALC_GEOMETRY);
  bool update_geometry = geometry_dirty || geometry.mesh != mesh ||
                         geometry.positions != positions.data() ||
                         geometry.corner_tris != corner_tris.data() ||
                         geometry.cached_tri_count != triangle_count || !geometry.blas;
  bool content_hashed = false;
  bool normals_changed = false;
  uint64_t content_h0 = 0;
  uint64_t content_h1 = 0;
  uint64_t normal_hash = 0;
  if (geom_key.kind == 7u && triangle_count <= 8192 && (first_use_this_sync || update_geometry)) {
    auto fingerprint = [](const unsigned char *data, const size_t byte_len) {
      const uint32_t m0 = BLI_hash_mm3(data, byte_len, 0u);
      const uint32_t m1 = BLI_hash_mm3(data, byte_len, 0x9e3779b9u);
      return uint64_t(m0) | (uint64_t(m1) << 32u);
    };
    /* An instancer may keep the same evaluated pointers and geometry flags when
     * only its source's normals change. Shading data can change without a BLAS refit. */
    const bke::MeshNormalDomain domain = mesh->normals_domain();
    Span<float3> normals;
    if (domain == bke::MeshNormalDomain::Corner) {
      normals = mesh->corner_normals();
    }
    else if (mesh->attributes().contains("custom_normal")) {
      normals = domain == bke::MeshNormalDomain::Point ? mesh->vert_normals() :
                                                        mesh->face_normals();
    }
    if (!normals.is_empty()) {
      normal_hash = fingerprint(reinterpret_cast<const unsigned char *>(normals.data()),
                                normals.size_in_bytes());
    }
    auto hash_span = [&](const unsigned char *data, const size_t byte_len) {
      const uint64_t hash = fingerprint(data, byte_len);
      const uint32_t m0 = uint32_t(hash);
      const uint32_t m1 = uint32_t(hash >> 32u);
      content_h0 = (content_h0 * 1315423911ULL) ^ hash;
      content_h1 = (content_h1 ^ (uint64_t(m1) + 0x9e3779b97f4a7c15ULL + (content_h1 << 6u) +
                                  (content_h1 >> 2u))) ^
                   (uint64_t(m0) * 0xbf58476d1ce4e5b9ULL);
    };
    const Span<int> corner_verts = mesh->corner_verts();
    hash_span(reinterpret_cast<const unsigned char *>(positions.data()),
              positions.size() * sizeof(float3));
    hash_span(reinterpret_cast<const unsigned char *>(corner_verts.data()),
              corner_verts.size() * sizeof(int));
    hash_span(reinterpret_cast<const unsigned char *>(corner_tris.data()),
              corner_tris.size() * sizeof(int3));
    if (const bke::AttributeReader<int> mat_reader = mesh->attributes().lookup<int>(
            "material_index", bke::AttrDomain::Face))
    {
      const VArraySpan<int> mat_span(*mat_reader);
      hash_span(reinterpret_cast<const unsigned char *>(mat_span.data()),
                mat_span.size() * sizeof(int));
    }
    const StringRef uv_name = mesh->default_uv_map_name().is_empty() ? mesh->active_uv_map_name() :
                                                                       mesh->default_uv_map_name();
    if (!uv_name.is_empty()) {
      if (const bke::AttributeReader<float2> uv_reader = mesh->attributes().lookup<float2>(
              uv_name, bke::AttrDomain::Corner))
      {
        const VArraySpan<float2> uv_span(*uv_reader);
        hash_span(reinterpret_cast<const unsigned char *>(uv_span.data()),
                  uv_span.size() * sizeof(float2));
      }
    }
    content_hashed = true;
    if (geometry.blas && !geometry.is_curves && geometry.has_content_hash &&
        geometry.cached_tri_count == triangle_count &&
        geometry.cached_vert_count == int(positions.size()) &&
        geometry.cached_content_hash0 == content_h0 &&
        geometry.cached_content_hash1 == content_h1)
    {
      normals_changed = geometry.cached_normal_domain != domain ||
                        geometry.cached_normal_hash != normal_hash;
      if (normals_changed && enabled_ && inst_.is_viewport()) {
        invalidate_lighting_history();
        inst_.film.discard_history();
      }
      geometry.mesh = mesh;
      geometry.positions = positions.data();
      geometry.corner_tris = corner_tris.data();
      update_geometry = false;
    }
    else {
      update_geometry = true;
    }
  }
  double vertices_end = mesh_start;
  if (update_geometry) {
  const bool promote_to_dynamic = geometry.blas && !geometry.blas_allow_update &&
                                  geometry.cached_tri_count == triangle_count;
  if (promote_to_dynamic) {
    retired_geometry_.append({std::move(geometry.blas), 4});
    geometry.blas_allow_update = true;
    /* Keep primitive_offset, gpu_primitive_count, and has_gpu_offset intact so
     * end_sync() performs a dirty-mesh sub-range upload instead of re-uploading
     * all static triangles. */
  }
  else if (geometry.cached_tri_count != triangle_count || !geometry.blas) {
    if (geometry.blas) {
      retired_geometry_.append({std::move(geometry.blas), 4});
    }
    geometry = ObjectGeometry{};
    geometry.blas_allow_update = false;
    primitives_layout_dirty_ = true;
  }
    geometry.mesh = mesh;
    geometry.positions = positions.data();
    geometry.corner_tris = corner_tris.data();
    geometry.geometry_update_sync = sync_id_;
    if (!upload_mesh_geometry(geometry, geom_key, *mesh, debug_mesh ? &vertices_end : nullptr)) {
      reject_geometry(geometry);
      return;
    }
  }
  if (content_hashed) {
    geometry.cached_vert_count = int(positions.size());
    geometry.cached_content_hash0 = content_h0;
    geometry.cached_content_hash1 = content_h1;
    geometry.cached_normal_hash = normal_hash;
    geometry.has_content_hash = true;
  }
  const double geometry_end = debug_mesh ? BLI_time_now_seconds() : 0.0;
  /* 仅记录本次同步首次用到的 Mesh，便于后续打包静态三角形表而不重复拷贝 Alt+D 实例。 */
  geometry.mesh = mesh;
  geometry.last_used_sync = sync_id_;
  if (first_use_this_sync) {
    geometry.needs_tri_aux = false;
    active_meshes_.append(geom_key);
  }
  /* Match the draw cache's per-material triangle batches. Evaluated faces can use
   * indices beyond the assigned slots. The material lookup clamps those indices, but
   * each batch still has its own triangle numbering for surface and shadow replay. */
  const int material_slot_count = BKE_id_material_used_with_fallback_eval(mesh->id);
  uint material_base = materials_.size();
  const blender::Material *mat_override = inst_.materials.material_override;
  /* 只要物体任一材质槽含透射/透明阴影，该实例即用 0x02u 遮罩交由透射阴影步进器判断：
   * 实心部分（如石头）继续完全挡光，玻璃部分则按颜色透出彩色阴影！ */
  bool has_transmissive_or_alpha = false;
  bool has_camera_alpha = false;
  bool mesh_needs_tangents = false;
  bool all_slots_camera_transparent = true;
  bool all_slots_shadow_transparent = true;
  bool all_slots_diffuse_transparent = true;
  bool all_slots_glossy_transparent = true;
  bool all_slots_transmission_transparent = true;
  /* 只有实心折射玻璃才参与焦散包围盒，薄壁窗片/纯 Alpha 面不算，否则 65536 颗光子
   * 会被摊到整扇窗户上，真正产生聚焦亮斑的玻璃物体反而分不到光子。 */
  bool has_solid_refractive = false;
  bool has_surface_samples = false;
  bool has_instanced_surface_samples = false;
  bool any_ray_length_map = false;
  Vector<MaterialRecord, 4> slot_records;
  Vector<const blender::Material *, 4> slot_mat_ptrs;
  Vector<std::string, 4> slot_names;
  Vector<int, 4> slot_fallbacks;
  Vector<MeshLightSlot, 1> light_slots;
  const bool dump_mats = std::getenv("EEVEE_PT_DUMP_MATERIALS") != nullptr;
  const VectorSet<int> *used_slots = material_slot_count > 1 ? &mesh->material_indices_used() :
                                                              nullptr;
  for (int slot = 0; slot < material_slot_count; slot++) {
    /* Preserve the batch indices without letting unused slots change camera coverage,
     * light sampling, or the visibility of the entire instance. */
    if (used_slots && !used_slots->contains(slot)) {
      slot_mat_ptrs.append(nullptr);
      slot_records.append(materials_.first());
      if (dump_mats) {
        slot_names.append("<unused>");
        slot_fallbacks.append(0);
      }
      continue;
    }
    MaterialRecord material_record = {};
    float3 proposal_color(0.0f);
    const blender::Material *material = mat_override ? mat_override :
                                                       BKE_object_material_get_eval(ob, slot + 1);
    slot_mat_ptrs.append(material);
    bool is_fallback = true;
    if (material) {
      auto make_tex_entry = [&](const TexSlotInfo &slot) -> MatTexSlotEntry {
        MatTexSlotEntry entry;
        entry.image = slot.image;
        if (slot.image != nullptr && slot.has_iuser) {
          ImageUser resolved = slot.iuser;
          BKE_image_user_frame_calc(
              const_cast<blender::Image *>(slot.image), &resolved, inst_.scene->r.cfra);
          entry.iuser = resolved;
          entry.has_iuser = true;
          entry.framenr = resolved.framenr;
        }
        return entry;
      };
      auto is_animated_image = [](const blender::Image *ima) -> bool {
        return ima != nullptr && ELEM(ima->source, IMA_SRC_SEQUENCE, IMA_SRC_MOVIE);
      };
      auto register_tex = [&](const MatTexSlotEntry &entry) -> int {
        if (entry.image == nullptr) {
          return -1;
        }
        if (is_animated_image(entry.image)) {
          has_animated_image_tex_ = true;
        }
        const ImageAvgKey key{entry.image, entry.framenr};
        if (int *existing = mat_tex_slices_.lookup_ptr(key)) {
          return *existing;
        }
        if (mat_tex_list_.size() < 256) {
          const int slot = int(mat_tex_list_.size());
          mat_tex_slices_.add_new(key, slot);
          mat_tex_list_.append(entry);
          return slot;
        }
        return -1;
      };
      auto apply_cached_material = [&](const SyncedMaterialEntry &cached) {
        material_record = cached.record;
        if (cached.ray_length_map_node != nullptr) {
          any_ray_length_map = true;
          const float f0 = eval_mesh_attr_float_socket(
              find_input_socket_typed(*cached.ray_length_map_node, "From Min", SOCK_FLOAT),
              mesh,
              image_avg_cache_);
          const float f1 = eval_mesh_attr_float_socket(
              find_input_socket_typed(*cached.ray_length_map_node, "From Max", SOCK_FLOAT),
              mesh,
              image_avg_cache_);
          const float t0 = eval_mesh_attr_float_socket(
              find_input_socket_typed(*cached.ray_length_map_node, "To Min", SOCK_FLOAT),
              mesh,
              image_avg_cache_);
          const float t1 = eval_mesh_attr_float_socket(
              find_input_socket_typed(*cached.ray_length_map_node, "To Max", SOCK_FLOAT),
              mesh,
              image_avg_cache_);
          if (f1 > f0 && f1 > 0.0f) {
            const float z0 = cached.ray_length_invert ? (1.0f - t0) : t0;
            const float z1 = cached.ray_length_invert ? (1.0f - t1) : t1;
            material_record.ray_length_fade = float4(f0, f1, z0, z1);
          }
        }
        proposal_color = cached.proposal_color;
        is_fallback = cached.is_fallback;
        all_slots_camera_transparent &= cached.camera_ray_transparent;
        all_slots_shadow_transparent &= cached.shadow_ray_transparent;
        all_slots_diffuse_transparent &= cached.diffuse_ray_transparent;
        all_slots_glossy_transparent &= cached.glossy_ray_transparent;
        all_slots_transmission_transparent &= cached.transmission_ray_transparent;
        if (cached.record.surface_grid.z != 0 && cached.instance_dependent) {
          has_instanced_surface_samples = true;
        }
        if ((material_record.flags & (PT_MAT_FLAG_TRANSPARENT_SHADOW | PT_MAT_FLAG_TRANSLUCENT)) !=
                0u ||
            (enabled_ && (material_record.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u))
        {
          has_transmissive_or_alpha = true;
          has_transparent_shadows_ = true;
        }
        if (material_record.params.z > 0.25f &&
            (material_record.flags & PT_MAT_FLAG_THIN_WALLED) == 0u &&
            material_record.params.w > 1.005f)
        {
          has_solid_refractive = true;
        }
        if (dump_mats) {
          slot_names.append(cached.name);
        }
      };
      const uint32_t mat_uid = material->id.orig_id ? material->id.orig_id->session_uid :
                                                      material->id.session_uid;
      const uint64_t mat_serial = BKE_material_eval_serial_get(material);
      PersistentMaterialEntry *pers = (mat_uid != 0u) ?
                                          persistent_material_cache_.lookup_ptr(mat_uid) :
                                          nullptr;
      if (const SyncedMaterialEntry *cached = synced_material_cache_.lookup_ptr(material)) {
        apply_cached_material(*cached);
      }
      else if (pers && pers->session_uid == mat_uid && pers->eval_serial == mat_serial &&
               (!pers->has_animated_tex || pers->sync_frame == inst_.scene->r.cfra))
      {
        SyncedMaterialEntry rebound = pers->entry;
        rebound.material_dirty = false;
        const int packed_ch = rebound.record.tex_indices1.w;
        rebound.record.tex_indices0 = int4(register_tex(pers->base_tex),
                                           register_tex(pers->rough_tex),
                                           register_tex(pers->metal_tex),
                                           register_tex(pers->norm_tex));
        rebound.record.tex_indices1 = int4(register_tex(pers->emis_tex),
                                           register_tex(pers->alpha_tex),
                                           register_tex(pers->trans_tex),
                                           packed_ch);
        pers->last_used_sync = sync_id_;
        mat_cache_hits_++;
        synced_material_cache_.add_new(material, rebound);
        apply_cached_material(rebound);
      }
      else {
      mat_cache_misses_++;
      const size_t pending_before = image_avg_cache_.pending.size();
      ExtractedMaterial em;
      em.base_color = float4(material->r, material->g, material->b, 1.0f);
      em.roughness = material->roughness;
      em.metallic = material->metallic;
      bool has_ray_surface = false;
      const MaterialNodeTreeInfo *tree_info = enabled_ ?
                                                  &inst_.materials.node_tree_info_get(material) :
                                                  nullptr;
      const bNode *output_override = tree_info ? tree_info->pt_output_override : nullptr;
      if (material->nodetree != nullptr) {
        const bNodeSocket *from_socket = nullptr;
        if (const bNode *surface_node = surface_shader_node(*material->nodetree,
                                                            SH_NODE_OUTPUT_MATERIAL,
                                                            &has_ray_surface,
                                                            &from_socket,
                                                            output_override))
        {
          extract_surface_node(surface_node, em, image_avg_cache_, 0, {}, from_socket);
          if (em.is_fallback && from_socket) {
            em.preshaded |= from_socket->type != SOCK_SHADER;
          }
        }
        else {
          set_unconnected_black(em);
        }
        if (has_ray_surface) {
          const bNode *eevee_out = ntreeShaderOutputNode(material->nodetree, SHD_OUTPUT_EEVEE);
          const bNodeSocket *cam_sock =
              (eevee_out && eevee_out->type_legacy == SH_NODE_OUTPUT_MATERIAL) ?
                  bke::node_find_socket(*eevee_out, SOCK_IN, UString("Surface")) :
                  nullptr;
          if (cam_sock && cam_sock->link && cam_sock->link->is_used() &&
              cam_sock->link->fromnode)
          {
            ExtractedMaterial cam_em;
            extract_surface_node(cam_sock->link->fromnode,
                                 cam_em,
                                 image_avg_cache_,
                                 0,
                                 {},
                                 cam_sock->link->fromsock);
            em.camera_ray_transparent = cam_em.camera_ray_transparent;
          }
          else {
            em.camera_ray_transparent = false;
          }
        }
        if (const bNode *vol_node = output_socket_node(
                *material->nodetree, SH_NODE_OUTPUT_MATERIAL, "Volume", output_override, true))
        {
          ExtractedVolume interior;
          extract_full_volume_node(vol_node, interior, image_avg_cache_);
          /* The dielectric and caustic paths expect transmittance at a reference
           * distance. Use one mean free path of the densest channel so that even
           * dense media stay above the lower bound on the stored color. */
          const float3 extinction = interior.sigma_a + interior.sigma_s;
          const float peak = math::reduce_max(extinction);
          if (peak > 1e-5f) {
            em.volume_att_dist = std::max(1.0f / peak, 2e-5f);
            em.volume_att_color = math::exp(-extinction * em.volume_att_dist);
          }
        }
      }
      uint mat_flags = 0u;
      if (tree_info && tree_info->uses_forward_pipeline(*material)) {
        mat_flags |= PT_MAT_FLAG_FORWARD;
      }
      /* A standalone Transparent BSDF is a straight-through RGB layer. Mixed
       * closures get their premultiplied result from the surface lattice. */
      if (em.is_unlit || (em.transparent_closure && em.surface_channels == 0u)) {
        mat_flags |= PT_MAT_FLAG_UNLIT;
      }
      const bool dynamic_shadow_transport =
          (em.surface_channels & (PT_SURFACE_TRANSMISSION | PT_SURFACE_ALPHA)) != 0;
      const bool dynamic_alpha_channel = (em.surface_channels & PT_SURFACE_ALPHA) != 0;
      if (appearance_only(*material, em, has_ray_surface)) {
        mat_flags |= PT_MAT_FLAG_APPEARANCE_ONLY;
      }
      if (em.transmission > 0.05f && !em.is_translucent) {
        mat_flags |= PT_MAT_FLAG_HAS_TRANSMISSION;
      }
      const bool alpha_shadow_enabled = (material->blend_flag & MA_BL_TRANSPARENT_SHADOW) != 0 ||
                                        em.transparent_closure;
      /* 仅当材质具有明显透射或开启透明阴影时才标为透射阴影，防止不透明贴图误差导致阳光穿透实体墙/木框。 */
      if (casts_transparent_shadow(*material, em) || dynamic_shadow_transport) {
        mat_flags |= PT_MAT_FLAG_TRANSPARENT_SHADOW;
        has_transmissive_or_alpha = true;
        has_transparent_shadows_ = true;
      }
      if (em.alpha < 0.995f || dynamic_alpha_channel) {
        mat_flags |= PT_MAT_FLAG_HAS_ALPHA;
        if (enabled_ || alpha_shadow_enabled) {
          has_transmissive_or_alpha = true;
          has_transparent_shadows_ = true;
        }
      }
      if (em.thin_walled) {
        mat_flags |= PT_MAT_FLAG_THIN_WALLED;
      }
      if (em.thin_walled || material->thickness_mode == MA_THICKNESS_SLAB) {
        mat_flags |= PT_MAT_FLAG_SHADOW_THIN_WALLED;
      }
      if (em.transmission > 0.25f && (mat_flags & PT_MAT_FLAG_THIN_WALLED) == 0u &&
          em.ior > 1.005f)
      {
        has_solid_refractive = true;
      }
      if (em.is_translucent) {
        mat_flags |= PT_MAT_FLAG_TRANSLUCENT;
        has_transmissive_or_alpha = true;
        has_transparent_shadows_ = true;
      }
      if (em.subsurface_weight * (1.0f - em.transmission) * (1.0f - em.metallic) > 0.01f) {
        mat_flags |= PT_MAT_FLAG_HAS_SSS;
        if (em.subsurface_legacy) {
          mat_flags |= PT_MAT_FLAG_SSS_LEGACY;
        }
      }
      if (em.alpha_tex.image != nullptr) {
        mat_flags |= PT_MAT_FLAG_HAS_ALPHA;
        if (alpha_shadow_enabled) {
          mat_flags |= PT_MAT_FLAG_TRANSPARENT_SHADOW;
        }
        if (enabled_ || alpha_shadow_enabled) {
          has_transmissive_or_alpha = true;
          has_transparent_shadows_ = true;
        }
      }
      if (em.transmission_tex.image != nullptr) {
        mat_flags |= PT_MAT_FLAG_HAS_TRANSMISSION | PT_MAT_FLAG_TRANSPARENT_SHADOW;
        has_transmissive_or_alpha = true;
        has_transparent_shadows_ = true;
      }
      if (em.shadow_ray_transparent ||
          (em.shadow_white_transparent_add &&
           (material->blend_flag & MA_BL_TRANSPARENT_SHADOW) != 0))
      {
        mat_flags |= PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP | PT_MAT_FLAG_TRANSPARENT_SHADOW;
        has_transmissive_or_alpha = true;
        has_transparent_shadows_ = true;
      }
      if (em.ray_length_map_node != nullptr) {
        mat_flags |= PT_MAT_FLAG_TRANSPARENT_SHADOW | PT_MAT_FLAG_HAS_ALPHA;
        has_transmissive_or_alpha = true;
        has_transparent_shadows_ = true;
      }
      if (em.diffuse_ray_transparent) {
        mat_flags |= PT_MAT_FLAG_TRANSPARENT_DIFFUSE;
      }
      if (em.glossy_ray_transparent) {
        mat_flags |= PT_MAT_FLAG_TRANSPARENT_GLOSSY;
      }
      if (em.transmission_ray_transparent) {
        mat_flags |= PT_MAT_FLAG_TRANSPARENT_TRANSMISSION;
      }
      mat_flags |= em.glossy_flags;
      const uint dom_b = uint(std::clamp(int(material->pt_dominant_bounce), 0, 3));
      auto auto_nested_priority = [](const float ior) -> uint {
        /* Monotonic IOR -> 1..14 priority buckets so higher-IOR media (e.g. Glass 1.516)
         * strictly outrank lower-IOR overlapping media (e.g. Water 1.333) without ties. */
        static constexpr float kThresholds[13] = {
            1.15f, 1.25f, 1.32f, 1.35f, 1.40f, 1.44f, 1.48f,
            1.505f, 1.535f, 1.58f, 1.65f, 1.75f, 2.00f,
        };
        uint slot = 1u;
        for (const float threshold : kThresholds) {
          if (ior >= threshold) {
            slot++;
          }
          else {
            break;
          }
        }
        return slot;
      };
      const bool is_solid_transmissive = (mat_flags & PT_MAT_FLAG_HAS_TRANSMISSION) != 0u &&
                                         (mat_flags & PT_MAT_FLAG_THIN_WALLED) == 0u;
      const uint prio = (material->pt_flags & MA_PT_PRIORITY_INIT) ?
                            uint(std::clamp(int(material->pt_nested_priority), 0, 14)) :
                            (is_solid_transmissive ? auto_nested_priority(em.ior) : 14u);
      mat_flags |= (dom_b << PT_MAT_DOMINANT_SHIFT) | (prio << PT_MAT_NESTED_SHIFT);
      if (material->pt_flags & MA_PT_PSD_EXCLUDE) {
        mat_flags |= PT_MAT_FLAG_PSD_EXCLUDE;
      }
      if (material->pt_flags & MA_PT_BLOCK_MV) {
        mat_flags |= PT_MAT_FLAG_BLOCK_MV;
      }
      is_fallback = em.is_fallback;
      if (is_fallback) {
        mat_flags |= PT_MAT_FLAG_IS_FALLBACK;
      }

      material_record.base_color = em.base_color;
      material_record.params = float4(em.roughness, em.metallic, em.transmission, em.ior);
      material_record.emission = float4(em.emission, em.diffuse_roughness);
      material_record.surface_grid.z = em.surface_channels;
      /* Both MIS directions use the same linear proposal before undoing the texture average. */
      if (!(mat_flags & PT_MAT_FLAG_APPEARANCE_ONLY)) {
        proposal_color = em.emission;
        if ((em.surface_channels & PT_SURFACE_EMISSION) && math::reduce_max(proposal_color) <= 0.01f &&
            (em.dynamic_emission || material->pt_emission_mode == MA_PT_EMISSION_PHYSICAL ||
             (has_ray_surface && em.is_fallback)))
        {
          /* An unevaluated strength graph still requires non-zero sampling probability. */
          proposal_color = float3(1.0f);
        }
        material_record.surface_grid.w = std::bit_cast<uint>(
            math::dot(proposal_color, float3(0.2126f, 0.7152f, 0.0722f)));
      }
      material_record.extra_params = float4(
          em.coat_weight, em.coat_roughness, em.specular_ior_level, em.alpha);
      material_record.specular_tint = float4(em.specular_tint, em.anisotropic);
      material_record.coat_tint = float4(em.coat_tint, em.coat_ior);
      material_record.sheen_params = float4(em.sheen_tint, em.sheen_weight);
      material_record.sss_params = float4(
          em.subsurface_radius * em.subsurface_scale, em.subsurface_weight);
      material_record.film_params = float4(em.thin_film_thickness,
                                           em.thin_film_ior,
                                           em.sheen_roughness,
                                           em.anisotropic_rotation);
      material_record.volume_params = float4(em.volume_att_color, em.volume_att_dist);
      material_record.flags = mat_flags;
      material_record.dispersion_inv_abbe = em.dispersion_inv_abbe;
      material_record.sss_anisotropy = em.subsurface_anisotropy;
      material_record.translucent_color = float4(
          em.is_translucent ? em.translucent_color : em.base_color.xyz(), 1.0f);

      const MatTexSlotEntry tex_base = make_tex_entry(em.base_color_tex);
      const MatTexSlotEntry tex_rough = make_tex_entry(em.roughness_tex);
      const MatTexSlotEntry tex_metal = make_tex_entry(em.metallic_tex);
      const MatTexSlotEntry tex_norm = make_tex_entry(em.normal_tex);
      const MatTexSlotEntry tex_emis = make_tex_entry(em.emission_tex);
      const MatTexSlotEntry tex_alpha = make_tex_entry(em.alpha_tex);
      const MatTexSlotEntry tex_trans = make_tex_entry(em.transmission_tex);

      const int idx_base = register_tex(tex_base);
      const int idx_rough = register_tex(tex_rough);
      const int idx_metal = register_tex(tex_metal);
      const int idx_norm = register_tex(tex_norm);
      const int idx_emis = register_tex(tex_emis);
      /* 消除带纹理自发光材质在 GPU 端二次乘贴图均值的误差：CPU 侧先除掉均值 */
      if (idx_emis >= 0) {
        const float4 eavg = image_average_linear_color(
            const_cast<blender::Image *>(em.emission_tex.image),
            em.emission_tex.has_iuser ? &em.emission_tex.iuser : nullptr,
            image_avg_cache_);
        if (eavg.x > 1e-3f) {
          material_record.emission.x /= eavg.x;
        }
        if (eavg.y > 1e-3f) {
          material_record.emission.y /= eavg.y;
        }
        if (eavg.z > 1e-3f) {
          material_record.emission.z /= eavg.z;
        }
      }
      const int idx_alpha = register_tex(tex_alpha);
      const int idx_trans = register_tex(tex_trans);

      material_record.tex_indices0 = int4(idx_base, idx_rough, idx_metal, idx_norm);
      material_record.tex_indices1 = int4(idx_emis, idx_alpha, idx_trans, em.texture_channels());

      const TexSlotInfo &uv_ref = em.base_color_tex.image ? em.base_color_tex :
                                  em.normal_tex.image ? em.normal_tex :
                                  em.roughness_tex.image ? em.roughness_tex :
                                  em.alpha_tex.image ? em.alpha_tex : em.transmission_tex;
      material_record.tex_uv_st = float4(uv_ref.uv_scale, uv_ref.uv_offset);
      material_record.tex_uv_rot = uv_ref.uv_rot;

      float4 tex_tint(1.0f, 1.0f, 1.0f, em.normal_tex.normal_strength);
      // 仅当 Base Color 节点链完整求值成功时才做微调色比例补偿；遇到未支持节点时保持 1.0 并钳制上限，杜绝暗贴图被炸亮
      if (idx_base >= 0 && em.base_color_resolved) {
        const float4 avg = image_average_linear_color(
            const_cast<blender::Image *>(em.base_color_tex.image),
            em.base_color_tex.has_iuser ? &em.base_color_tex.iuser : nullptr,
            image_avg_cache_);
        tex_tint.x = std::clamp(em.base_color.x / std::max(avg.x, 1e-3f), 0.0f, 1.5f);
        tex_tint.y = std::clamp(em.base_color.y / std::max(avg.y, 1e-3f), 0.0f, 1.5f);
        tex_tint.z = std::clamp(em.base_color.z / std::max(avg.z, 1e-3f), 0.0f, 1.5f);
      }
      material_record.tex_tint = tex_tint;
      std::string mname(material->id.name + 2);
      const bool mat_instance_dependent = node_tree_is_instance_dependent(material->nodetree);
      const bool mat_camera_view_dependent = node_tree_is_camera_view_dependent(
          material->nodetree, output_override);
      all_slots_camera_transparent &= em.camera_ray_transparent;
      all_slots_shadow_transparent &= em.shadow_ray_transparent;
      all_slots_diffuse_transparent &= em.diffuse_ray_transparent;
      all_slots_glossy_transparent &= em.glossy_ray_transparent;
      all_slots_transmission_transparent &= em.transmission_ray_transparent;
      if (material_record.surface_grid.z != 0 && mat_instance_dependent) {
        has_instanced_surface_samples = true;
      }
      if (em.ray_length_map_node != nullptr) {
        any_ray_length_map = true;
        const float f0 = eval_mesh_attr_float_socket(
            find_input_socket_typed(*em.ray_length_map_node, "From Min", SOCK_FLOAT),
            mesh,
            image_avg_cache_);
        const float f1 = eval_mesh_attr_float_socket(
            find_input_socket_typed(*em.ray_length_map_node, "From Max", SOCK_FLOAT),
            mesh,
            image_avg_cache_);
        const float t0 = eval_mesh_attr_float_socket(
            find_input_socket_typed(*em.ray_length_map_node, "To Min", SOCK_FLOAT),
            mesh,
            image_avg_cache_);
        const float t1 = eval_mesh_attr_float_socket(
            find_input_socket_typed(*em.ray_length_map_node, "To Max", SOCK_FLOAT),
            mesh,
            image_avg_cache_);
        if (f1 > f0 && f1 > 0.0f) {
          const float z0 = em.ray_length_invert ? (1.0f - t0) : t0;
          const float z1 = em.ray_length_invert ? (1.0f - t1) : t1;
          material_record.ray_length_fade = float4(f0, f1, z0, z1);
        }
      }
      SyncedMaterialEntry synced_entry{
          material_record,
          proposal_color,
          mname,
          is_fallback,
          has_ray_surface,
          false,
          mat_camera_view_dependent,
          true,
          em.camera_ray_transparent,
          em.shadow_ray_transparent,
          em.diffuse_ray_transparent,
          em.glossy_ray_transparent,
          em.transmission_ray_transparent,
          mat_instance_dependent,
          em.ray_length_map_node,
          em.ray_length_invert};
      synced_material_cache_.add_new(material, synced_entry);
      if (idx_base >= 0 || idx_rough >= 0 || idx_metal >= 0 || idx_norm >= 0 || idx_emis >= 0 ||
          idx_alpha >= 0 || idx_trans >= 0)
      {
        mat_textures_dirty_ = true;
      }
      if (mat_uid != 0u && em.ray_length_map_node == nullptr &&
          image_avg_cache_.pending.size() == pending_before)
      {
        SyncedMaterialEntry pers_entry = synced_entry;
        pers_entry.material_dirty = false;
        const bool mat_has_anim = is_animated_image(em.base_color_tex.image) ||
                                  is_animated_image(em.roughness_tex.image) ||
                                  is_animated_image(em.metallic_tex.image) ||
                                  is_animated_image(em.normal_tex.image) ||
                                  is_animated_image(em.emission_tex.image) ||
                                  is_animated_image(em.alpha_tex.image) ||
                                  is_animated_image(em.transmission_tex.image);
        persistent_material_cache_.add_overwrite(mat_uid,
                                                 PersistentMaterialEntry{
                                                     pers_entry,
                                                     mat_uid,
                                                     mat_serial,
                                                     sync_id_,
                                                     mat_has_anim,
                                                     inst_.scene->r.cfra,
                                                     tex_base,
                                                     tex_rough,
                                                     tex_metal,
                                                     tex_norm,
                                                     tex_emis,
                                                     tex_alpha,
                                                     tex_trans,
                                                 });
      }
      if (dump_mats) {
        slot_names.append(mname);
      }
      }
    }
    else {
      material_record.base_color = float4(0.8f, 0.8f, 0.8f, 1.0f);
      material_record.params = float4(0.5f, 0.0f, 0.0f, 1.5f);
      material_record.extra_params = float4(0.0f, 0.03f, 0.5f, 1.0f);
      material_record.specular_tint = float4(1.0f, 1.0f, 1.0f, 0.0f);
      material_record.coat_tint = float4(1.0f, 1.0f, 1.0f, 1.5f);
      material_record.sheen_params = float4(1.0f, 1.0f, 1.0f, 0.0f);
      material_record.sss_params = float4(1.0f, 0.2f, 0.1f, 0.0f);
      material_record.film_params = float4(0.0f, 1.33f, 0.5f, 0.0f);
      material_record.volume_params = float4(1.0f, 1.0f, 1.0f, 1e6f);
      material_record.flags = PT_MAT_FLAG_IS_FALLBACK | (14u << PT_MAT_NESTED_SHIFT);
      material_record.tex_tint = float4(1.0f, 1.0f, 1.0f, 1.0f);
      material_record.tex_uv_st = float4(1.0f, 1.0f, 0.0f, 0.0f);
      material_record.tex_indices0 = int4(-1, -1, -1, -1);
      material_record.tex_indices1 = int4(-1, -1, -1, 0);
      if (dump_mats) {
        slot_names.append("<none>");
      }
      all_slots_camera_transparent = false;
      all_slots_shadow_transparent = false;
      all_slots_diffuse_transparent = false;
      all_slots_glossy_transparent = false;
      all_slots_transmission_transparent = false;
    }
    const float luma = std::bit_cast<float>(material_record.surface_grid.w);
    if (luma > 1e-2f) {
      light_slots.append({slot, proposal_color, luma, 0.0});
    }
    if (dump_mats) {
      slot_fallbacks.append(is_fallback ? 1 : 0);
    }
    /* Shared geometry must retain attributes requested by any instance's material.
     * The shadow-only pass has separate alpha/replay requirements resolved in end_sync. */
    mesh_needs_tangents |= material_record.tex_indices0.w >= 0 ||
                           material_record.specular_tint.w > 1e-4f;
    if (enabled_) {
      geometry.needs_tri_aux |= mesh_needs_tangents ||
                                math::reduce_max(material_record.tex_indices0) >= 0 ||
                                math::reduce_max(material_record.tex_indices1.xyz()) >= 0 ||
                                (material_record.flags & PT_MAT_FLAG_IS_HAIR) != 0u;
    }
    has_surface_samples |= material_record.surface_grid.z != 0;
    /* The nearest transparent candidate can be a Forward object in front of a different
     * dithered mesh. The camera peel skips Forward slots and continues to the next hit. */
    has_camera_alpha |= (material_record.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u;
    slot_records.append(material_record);
  }
  const bool can_share_table = !has_instanced_surface_samples && !any_ray_length_map;
  bool reused_table = false;
  SharedSurfaceTableKey table_key;
  if (can_share_table) {
    table_key.geom_key = geom_key;
    table_key.materials = slot_mat_ptrs;
    if (const uint *existing_base = shared_material_tables_.lookup_ptr(table_key)) {
      material_base = *existing_base;
      reused_table = true;
    }
  }
  if (!reused_table) {
    material_base = uint(materials_.size());
    for (const MaterialRecord &mr : slot_records) {
      materials_.append(mr);
    }
    if (dump_mats) {
      for (const std::string &nm : slot_names) {
        material_names_.append(nm);
      }
      for (const int fb : slot_fallbacks) {
        material_is_fallback_.append(fb);
      }
    }
    if (can_share_table) {
      shared_material_tables_.add_new(table_key, material_base);
    }
  }

  /* 仅当网格几何或材质槽数量发生实质变化时才重建该 Mesh 的局部三角形表；
   * 拖拽/旋转/缩放物体时直接复用缓存的 local_primitives（静态网格已上传至 GPU 并释放 CPU 副本）。 */
  const bool has_valid_gpu_data = geometry.has_gpu_offset &&
                                  geometry.gpu_primitive_count == triangle_count &&
                                  geometry.cached_totcol == material_slot_count;
  const bool rebuild_local_primitives =
      update_geometry || normals_changed || (geometry.cached_totcol != material_slot_count) ||
      (mesh_needs_tangents && !geometry.cached_mesh_needs_tangents) ||
      (!geometry.cpu_data_released && geometry.local_primitives.is_empty()) ||
      (geometry.cpu_data_released && !has_valid_gpu_data);
  const double materials_end = debug_mesh ? BLI_time_now_seconds() : 0.0;
  if (rebuild_local_primitives) {
    /* Never invalidate previously requested tangents while syncing other instances. */
    rebuild_mesh_primitives(geometry,
                            *mesh,
                            material_slot_count,
                            mesh_needs_tangents || geometry.cached_mesh_needs_tangents,
                            true);
    geometry.primitives_dirty = true;
    primitives_dirty_ = true;
    if (!geometry.has_gpu_offset || geometry.gpu_primitive_count != triangle_count) {
      primitives_layout_dirty_ = true;
    }
  }
  else {
    const int cached_count = geometry.cpu_data_released ? geometry.gpu_primitive_count :
                                                          int(geometry.local_primitives.size());
    if (!geometry.has_gpu_offset || geometry.gpu_primitive_count != cached_count) {
      primitives_layout_dirty_ = true;
      primitives_dirty_ = true;
    }
    else if (geometry.primitives_dirty) {
      primitives_dirty_ = true;
    }
  }

  if (debug_mesh && update_geometry) {
    printf(
        "PTDBG mesh_triangles=%d vertices_ms=%.3f blas_enqueue_ms=%.3f materials_ms=%.3f "
        "primitives_ms=%.3f\n",
        triangle_count,
        (vertices_end - mesh_start) * 1000.0,
        (geometry_end - vertices_end) * 1000.0,
        (materials_end - geometry_end) * 1000.0,
        (BLI_time_now_seconds() - materials_end) * 1000.0);
  }

  /* Hit shaders address a contiguous slot table. Only evaluated surfaces carry per-instance
   * offsets (e.g. Object Info, world position). Keep plain BSDF tables shared. */
  sync_mesh_instance_ = int(instances_.size());
  if (has_instanced_surface_samples && ob_ref.instances_count() > 1) {
    const int64_t total = material_base + int64_t(ob_ref.instances_count()) * material_slot_count;
    materials_.reserve(total);
    if (dump_mats) {
      material_names_.reserve(total);
      material_is_fallback_.reserve(total);
    }
  }
  const int inst_count = ob_ref.instances_count();
  uint vis_mask = ray_visibility_mask(*ob, has_transmissive_or_alpha);
  if (all_slots_camera_transparent) {
    vis_mask &= ~PT_RAY_CAMERA;
  }
  if (all_slots_shadow_transparent) {
    vis_mask &= ~0x03u;
  }
  if (all_slots_diffuse_transparent) {
    vis_mask &= ~PT_RAY_DIFFUSE;
  }
  if (all_slots_glossy_transparent) {
    vis_mask &= ~PT_RAY_GLOSSY;
  }
  if (all_slots_transmission_transparent) {
    vis_mask &= ~PT_RAY_TRANSMISSION;
  }
  const uint ob_id = ob->index + 1;
  const float term_off = std::clamp(ob->shadow_terminator_geometry_offset, 0.0f, 1.0f);
  uint inst_extra = has_camera_alpha ? PT_INST_FLAG_CAMERA_ALPHA : 0u;
  if (!scene_only_ && !inst_.is_viewport() && inst_.motion_blur.is_requested() &&
      inst_.velocity.object_is_deform(ob))
  {
    inst_extra |= PT_INST_FLAG_DEFORMING;
  }
  if (ob->visibility_flag & OB_SHADOW_CATCHER) {
    inst_extra |= PT_INST_FLAG_SHADOW_CATCHER;
  }
  if ((ob->visibility_flag & OB_HOLDOUT) || (ob->base_flag & BASE_HOLDOUT)) {
    inst_extra |= PT_INST_FLAG_HOLDOUT;
  }
  const uint packed_vis_mask = (vis_mask & 0xFFu) | inst_extra |
                               (uint(term_off * 65535.0f + 0.5f) << 16u);
  const uint base_vis_mask_with_shadow = packed_vis_mask |
                                         (has_transmissive_or_alpha ? 0x02u : 0x01u);
  const uint inst_flags = (ob->visibility_flag & OB_HIDE_SHADOW) ? 0xFFFFFFFFu : 0u;
  const LightLinking *ll = ob_ref.light_linking();
  const uint world_off = (ll != nullptr && ll->runtime.world_environment_disabled != 0) ? 1u : 0u;
  const uint recv_ls = uint(ob_ref.get_receiver_light_set()) & 0xFFu;
  const uint blocker_ss = uint(ob_ref.get_blocker_shadow_set()) & 0xFFu;
  const uint packed_blocker_ss = blocker_ss | (recv_ls << 8u) | (world_off << 16u);
  const uint64_t excl_sl = ~ob_ref.get_shadow_set_membership();
  const uint64_t excl_ll = ~ob_ref.get_light_set_membership();
  const uint2 emissive_excl = uint2(uint(excl_ll), uint(excl_ll >> 32));
  const float3 local_center = (geometry.local_min + geometry.local_max) * 0.5f;
  const float3 local_half = (geometry.local_max - geometry.local_min) * 0.5f;
  const bool has_solid_refr = has_solid_refractive;
  if (inst_count > 0) {
    max_shadow_terminator_cutoff_ = std::max(max_shadow_terminator_cutoff_, term_off);
    if (ob->visibility_flag & OB_SHADOW_CATCHER) {
      has_shadow_catcher_ = true;
    }
    if (recv_ls != 0u || world_off != 0u || excl_ll != 0u) {
      has_light_linking_ = true;
    }
    if (has_solid_refr) {
      has_caustic_glass_ = true;
    }
    instances_.reserve(instances_.size() + inst_count);
    instance_meshes_.reserve(instance_meshes_.size() + inst_count);
    instance_object_keys_.reserve(instance_object_keys_.size() + inst_count);
    instance_base_vis_masks_.reserve(instance_base_vis_masks_.size() + inst_count);
  }
  for (int i = 0; i < inst_count; i++) {
    const uint instance_id = instances_.size();
    if (instance_id >= (1u << 24u)) {
      break;
    }

    const float4x4 object_to_world = ob_ref.object_to_world(i);
    const draw::ObjectKey history_key(ob_ref, i);
    const float4x4 *prev_transform = history_.prev_object_to_world.lookup_ptr(history_key);
    const float4x4 prev_object_to_world = prev_transform ? *prev_transform : object_to_world;
    if (prev_object_to_world != object_to_world) {
      has_moving_instance_ = true;
    }
    current_object_to_world_.add_overwrite(history_key, object_to_world);
    const float3 wc = math::transform_point(object_to_world, local_center);
    const float3 we(
        math::abs(object_to_world[0][0]) * local_half.x +
            math::abs(object_to_world[1][0]) * local_half.y +
            math::abs(object_to_world[2][0]) * local_half.z,
        math::abs(object_to_world[0][1]) * local_half.x +
            math::abs(object_to_world[1][1]) * local_half.y +
            math::abs(object_to_world[2][1]) * local_half.z,
        math::abs(object_to_world[0][2]) * local_half.x +
            math::abs(object_to_world[1][2]) * local_half.y +
            math::abs(object_to_world[2][2]) * local_half.z);
    scene_bounds_min_ = math::min(scene_bounds_min_, wc - we);
    scene_bounds_max_ = math::max(scene_bounds_max_, wc + we);
    if (has_solid_refr) {
      caustic_bounds_min_ = math::min(caustic_bounds_min_, wc - we);
      caustic_bounds_max_ = math::max(caustic_bounds_max_, wc + we);
    }
    instance_meshes_.append(geom_key);

    InstanceRecord instance = {};
    instance.object_to_world = object_to_world;
    instance.prev_object_to_world = prev_object_to_world;
    instance.primitive_offset = geometry.primitive_offset;
    instance.primitive_count = triangle_count;
    instance.object_id = ob_id;
    instance.visibility_mask = packed_vis_mask;
    instance.flags = inst_flags;
    instance.blocker_shadow_set = packed_blocker_ss;
    instance.emissive_excluded_light_sets = emissive_excl;
    instance_object_keys_.append(history_key);
    instance_base_vis_masks_.append(base_vis_mask_with_shadow);
    instance.material_offset = material_base;
    if (has_instanced_surface_samples && i > 0) {
      instance.material_offset = materials_.size();
      for (const int slot : IndexRange(material_slot_count)) {
        materials_.append(materials_[material_base + slot]);
        if (dump_mats) {
          material_names_.append(material_names_[material_base + slot]);
          material_is_fallback_.append(material_is_fallback_[material_base + slot]);
        }
      }
    }
    instances_.append(instance);
    if ((enabled_ || scene_only_) && has_surface_samples) {
      surface_object_map_.add_overwrite(
          history_key, SyncedSurfaceObject{geom_key, instance.material_offset});
    }

    if (enabled_ && !light_slots.is_empty()) {
      MeshLightInstance mli;
      mli.instance_id = instance_id;
      mli.visible_volume = (ob->visibility_flag & OB_HIDE_VOLUME_SCATTER) == 0;
      mli.slots = light_slots;
      mli.excluded_shadow_sets = uint2(uint(excl_sl), uint(excl_sl >> 32));
      mli.excluded_light_sets = uint2(uint(excl_ll), uint(excl_ll >> 32));
      mesh_light_instances_.append(std::move(mli));
    }
  }
}

bool PathTracingModule::curves_sync(const draw::ObjectRef &ob_ref,
                                    const HairParticleInfo *hair_particle)
{
  if (geometry_upload_failed_) {
    return false;
  }
  if (!scene_only_ &&
      (!enabled_ || !(path_tracing_features(inst_.scene->eevee) & PATHTRACING_EEVEE_FEATURE_HAIR)))
  {
    return false;
  }
  if (skip_sync_) {
    return true;
  }
  if (incremental_transform_sync_) {
    const int replay_idx = incremental_replay_curves_.size();
    IncrementalReplayCurves item;
    if (hair_particle != nullptr) {
      item.md = &hair_particle->md;
      item.psys = &hair_particle->psys;
      item.recalc_flags = hair_particle->recalc_flags;
      item.sub_key = hair_particle->sub_key;
      item.has_hair_particle = true;
    }
    incremental_replay_curves_.append(item);
    defer_sync(ob_ref, ReplayKind::Curves, replay_idx);
    incremental_aborted_ = true;
    return true;
  }
  Object *ob = ob_ref.object;
  const Curves *curves_id = nullptr;
  std::optional<bke::CurvesGeometry> particle_curves;
  if (hair_particle) {
    particle_curves.emplace(draw::hair_particle_curves(
        *inst_.scene, ob, &hair_particle->psys, &hair_particle->md));
    if (particle_curves->curves_num() == 0) {
      return true;
    }
  }
  else {
    curves_id = (ob->runtime && ob->runtime->geometry_set_eval) ?
                    ob->runtime->geometry_set_eval->get_curves() :
                    id_cast<const Curves *>(ob->data);
    if (curves_id == nullptr) {
      return false;
    }
  }
  const bke::CurvesGeometry &cg = particle_curves ? *particle_curves : curves_id->geometry.wrap();
  const Span<float3> positions = cg.positions();
  if (positions.size() < 2 || cg.curves_num() <= 0) {
    return false;
  }
  const OffsetIndices points_by_curve = cg.evaluated_points_by_curve();

  /* 统计总线段数（64-bit 防溢出），并按单物体/全场景三角形预算自适应选择单/双十字带与确定性抽稀。 */
  int64_t total_seg_count = 0;
  int64_t valid_curve_count = 0;
  for (const int ci : cg.curves_range()) {
    const int n = points_by_curve[ci].size();
    if (n >= 2) {
      total_seg_count += int64_t(n - 1);
      valid_curve_count++;
    }
  }
  if (total_seg_count <= 0 || valid_curve_count <= 0) {
    return false;
  }
  constexpr int64_t kMaxCurveTrisPerObject = 4'000'000;
  constexpr int64_t kMaxCurveTrisPerScene = 8'000'000;
  const int64_t obj_tri_budget = std::min(
      kMaxCurveTrisPerObject, std::max<int64_t>(0, kMaxCurveTrisPerScene - sync_curve_triangles_));
  if (obj_tri_budget < 2) {
    std::fprintf(stderr,
                 "EEVEE PT Curves: scene budget (%lld tris) exhausted; skipping '%s' (%lld segs).\n",
                 static_cast<long long>(kMaxCurveTrisPerScene),
                 ob->id.name + 2,
                 static_cast<long long>(total_seg_count));
    return false;
  }

  auto pt_float_to_half_bits = [](float f) -> uint32_t {
    uint32_t x = std::bit_cast<uint32_t>(f);
    uint32_t sign = (x >> 16u) & 0x8000u;
    int32_t exp = int32_t((x >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFu;
    if (exp <= 0) {
      if (exp < -10) {
        return sign;
      }
      mant = (mant | 0x00800000u) >> (1 - exp);
      return sign | (mant >> 13u);
    }
    if (exp >= 31) {
      return sign | 0x7BFFu;
    }
    return sign | (uint32_t(exp) << 10u) | (mant >> 13u);
  };

  /* 屏幕空间发丝 LOD：计算中位半径在当前相机距离下的像素宽度。 */
  const VArray<float> radius = cg.radius();
  const float4x4 &object_to_world = ob_ref.object_to_world(0);
  const float object_scale = math::reduce_max(math::to_scale(object_to_world));
  const float median_r = radius[positions.size() / 2] * object_scale;
  const float3 ob_pos = object_to_world.location();
  const CameraData &cam = inst_.camera.data_get();
  const float cam_dist = std::max(math::length(ob_pos - cam.viewinv.location()), 0.1f);
  const float focal_px = std::max(float(inst_.film.render_extent_original_get().x) * 0.5f *
                                      fabsf(cam.winmat[0][0]),
                                  100.0f);
  const float px_width = median_r * focal_px / cam_dist;
  /* Limit subpixel tessellation error independently of the physical strand width. */
  const float pixel_size = cam_dist / (focal_px * std::max(object_scale, 1e-8f));
  const float pixel_tolerance = (inst_.is_viewport() ? 0.05f : 0.025f) * pixel_size;
  /* In final renders keep all strands that fit the triangle budget. Camera-dependent
   * thinning changes strand coverage and shadow density between animation frames. */
  const double lod_keep_ratio = (inst_.is_viewport() && px_width < 0.25f) ?
                                    std::clamp(double(px_width) / 0.25, 0.25, 1.0) :
                                    1.0;

  const OffsetIndices control_points = cg.points_by_curve();
  const VArray<int8_t> types = cg.curve_types();
  const std::optional<float> uniform_radius = radius.get_if_single();
  auto eval_and_simplify_curve = [&](const int ci,
                                     Vector<float3, 64> &pos,
                                     Vector<float, 64> &radii,
                                     Vector<int, 32> &kept_pts) {
    const IndexRange pts(points_by_curve[ci].size());
    const IndexRange src = control_points[ci];
    pos.resize(pts.size());
    if (types[ci] == CURVE_TYPE_BEZIER) {
      bke::curves::bezier::calculate_evaluated_positions(
          positions.slice(src),
          cg.handle_positions_left()->slice(src),
          cg.handle_positions_right()->slice(src),
          cg.bezier_evaluated_offsets_for_curve(ci),
          pos.as_mutable_span());
    }
    else {
      cg.interpolate_to_evaluated(ci, positions.slice(src), pos.as_mutable_span());
    }
    radii.resize(pts.size());
    if (uniform_radius) {
      radii.fill(*uniform_radius);
    }
    else {
      cg.interpolate_to_evaluated(
          ci, radius.get_internal_span().slice(src), radii.as_mutable_span());
    }
    kept_pts.clear();
    kept_pts.append(pts[0]);
    if (pts.size() > 3) {
      for (int k = 1; k + 1 < pts.size(); k++) {
        const float3 &p_prev = pos[kept_pts.last()];
        const float3 &p_cur = pos[pts[k]];
        const float3 &p_next = pos[pts[k + 1]];
        const float3 seg = p_next - p_prev;
        const float seg_len_sq = math::length_squared(seg);
        const float tolerance = std::max(0.08f * radii[pts[k]], pixel_tolerance);
        if (seg_len_sq > 1e-10f) {
          const float t_proj = std::clamp(math::dot(p_cur - p_prev, seg) / seg_len_sq, 0.0f, 1.0f);
          const float dist_sq = math::length_squared(p_cur - (p_prev + seg * t_proj));
          const float interpolated_radius = math::interpolate(
              radii[kept_pts.last()], radii[pts[k + 1]], t_proj);
          if (dist_sq < tolerance * tolerance &&
              std::abs(interpolated_radius - radii[pts[k]]) < tolerance)
          {
            continue;
          }
        }
        kept_pts.append(pts[k]);
      }
    }
    else {
      for (int k = 1; k + 1 < pts.size(); k++) {
        kept_pts.append(pts[k]);
      }
    }
    kept_pts.append(pts[pts.size() - 1]);
  };

  /* Estimate post-simplification segment density BEFORE thinning strands so highly-subdivided
   * straight/long curves (e.g. fur) are not aggressively deleted while using <1% of budget. */
  double est_simp_ratio = 1.0;
  int64_t est_total_segs = total_seg_count;
  if (double(total_seg_count) * lod_keep_ratio * 4.0 > double(obj_tri_budget)) {
    cg.ensure_can_interpolate_to_evaluated();
    Vector<float3, 64> probe_pos;
    Vector<float, 64> probe_radii;
    Vector<int, 32> probe_kept;
    constexpr int kMaxProbeCurves = 256;
    const int curves_num = cg.curves_num();
    const int probe_count = std::min(curves_num, kMaxProbeCurves);
    int64_t probe_raw_segs = 0;
    int64_t probe_simp_segs = 0;
    for (int pi = 0; pi < probe_count; pi++) {
      const int ci = int((int64_t(pi) * int64_t(curves_num)) / int64_t(probe_count));
      const int n = points_by_curve[ci].size();
      if (n < 2) {
        continue;
      }
      eval_and_simplify_curve(ci, probe_pos, probe_radii, probe_kept);
      probe_raw_segs += int64_t(n - 1);
      probe_simp_segs += std::max<int64_t>(1, int64_t(probe_kept.size()) - 1);
    }
    if (probe_raw_segs > 0) {
      /* Include a 15% headroom factor so spatially hashed selection fits the triangle budget. */
      est_simp_ratio = std::clamp(
          (double(probe_simp_segs) / double(probe_raw_segs)) * 1.15, 0.01, 1.0);
      est_total_segs = std::max<int64_t>(
          valid_curve_count, int64_t(std::ceil(double(total_seg_count) * est_simp_ratio)));
    }
  }

  const int planes = (est_total_segs * 4 <= obj_tri_budget) ? 2 : 1;
  double keep_ratio = lod_keep_ratio;
  if (double(est_total_segs) * keep_ratio * double(planes * 2) > double(obj_tri_budget)) {
    keep_ratio = std::clamp(
        double(obj_tri_budget) / double(est_total_segs * int64_t(planes * 2)), 1e-4, 1.0);
  }

  auto curve_selected = [&](int ci) -> bool {
    if (keep_ratio >= 0.999999) {
      return true;
    }
    uint32_t h = uint32_t(ci) * 2654435761u;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    h *= 0x846ca68bu;
    h ^= h >> 16u;
    return (double(h) / 4294967296.0) < keep_ratio;
  };

  int64_t selected_raw_segs = 0;
  Vector<int> selected_curves;
  selected_curves.reserve(size_t(std::min<int64_t>(valid_curve_count, 65536)));
  for (const int ci : cg.curves_range()) {
    const int n = points_by_curve[ci].size();
    if (n < 2 || !curve_selected(ci)) {
      continue;
    }
    selected_raw_segs += int64_t(n - 1);
    selected_curves.append(ci);
  }
  if (selected_curves.is_empty()) {
    for (const int ci : cg.curves_range()) {
      const int n = points_by_curve[ci].size();
      if (n >= 2) {
        selected_curves.append(ci);
        selected_raw_segs = int64_t(n - 1);
        break;
      }
    }
  }
  const int max_segs_budget = int(std::min<int64_t>(obj_tri_budget / int64_t(planes * 2), INT32_MAX / 8));
  if (selected_curves.is_empty() || max_segs_budget < 1) {
    return false;
  }
  const int64_t est_selected_segs = std::min<int64_t>(
      max_segs_budget,
      std::max<int64_t>(selected_curves.size(),
                        int64_t(std::ceil(double(selected_raw_segs) * est_simp_ratio))));
  const int plan_sig = int(
      std::min<int64_t>(int64_t(selected_curves.size()) * 4 + int64_t(planes), INT32_MAX));
  /* Compensate only for strands actually dropped. Dropping collinear segments along a strand
   * does not change strand width; widening only scales with the dropped strand fraction. */
  const double strand_keep = double(selected_curves.size()) / double(valid_curve_count);
  const float radius_scale = float(std::min(1.0 / std::sqrt(std::max(strand_keep, 1e-4)), 4.0));
  const Object *orig_ob = ob->id.orig_id ? reinterpret_cast<const Object *>(ob->id.orig_id) : ob;
  const Curves *orig_curves = (orig_ob->data != nullptr && orig_ob->type == OB_CURVES) ?
                                  id_cast<const Curves *>(orig_ob->data) :
                                  nullptr;
  const bool ob_has_mod = !BLI_listbase_is_empty(&orig_ob->modifiers);
  const uint32_t ob_uid = orig_ob->id.session_uid;
  /* A particle system and its emitter, or two systems on the same emitter, have
   * distinct geometries. The temporary control-point array never becomes a cache key. */
  const void *curve_key = hair_particle ? static_cast<const void *>(&hair_particle->psys) :
                                          static_cast<const void *>(curves_id);
  const void *position_key = positions.data();
  GeometryKey geom_key;
  if (hair_particle) {
    const ParticleSystem &psys = hair_particle->psys;
    position_key = psys.childcache ? psys.childcache : psys.pathcache;
    geom_key = GeometryKey{6u, uint64_t(reinterpret_cast<uintptr_t>(curve_key))};
  }
  else if (ob_ref.is_dupli()) {
    geom_key = (!ob_has_mod && orig_curves != nullptr && curves_id == orig_curves &&
                orig_curves->id.session_uid != 0u) ?
                   GeometryKey{2u, uint64_t(orig_curves->id.session_uid)} :
                   GeometryKey{5u, uint64_t(reinterpret_cast<uintptr_t>(curves_id))};
  }
  else {
    geom_key = (ob_has_mod || orig_curves == nullptr || curves_id != orig_curves) ?
                   (ob_uid != 0u ? GeometryKey{3u, uint64_t(ob_uid)} :
                                   GeometryKey{2u, uint64_t(reinterpret_cast<uintptr_t>(curves_id))}) :
                   GeometryKey{2u,
                               orig_curves->id.session_uid != 0u ?
                                   uint64_t(orig_curves->id.session_uid) :
                                   uint64_t(reinterpret_cast<uintptr_t>(orig_curves))};
  }
  if (const ObjectGeometry *existing = geometry_.lookup_ptr(geom_key);
      existing != nullptr && existing->last_used_sync == sync_id_ && existing->curve_key != curve_key)
  {
    geom_key = GeometryKey{5u, uint64_t(reinterpret_cast<uintptr_t>(curves_id))};
  }
  ObjectGeometry &geometry = geometry_.lookup_or_add(geom_key, ObjectGeometry{});
  const bool first_use = geometry.last_used_sync != sync_id_;
  const bool geometry_dirty = first_use && ((inst_.get_recalc_flags(ob_ref) & ID_RECALC_GEOMETRY) ||
                                             (hair_particle && hair_particle->recalc_flags));
  if (geometry_dirty || geometry.curve_key != curve_key || geometry.positions != position_key ||
      geometry.planned_curve_tri_count != plan_sig || geometry.cached_tri_count <= 0 ||
      !geometry.blas)
  {
    const bool promote_to_dynamic = geometry.blas && !geometry.blas_allow_update &&
                                    geometry.planned_curve_tri_count == plan_sig;
    if (geometry.planned_curve_tri_count != plan_sig || geometry.cached_tri_count <= 0 ||
        !geometry.blas || promote_to_dynamic)
    {
      if (geometry.blas) {
        retired_geometry_.append({std::move(geometry.blas), 4});
      }
      geometry = ObjectGeometry{};
      geometry.blas_allow_update = promote_to_dynamic;
      curve_segs_layout_dirty_ = true;
    }
    geometry.curve_key = curve_key;
    geometry.positions = position_key;
    geometry.geometry_update_sync = sync_id_;

    Vector<float3> verts_vec;
    Vector<uint32_t> indices_vec;
    Vector<int, 0> curve_point_counts;
    try {
      if (geometry.blas_allow_update) {
        curve_point_counts.reserve(selected_curves.size());
      }
      const int64_t reserve_segs = std::min<int64_t>(est_selected_segs, max_segs_budget);
      const int64_t reserve_verts = std::min<int64_t>(
          (reserve_segs + selected_curves.size()) * 2 * int64_t(planes), INT32_MAX / 4);
      verts_vec.reserve(size_t(reserve_verts));
      indices_vec.reserve(size_t(reserve_segs) * size_t(planes * 2) * 3u);
      geometry.local_primitives.clear_and_shrink();
      geometry.local_tri_aux.clear_and_shrink();
      geometry.local_curve_segs.clear();
      geometry.local_curve_segs.reserve(size_t(reserve_segs));
    }
    catch (const std::bad_alloc &) {
      std::fprintf(stderr,
                   "EEVEE PT Curves: out of memory allocating '%s' (%lld est segs); skipped.\n",
                   ob->id.name + 2,
                   static_cast<long long>(est_selected_segs));
      geometry.local_curve_segs.clear_and_shrink();
      return false;
    }

    const bke::AttributeAccessor attrs = cg.attributes();
    bke::AttributeReader<float2> curve_uvs = attrs.lookup<float2>(
        "surface_uv_coordinate", bke::AttrDomain::Curve);
    if (!curve_uvs) {
      curve_uvs = attrs.lookup<float2>("UVMap", bke::AttrDomain::Curve);
    }
    const bool has_curve_uv = bool(curve_uvs);

    float3 lmin(1e30f), lmax(-1e30f);
    Vector<int, 32> kept_pts;
    /* Evaluate only the strands that fit the budget. Building the full evaluated position
     * cache and radius array first can cost gigabytes even for a small selected subset. */
    cg.ensure_can_interpolate_to_evaluated();
    Vector<float3, 64> pos;
    Vector<float, 64> radii;
    try {
      for (const int ci : selected_curves) {
        const int remain_segs = max_segs_budget - int(geometry.local_curve_segs.size());
        if (remain_segs < 1 || points_by_curve[ci].size() < 2) {
          break;
        }
        eval_and_simplify_curve(ci, pos, radii, kept_pts);
        const int max_pts = std::min<int>(int(kept_pts.size()), remain_segs + 1);
        if (max_pts < 2 ||
            int64_t(verts_vec.size()) + int64_t(max_pts) * 2 * int64_t(planes) > INT32_MAX)
        {
          break;
        }

        if (geometry.blas_allow_update) {
          curve_point_counts.append(max_pts);
        }

        /* Deterministic golden-angle twist for single-plane ribbons so dense fur stays volumetric. */
        const float curve_ang = float(ci) * 2.39996323f;
        const float ca = cosf(curve_ang);
        const float sa = sinf(curve_ang);
        int base_v[2] = {0, 0};
        for (int s = 0; s < planes; s++) {
          base_v[s] = int(verts_vec.size());
          for (int k = 0; k < max_pts; k++) {
            const int i_cur = kept_pts[k];
            const int i_prev = kept_pts[std::max(0, k - 1)];
            const int i_next = kept_pts[std::min(max_pts - 1, k + 1)];
            const float3 p = pos[i_cur];
            const float3 dir = pos[i_next] - pos[i_prev];
            const float len = math::length(dir);
            const float3 tang = (len > 1e-6f) ? (dir / len) : float3(0.0f, 0.0f, 1.0f);
            const float3 up = fabsf(tang.z) < 0.99f ? float3(0.0f, 0.0f, 1.0f) :
                                                      float3(1.0f, 0.0f, 0.0f);
            const float3 ax = math::normalize(math::cross(up, tang));
            const float3 ay = math::cross(tang, ax);
            const float3 side = (planes == 2) ? ((s == 0) ? ax : ay) : (ax * ca + ay * sa);
            const float r = std::max(radii[i_cur], 0.0f) * radius_scale;
            const float3 q0 = p - side * r;
            const float3 q1 = p + side * r;
            verts_vec.append(q0);
            verts_vec.append(q1);
            lmin = math::min(lmin, math::min(q0, q1));
            lmax = math::max(lmax, math::max(q0, q1));
          }
        }
        /* 严格按段序发射三角形：1-plane 每段 2 三角，2-plane 每段 4 三角，
         * 令 shader 可直接用 prim_idx >> 1 或 prim_idx >> 2 O(1) 索引 CurveSegRecord！ */
        const float inv_pts = 1.0f / float(std::max(max_pts - 1, 1));
        const float2 cuv = has_curve_uv ? curve_uvs.varray[ci] : float2(0.0f);
        for (int k = 0; k + 1 < max_pts; k++) {
          const int i0 = kept_pts[k];
          const int i1 = kept_pts[k + 1];
          const float3 dir = pos[i1] - pos[i0];
          const float len = math::length(dir);
          const float3 tang = (len > 1e-6f) ? (dir / len) : float3(0.0f, 0.0f, 1.0f);
          const float r0 = std::max(radii[i0], 0.0f) * radius_scale;
          const float u0 = float(k) * inv_pts;
          const float u1 = float(k + 1) * inv_pts;
          CurveSegRecord cs = {};
          cs.tangent_packed = pt_pack_oct_normal_snorm16x2(tang);
          if (has_curve_uv) {
            cs.uv_packed = pt_float_to_half_bits(cuv.x) | (pt_float_to_half_bits(cuv.y) << 16u);
            cs.flags_radius = pt_float_to_half_bits(r0) | (1u << 16u);
          }
          else {
            cs.uv_packed = pt_float_to_half_bits(u0) | (pt_float_to_half_bits(u1) << 16u);
            cs.flags_radius = pt_float_to_half_bits(r0);
          }
          cs.material_id = 0u;
          geometry.local_curve_segs.append(cs);
          for (int s = 0; s < planes; s++) {
            const uint32_t v0 = uint32_t(base_v[s] + k * 2 + 0);
            const uint32_t v1 = uint32_t(base_v[s] + k * 2 + 1);
            const uint32_t v2 = uint32_t(base_v[s] + (k + 1) * 2 + 0);
            const uint32_t v3 = uint32_t(base_v[s] + (k + 1) * 2 + 1);
            indices_vec.append(v0);
            indices_vec.append(v1);
            indices_vec.append(v3);
            indices_vec.append(v0);
            indices_vec.append(v3);
            indices_vec.append(v2);
          }
        }
      }
    }
    catch (const std::bad_alloc &) {
      std::fprintf(stderr,
                   "EEVEE PT Curves: out of memory building '%s'; skipped.\n",
                   ob->id.name + 2);
      geometry.local_curve_segs.clear_and_shrink();
      return false;
    }
    const int actual_tris = int(indices_vec.size() / 3u);
    const int actual_segs = int(geometry.local_curve_segs.size());
    const int actual_verts = int(verts_vec.size());
    if (actual_tris <= 0 || actual_segs <= 0 || actual_verts <= 0) {
      geometry.local_curve_segs.clear_and_shrink();
      return false;
    }
    gpu::VertBufPtr vertices;
    try {
      const GPUVertFormat format = GPU_vertformat_from_attribute(
          "pos", gpu::VertAttrType::SFLOAT_32_32_32);
      vertices = gpu::VertBufPtr(GPU_vertbuf_create_with_format(format));
      vertices->allocate(actual_verts);
    }
    catch (const std::bad_alloc &) {
      std::fprintf(stderr,
                   "EEVEE PT Curves: out of memory allocating VertBuf for '%s' (%d verts); skipped.\n",
                   ob->id.name + 2,
                   actual_verts);
      geometry.local_curve_segs.clear_and_shrink();
      return false;
    }
    MutableSpan<float3> verts = vertices->data<float3>();
    if (verts.data() == nullptr) {
      std::fprintf(stderr,
                   "EEVEE PT Curves: null vertex buffer allocation for '%s' (%d tris); skipped.\n",
                   ob->id.name + 2,
                   actual_tris);
      geometry.local_curve_segs.clear_and_shrink();
      return false;
    }
    std::memcpy(verts.data(), verts_vec.data(), size_t(actual_verts) * sizeof(float3));
    verts_vec.clear_and_shrink();
    geometry.local_min = lmin;
    geometry.local_max = lmax;
    gpu::IndexBufPtr ibuf(GPU_indexbuf_build_from_memory(GPU_PRIM_TRIS,
                                                        indices_vec.data(),
                                                        int32_t(actual_tris),
                                                        0,
                                                        int32_t(actual_verts - 1),
                                                        false));
    /* Vulkan UPDATE requires identical indices. Simplification can move a ribbon boundary
     * without changing the total triangle count. */
    if (geometry.blas && (geometry.cached_tri_count != actual_tris ||
                          geometry.curve_point_counts != curve_point_counts))
    {
      retired_geometry_.append({std::move(geometry.blas), 4});
      geometry.blas.reset();
    }
    if (!geometry.upload_indexed_triangles(*ibuf, *vertices, actual_tris, geometry.blas_allow_update)) {
      reject_geometry(geometry);
      return false;
    }
    geometry.curve_point_counts = std::move(curve_point_counts);
    geometry.planned_curve_tri_count = plan_sig;
    if (planes == 1 || keep_ratio < 0.999999) {
      std::fprintf(stderr,
                   "EEVEE PT Curves: object '%s' (%lld raw -> %lld est segs) built %d actual tris "
                   "(planes=%d, keep=%.3f, radius_scale=%.2fx).\n",
                   ob->id.name + 2,
                   static_cast<long long>(total_seg_count),
                   static_cast<long long>(est_total_segs),
                   actual_tris,
                   planes,
                   keep_ratio,
                   radius_scale);
    }
    geometry.is_curves = true;
    geometry.is_two_plane_curves = (planes == 2);
    geometry.cpu_data_released = false;
    geometry.curve_segs_dirty = true;
    curve_segs_dirty_ = true;
    if (!geometry.has_gpu_offset || geometry.gpu_curve_seg_count != actual_segs) {
      curve_segs_layout_dirty_ = true;
    }
  }
  else {
    if (!geometry.has_gpu_offset ||
        geometry.gpu_curve_seg_count != int(geometry.local_curve_segs.size()))
    {
      curve_segs_layout_dirty_ = true;
      curve_segs_dirty_ = true;
    }
    else if (geometry.curve_segs_dirty) {
      curve_segs_dirty_ = true;
    }
  }
  sync_curve_triangles_ += geometry.cached_tri_count;

  geometry.curve_key = curve_key;
  geometry.last_used_sync = sync_id_;
  if (first_use) {
    active_meshes_.append(geom_key);
  }

  const uint mat_base = materials_.size();
  MaterialRecord mrec = {};
  mrec.tex_tint = float4(1.0f, 1.0f, 1.0f, 1.0f);
  mrec.tex_uv_st = float4(1.0f, 1.0f, 0.0f, 0.0f);
  mrec.tex_indices0 = int4(-1, -1, -1, -1);
  mrec.tex_indices1 = int4(-1, -1, -1, 0);
  const int material_slot = hair_particle ? hair_particle->psys.part->omat : 1;
  const blender::Material *mat = inst_.materials.material_override ?
                                     inst_.materials.material_override :
                                     BKE_object_material_get_eval(ob, material_slot);
  if (mat) {
    ExtractedMaterial em;
    em.base_color = float4(mat->r, mat->g, mat->b, 1.0f);
    em.roughness = mat->roughness;
    bool has_ray_surface = false;
    if (mat->nodetree) {
      const bNodeSocket *from_socket = nullptr;
      if (const bNode *sn = surface_shader_node(
              *mat->nodetree,
              SH_NODE_OUTPUT_MATERIAL,
              &has_ray_surface,
              &from_socket,
              inst_.materials.node_tree_info_get(mat).pt_output_override))
      {
        extract_surface_node(sn, em, image_avg_cache_, 0, {}, from_socket);
      }
      else {
        set_unconnected_black(em);
      }
    }
    if (em.is_unlit) {
      mrec.flags |= PT_MAT_FLAG_UNLIT;
    }
    if (appearance_only(*mat, em, has_ray_surface)) {
      mrec.flags |= PT_MAT_FLAG_APPEARANCE_ONLY;
    }
    mrec.flags |= em.glossy_flags;
    mrec.base_color = em.base_color;
    mrec.params = float4(em.roughness, em.metallic, em.transmission, em.ior);
    mrec.emission = float4(em.emission, 0.0f);
    mrec.extra_params = float4(0.0f, 0.03f, em.specular_ior_level, 1.0f);
    if (em.chiang_weight > 0.0f) {
      mrec.flags |= PT_MAT_FLAG_IS_HAIR;
      mrec.emission.w = em.chiang_weight;
      mrec.extra_params.y = em.radial_roughness;
    }
    if (em.base_color_tex.image != nullptr) {
      MatTexSlotEntry entry;
      entry.image = em.base_color_tex.image;
      if (em.base_color_tex.has_iuser) {
        ImageUser resolved = em.base_color_tex.iuser;
        BKE_image_user_frame_calc(
            const_cast<blender::Image *>(entry.image), &resolved, inst_.scene->r.cfra);
        entry.iuser = resolved;
        entry.has_iuser = true;
        entry.framenr = resolved.framenr;
      }
      if (ELEM(entry.image->source, IMA_SRC_SEQUENCE, IMA_SRC_MOVIE)) {
        has_animated_image_tex_ = true;
      }
      const ImageAvgKey key{entry.image, entry.framenr};
      int slot = -1;
      if (int *existing = mat_tex_slices_.lookup_ptr(key)) {
        slot = *existing;
      }
      else if (mat_tex_list_.size() < 256) {
        slot = int(mat_tex_list_.size());
        mat_tex_slices_.add_new(key, slot);
        mat_tex_list_.append(entry);
        mat_textures_dirty_ = true;
      }
      if (slot >= 0) {
        mrec.tex_indices0.x = slot;
        mrec.tex_indices1.w = em.texture_channels();
        mrec.tex_uv_st = float4(em.base_color_tex.uv_scale, em.base_color_tex.uv_offset);
        mrec.tex_uv_rot = em.base_color_tex.uv_rot;
        if (em.base_color_resolved) {
          const float4 avg = image_average_linear_color(
              const_cast<blender::Image *>(em.base_color_tex.image),
              em.base_color_tex.has_iuser ? &em.base_color_tex.iuser : nullptr,
              image_avg_cache_);
          mrec.tex_tint.x = std::clamp(em.base_color.x / std::max(avg.x, 1e-3f), 0.1f, 3.0f);
          mrec.tex_tint.y = std::clamp(em.base_color.y / std::max(avg.y, 1e-3f), 0.1f, 3.0f);
          mrec.tex_tint.z = std::clamp(em.base_color.z / std::max(avg.z, 1e-3f), 0.1f, 3.0f);
        }
      }
    }
  }
  else {
    mrec.base_color = float4(0.18f, 0.12f, 0.08f, 1.0f);
    mrec.params = float4(0.35f, 0.0f, 0.0f, 1.5f);
    mrec.extra_params = float4(0.0f, 0.03f, 0.5f, 1.0f);
  }
  mrec.specular_tint = float4(1.0f, 1.0f, 1.0f, 0.0f);
  mrec.coat_tint = float4(1.0f, 1.0f, 1.0f, 1.5f);
  mrec.sheen_params = float4(1.0f, 1.0f, 1.0f, 0.0f);
  mrec.sss_params = float4(1.0f, 0.2f, 0.1f, 0.0f);
  mrec.film_params = float4(0.0f, 1.33f, 0.5f, 0.0f);
  mrec.volume_params = float4(1.0f, 1.0f, 1.0f, 1e6f);
  mrec.flags |= 14u << PT_MAT_NESTED_SHIFT;
  materials_.append(mrec);
  if (std::getenv("EEVEE_PT_DUMP_MATERIALS") != nullptr) {
    material_names_.append(mat ? (mat->id.name + 2) : "<hair>");
    material_is_fallback_.append(0);
  }

  for (int i = 0; i < ob_ref.instances_count(); i++) {
    const uint instance_id = instances_.size();
    if (instance_id >= (1u << 24u)) {
      break;
    }
    const float4x4 o2w = ob_ref.object_to_world(i);
    const draw::ObjectKey hkey(ob_ref, i);
    const float4x4 *prev_tf = history_.prev_object_to_world.lookup_ptr(hkey);
    const float4x4 prev_o2w = prev_tf ? *prev_tf : o2w;
    if (prev_o2w != o2w) {
      has_moving_instance_ = true;
    }
    current_object_to_world_.add_overwrite(hkey, o2w);
    const uint vis_mask = ray_visibility_mask(*ob, false);
    instance_meshes_.append(geom_key);
    InstanceRecord irec = {};
    irec.object_to_world = o2w;
    irec.prev_object_to_world = prev_o2w;
    irec.primitive_offset = geometry.curve_seg_offset;
    irec.primitive_count = uint(geometry.gpu_curve_seg_count);
    irec.object_id = ob->index + 1;
    irec.visibility_mask = (vis_mask & 0xFFu) | PT_INST_FLAG_CURVES |
                           (geometry.is_two_plane_curves ? PT_INST_FLAG_CURVES_2PLANE : 0u);
    irec.flags = (ob->visibility_flag & OB_HIDE_SHADOW) ? 0xFFFFFFFFu : 0u;
    const LightLinking *ll = ob_ref.light_linking();
    const uint world_off = (ll != nullptr && ll->runtime.world_environment_disabled != 0) ? 1u : 0u;
    const uint recv_ls = uint(ob_ref.get_receiver_light_set()) & 0xFFu;
    const uint blocker_ss = uint(ob_ref.get_blocker_shadow_set()) & 0xFFu;
    irec.blocker_shadow_set = blocker_ss | (recv_ls << 8u) | (world_off << 16u);
    const uint64_t excl_ll = ~ob_ref.get_light_set_membership();
    irec.emissive_excluded_light_sets = uint2(uint(excl_ll), uint(excl_ll >> 32));
    if (recv_ls != 0u || world_off != 0u || excl_ll != 0u) {
      has_light_linking_ = true;
    }
    instance_object_keys_.append(hkey);
    instance_base_vis_masks_.append(irec.visibility_mask);
    irec.material_offset = mat_base;
    instances_.append(irec);
  }
  return true;
}

namespace {

struct LightCone {
  float3 axis = float3(0.0f, 0.0f, 1.0f);
  float theta_o = float(M_PI);
  float theta_e = float(M_PI);
  bool valid = false;
};

LightCone merge_light_cone(const LightCone &a, const LightCone &b)
{
  if (!a.valid) {
    return b;
  }
  if (!b.valid) {
    return a;
  }
  const float max_te = std::max(a.theta_e, b.theta_e);
  if (a.theta_o >= float(M_PI) - 1e-5f || b.theta_o >= float(M_PI) - 1e-5f) {
    return LightCone{float3(0.0f, 0.0f, 1.0f), float(M_PI), max_te, true};
  }
  const LightCone &c1 = (a.theta_o >= b.theta_o) ? a : b;
  const LightCone &c2 = (a.theta_o >= b.theta_o) ? b : a;
  const float cos_d = std::clamp(math::dot(c1.axis, c2.axis), -1.0f, 1.0f);
  const float theta_d = acosf(cos_d);
  if (std::min(theta_d + c2.theta_o, float(M_PI)) <= c1.theta_o) {
    return LightCone{c1.axis, c1.theta_o, max_te, true};
  }
  const float theta_o = (c1.theta_o + theta_d + c2.theta_o) * 0.5f;
  if (theta_o >= float(M_PI) - 1e-5f) {
    return LightCone{float3(0.0f, 0.0f, 1.0f), float(M_PI), max_te, true};
  }
  const float theta_r = theta_o - c1.theta_o;
  const float3 perp = c2.axis - cos_d * c1.axis;
  const float perp_len_sq = math::length_squared(perp);
  float3 new_axis = c1.axis;
  if (perp_len_sq > 1e-12f) {
    new_axis = math::normalize(c1.axis * cosf(theta_r) +
                               (perp * (1.0f / sqrtf(perp_len_sq))) * sinf(theta_r));
  }
  else if (cos_d < 0.0f) {
    const float3 ortho = (fabsf(c1.axis.z) < 0.9f) ? float3(0.0f, 0.0f, 1.0f) :
                                                     float3(1.0f, 0.0f, 0.0f);
    const float3 perp_dir = math::normalize(math::cross(c1.axis, ortho));
    new_axis = math::normalize(c1.axis * cosf(theta_r) + perp_dir * sinf(theta_r));
  }
  return LightCone{new_axis, theta_o, max_te, true};
}

float light_cone_measure(const LightCone &c)
{
  const float theta_o = c.theta_o;
  const float theta_w = std::min(theta_o + c.theta_e, float(M_PI));
  return 2.0f * float(M_PI) * (1.0f - cosf(theta_o)) +
         0.5f * float(M_PI) *
             (2.0f * theta_w * sinf(theta_o) - cosf(theta_o - 2.0f * theta_w) -
              2.0f * theta_o * sinf(theta_o) + cosf(theta_o));
}

float box_surface_area(const float3 &bmin, const float3 &bmax)
{
  const float3 e = math::max(bmax - bmin, float3(0.0f));
  return 2.0f * (e.x * e.y + e.y * e.z + e.z * e.x) + 1e-5f;
}

}  // namespace

uint PathTracingModule::build_light_bvh_recursive(MutableSpan<LocalLightBounds> bounds,
                                                 int start,
                                                 int end,
                                                 int depth)
{
  const uint node_idx = uint(light_bvh_nodes_.size());
  light_bvh_nodes_.append(LightBVHNode{});

  float3 bmin(1e30f), bmax(-1e30f), cmin(1e30f), cmax(-1e30f);
  LightCone node_cone;
  float flux_sum = 0.0f;
  for (int i = start; i < end; i++) {
    const LocalLightBounds &b = bounds[i];
    bmin = math::min(bmin, b.bmin);
    bmax = math::max(bmax, b.bmax);
    cmin = math::min(cmin, b.centroid);
    cmax = math::max(cmax, b.centroid);
    node_cone = merge_light_cone(node_cone, LightCone{b.axis, b.theta_o, b.theta_e, true});
    flux_sum += b.flux;
  }

  const int count = end - start;
  LightBVHNode node = {};
  node.bbox_min = float4(bmin, flux_sum);
  node.bbox_max = float4(bmax, cosf(node_cone.theta_e));
  node.cone_axis = float4(node_cone.axis, cosf(node_cone.theta_o));

  constexpr int leaf_cap = 4;
  if (count <= leaf_cap || depth >= PT_LIGHT_BVH_MAX_DEPTH - 1) {
    node.is_leaf = 1u;
    node.left_or_first = uint(light_bvh_indices_.size());
    node.right_or_count = uint(count);
    for (int i = start; i < end; i++) {
      light_bvh_indices_.append(bounds[i].light_index);
    }
    light_bvh_nodes_[node_idx] = node;
    return node_idx;
  }

  const float3 ext = cmax - cmin;
  const float max_ext = std::max(ext.x, std::max(ext.y, ext.z));
  int mid = start + count / 2;

  /* Switch to a balanced median split near the GPU traversal depth cap so degenerate
   * geometric progressions never produce unreachable leaves. */
  if (depth >= PT_LIGHT_BVH_MAX_DEPTH - 8 && count > 8) {
    const int med_axis = (ext.x >= ext.y && ext.x >= ext.z) ? 0 : ((ext.y >= ext.z) ? 1 : 2);
    std::nth_element(bounds.begin() + start,
                     bounds.begin() + mid,
                     bounds.begin() + end,
                     [med_axis](const LocalLightBounds &a, const LocalLightBounds &b) {
                       return a.centroid[med_axis] < b.centroid[med_axis];
                     });
  }
  else {
    /* 8-bin SAOH (Estevez & Kulla 2018) across all 3 axes. */
    constexpr int kBins = 8;
    int best_axis = -1;
    int best_bin = -1;
    float best_cost = FLT_MAX;

    if (max_ext > 1e-5f) {
      struct Bin {
        float3 bmin = float3(1e30f);
        float3 bmax = float3(-1e30f);
        LightCone cone;
        float flux = 0.0f;
        int count = 0;
      };
      for (int axis = 0; axis < 3; axis++) {
        if (ext[axis] <= 1e-5f) {
          continue;
        }
        Bin bins[kBins];
        const float inv_ext = float(kBins) / ext[axis];
        for (int i = start; i < end; i++) {
          const LocalLightBounds &b = bounds[i];
          const int bi = std::clamp(int((b.centroid[axis] - cmin[axis]) * inv_ext), 0, kBins - 1);
          bins[bi].bmin = math::min(bins[bi].bmin, b.bmin);
          bins[bi].bmax = math::max(bins[bi].bmax, b.bmax);
          bins[bi].cone = merge_light_cone(bins[bi].cone,
                                           LightCone{b.axis, b.theta_o, b.theta_e, true});
          bins[bi].flux += b.flux;
          bins[bi].count++;
        }
        float3 lmin[kBins - 1], lmax[kBins - 1], rmin[kBins - 1], rmax[kBins - 1];
        LightCone lcone[kBins - 1], rcone[kBins - 1];
        float lflux[kBins - 1], rflux[kBins - 1];
        int lcnt[kBins - 1], rcnt[kBins - 1];

        float3 cur_min(1e30f), cur_max(-1e30f);
        LightCone cur_cone;
        float cur_flux = 0.0f;
        int cur_cnt = 0;
        for (int i = 0; i < kBins - 1; i++) {
          if (bins[i].count > 0) {
            cur_min = math::min(cur_min, bins[i].bmin);
            cur_max = math::max(cur_max, bins[i].bmax);
            cur_cone = merge_light_cone(cur_cone, bins[i].cone);
            cur_flux += bins[i].flux;
            cur_cnt += bins[i].count;
          }
          lmin[i] = cur_min;
          lmax[i] = cur_max;
          lcone[i] = cur_cone;
          lflux[i] = cur_flux;
          lcnt[i] = cur_cnt;
        }

        cur_min = float3(1e30f);
        cur_max = float3(-1e30f);
        cur_cone = LightCone{};
        cur_flux = 0.0f;
        cur_cnt = 0;
        for (int i = kBins - 1; i >= 1; i--) {
          if (bins[i].count > 0) {
            cur_min = math::min(cur_min, bins[i].bmin);
            cur_max = math::max(cur_max, bins[i].bmax);
            cur_cone = merge_light_cone(cur_cone, bins[i].cone);
            cur_flux += bins[i].flux;
            cur_cnt += bins[i].count;
          }
          rmin[i - 1] = cur_min;
          rmax[i - 1] = cur_max;
          rcone[i - 1] = cur_cone;
          rflux[i - 1] = cur_flux;
          rcnt[i - 1] = cur_cnt;
        }

        const float k_r = max_ext / ext[axis];
        for (int i = 0; i < kBins - 1; i++) {
          if (lcnt[i] == 0 || rcnt[i] == 0) {
            continue;
          }
          const float cost_l = lflux[i] * box_surface_area(lmin[i], lmax[i]) *
                               light_cone_measure(lcone[i]);
          const float cost_r = rflux[i] * box_surface_area(rmin[i], rmax[i]) *
                               light_cone_measure(rcone[i]);
          const float cost = k_r * (cost_l + cost_r);
          if (cost < best_cost) {
            best_cost = cost;
            best_axis = axis;
            best_bin = i + 1;
          }
        }
      }
    }

    if (best_axis >= 0) {
      const float inv_ext = float(kBins) / ext[best_axis];
      auto mid_it = std::partition(bounds.begin() + start,
                                   bounds.begin() + end,
                                   [&](const LocalLightBounds &b) {
                                     const int bi = std::clamp(
                                         int((b.centroid[best_axis] - cmin[best_axis]) * inv_ext),
                                         0,
                                         kBins - 1);
                                     return bi < best_bin;
                                   });
      mid = int(mid_it - bounds.begin());
      if (mid == start || mid == end) {
        mid = start + count / 2;
      }
    }
  }

  node.is_leaf = 0u;
  node.left_or_first = build_light_bvh_recursive(bounds, start, mid, depth + 1);
  node.right_or_count = build_light_bvh_recursive(bounds, mid, end, depth + 1);
  light_bvh_nodes_[node_idx] = node;
  return node_idx;
}

void PathTracingModule::build_light_bvh(Span<LocalLightBounds> mesh_bounds)
{
  light_bvh_nodes_.clear();
  light_bvh_indices_.clear();

  const uint local_unshadowed = uint(local_unshadowed_bounds_.size());
  const uint local_shadowed = uint(local_shadowed_bounds_.size());
  const bool enum_unshadowed = (local_unshadowed <= PT_MAX_ENUM_UNSHADOWED_LIGHTS);
  const bool enum_shadowed = (local_shadowed <= PT_MAX_ENUM_SHADOWED_LIGHTS);

  auto build_subtree = [&](Vector<LocalLightBounds> &src) -> uint {
    if (src.is_empty()) {
      return PT_BVH_ROOT_INVALID;
    }
    return build_light_bvh_recursive(src.as_mutable_span(), 0, int(src.size()));
  };
  auto root_flux = [&](uint root) -> float {
    return (root != PT_BVH_ROOT_INVALID && root < uint(light_bvh_nodes_.size())) ?
               light_bvh_nodes_[root].bbox_min.w :
               0.0f;
  };

  /* Partitioning reorders its input. Reuse scratch space, starting each distinct
   * domain in the same light order so traversal probabilities remain deterministic. */
  Vector<LocalLightBounds> bounds;
  bounds.reserve(local_unshadowed_bounds_.size() + local_shadowed_bounds_.size() +
                 mesh_bounds.size());
  bounds.extend(mesh_bounds);
  const uint root_mesh = build_subtree(bounds);

  uint root_all = root_mesh;
  if (local_unshadowed != 0u || local_shadowed != 0u) {
    bounds.clear();
    bounds.extend(local_unshadowed_bounds_);
    bounds.extend(local_shadowed_bounds_);
    bounds.extend(mesh_bounds);
    root_all = build_subtree(bounds);
  }

  uint root_primary_ris = root_mesh;
  if (!enum_unshadowed && !enum_shadowed) {
    root_primary_ris = root_all;
  }
  else if ((!enum_shadowed && local_unshadowed == 0u) ||
           (!enum_unshadowed && local_shadowed == 0u))
  {
    /* ReGIR uses root identity to select the proposal. Keep the primary root distinct
     * from secondary sampling while sharing the identical children and leaf indices. */
    const LightBVHNode primary = light_bvh_nodes_[root_all];
    root_primary_ris = uint(light_bvh_nodes_.size());
    light_bvh_nodes_.append(primary);
  }
  else if (!enum_shadowed || !enum_unshadowed) {
    bounds.clear();
    bounds.extend(enum_shadowed ? local_unshadowed_bounds_ : local_shadowed_bounds_);
    bounds.extend(mesh_bounds);
    root_primary_ris = build_subtree(bounds);
  }

  const uint root_regir = (root_primary_ris != PT_BVH_ROOT_INVALID && root_primary_ris != root_mesh) ?
                              root_primary_ris :
                              root_all;

  data_buf_.light_bvh_roots = uint4(root_primary_ris, root_all, root_mesh, root_regir);
  data_buf_.light_domain_counts = uint4(
      local_unshadowed, local_shadowed, local_unshadowed + local_shadowed, 0u);
  data_buf_.light_bvh_fluxes = float4(root_flux(root_primary_ris),
                                      root_flux(root_all),
                                      root_flux(root_mesh),
                                      root_flux(root_regir));

  light_bvh_buf_.resize(std::max<size_t>(1, light_bvh_nodes_.size()));
  for (int i = 0; i < light_bvh_nodes_.size(); i++) {
    light_bvh_buf_[i] = light_bvh_nodes_[i];
  }
  if (light_bvh_nodes_.is_empty()) {
    light_bvh_buf_[0] = {};
  }
  light_bvh_buf_.push_update();

  /* 下面按元素逐个写 idx_data[i]（i 到 light_bvh_indices_.size()-1），
   * buffer 必须按元素数分配；原来 /4 只分配 1/4，教室上万自发光三角形时堆溢出，
   * 踩坏 ntdll 堆管理结构 → EXCEPTION_ACCESS_VIOLATION (0x290100002900)。 */
  const size_t idx_count = std::max<size_t>(1, light_bvh_indices_.size());
  light_bvh_indices_buf_.resize(int64_t(idx_count));
  uint *idx_data = light_bvh_indices_buf_.data();
  for (size_t i = 0; i < light_bvh_indices_.size(); i++) {
    idx_data[i] = light_bvh_indices_[i];
  }
  if (light_bvh_indices_.is_empty()) {
    idx_data[0] = 0u;
  }
  light_bvh_indices_buf_.push_update();

  /* 同上：按元素数分配，不能 /4。 */
  const size_t sun_count = std::max<size_t>(1, sun_light_indices_.size());
  sun_light_indices_buf_.resize(int64_t(sun_count));
  uint *sun_data = sun_light_indices_buf_.data();
  for (size_t i = 0; i < sun_light_indices_.size(); i++) {
    sun_data[i] = sun_light_indices_[i];
  }
  if (sun_light_indices_.is_empty()) {
    sun_data[0] = 0u;
  }
  sun_light_indices_buf_.push_update();
}

void PathTracingModule::reject_geometry(ObjectGeometry &geometry)
{
  /* The shadow backend is resolved after object sync, clearing earlier diagnostics.
   * Stop further geometry uploads now and report the failure in end_sync(). */
  geometry_upload_failed_ = true;
  if (geometry.blas) {
    retired_geometry_.append({std::move(geometry.blas), 4});
  }
  geometry = ObjectGeometry{};
}

void PathTracingModule::fail_upload(const char *reason)
{
  /* A partial upload or failed refit must not leave the previous TLAS eligible for
   * reuse. Rebuild its primitive offsets and reject temporal history on retry. */
  if (tlas_) {
    retired_tlas_.append({std::move(tlas_), 4});
  }
  tlas_instances_.clear();
  base_tlas_instances_.clear();
  base_instance_meshes_.clear();
  base_instance_count_ = 0;
  has_shell_instances_ = false;
  last_depsgraph_update_ = 0;
  last_hwrt_scene_signature_ = 0;
  prim_buf_valid_ = false;
  wasted_primitive_tris_ = 0;
  curve_seg_buf_valid_ = false;
  surface_cache_valid_ = false;
  primitive_buf_.discard();
  tri_aux_buf_.discard();
  curve_seg_buf_.discard();
  invalidate_all_temporal_history();
  inst_.raytracing.report_hardware_shadow_error(reason);
}

void PathTracingModule::end_sync()
{
  if (!enabled_ && !scene_only_) {
#ifdef WITH_EEVEE_PT_SER
    if (inst_.raytracing.use_hardware_raycast() &&
        GPU_backend_get_type() == GPU_BACKEND_VULKAN && GPU_ray_query_support() &&
        !inst_.is_light_bake && inst_.scene != nullptr && inst_.view_layer != nullptr &&
        inst_.depsgraph != nullptr)
    {
      scene_only_ = true;
      const uint64_t deg_update = DEG_get_update_count(inst_.depsgraph);
      skip_sync_ = (tlas_ != nullptr) && (last_depsgraph_update_ != 0) &&
                   (deg_update == last_depsgraph_update_) && !has_moving_instance_;
      if (!skip_sync_) {
        last_depsgraph_update_ = deg_update;
        has_moving_instance_ = false;
        has_transparent_shadows_ = false;
        has_shadow_catcher_ = false;
        max_shadow_terminator_cutoff_ = 0.0f;
        sync_id_++;
        image_avg_cache_.defer = inst_.is_viewport() && !inst_.is_viewport_image_render;
        current_object_to_world_.clear();
        instances_.clear();
        active_meshes_.clear();
        instance_meshes_.clear();
        instance_object_keys_.clear();
        instance_base_vis_masks_.clear();
        dupli_proto_slots_.clear();
        dupli_proto_counts_.clear();
        primitives_layout_dirty_ = !prim_buf_valid_;
        primitives_dirty_ = primitives_layout_dirty_;
        mat_cache_hits_ = 0;
        mat_cache_misses_ = 0;
        mat_tex_list_.clear();
        mat_tex_slices_.clear();
        synced_material_cache_.clear();
        materials_.clear();
        MaterialRecord default_material = {};
        default_material.base_color = float4(0.8f, 0.8f, 0.8f, 1.0f);
        default_material.params = float4(0.5f, 0.0f, 0.0f, 1.5f);
        default_material.extra_params = float4(0.0f, 0.03f, 0.5f, 1.0f);
        default_material.specular_tint = float4(1.0f, 1.0f, 1.0f, 0.0f);
        default_material.coat_tint = float4(1.0f, 1.0f, 1.0f, 1.5f);
        default_material.sheen_params = float4(1.0f, 1.0f, 1.0f, 0.0f);
        default_material.sss_params = float4(1.0f, 0.2f, 0.1f, 0.0f);
        default_material.film_params = float4(0.0f, 1.33f, 0.5f, 0.0f);
        default_material.volume_params = float4(1.0f, 1.0f, 1.0f, 1e6f);
        default_material.tex_tint = float4(1.0f, 1.0f, 1.0f, 1.0f);
        default_material.tex_uv_st = float4(1.0f, 1.0f, 0.0f, 0.0f);
        default_material.flags = PT_MAT_FLAG_IS_FALLBACK | (14u << PT_MAT_NESTED_SHIFT);
        default_material.tex_indices0 = int4(-1, -1, -1, -1);
        default_material.tex_indices1 = int4(-1, -1, -1, 0);
        materials_.append(default_material);
        replay_sync();
      }
    }
    else
#endif
    {
      replay_commands_.clear();
      replay_duplis_.clear();
      return;
    }
  }
  ScopedTelemetrySample pt_sync_sample(inst_.telemetry, TelemetryStageId::PTSyncBegin);

  if (incremental_transform_sync_) {
    incremental_transform_sync_ = false;
    const uint64_t inc_hwrt_sig = inst_.sync.hardware_raytrace_scene_signature();
    const bool incremental_ok =
        !incremental_aborted_ && (synced_incremental_instances_ == base_instance_count_) &&
        (inc_hwrt_sig == last_hwrt_scene_signature_);
    if (incremental_ok) {
      if (has_moving_instance_) {
        {
          ScopedTelemetrySample tlas_sample(inst_.telemetry, TelemetryStageId::PTSyncTLAS, "Refit");
          if (!tlas_->build()) {
            fail_upload("failed to refit moving TLAS instances");
            return;
          }
        }
        instance_buf_.push_update();
        if (!surface_batches_.is_empty()) {
          surface_global_dirty_ = true;
        }
        inst_.sampling.reset();
      }
      else if (prev_motion_valid_) {
        instance_buf_.push_update();
      }
      last_depsgraph_update_ = DEG_get_update_count(inst_.depsgraph);
      skip_sync_ = true;
    }
    else {
      begin_full_sync_state(DEG_get_update_count(inst_.depsgraph), false, false);
      skip_sync_ = false;
      replay_sync();
    }
  }
  /* Drop non-owning mesh spans and pass resources only after both replay paths. */
  static_mesh_inputs_.clear();
  replay_commands_.clear();
  replay_duplis_.clear();
  incremental_replay_surfaces_.clear();
  incremental_replay_curves_.clear();

  if (geometry_upload_failed_) {
    fail_upload("failed to build or update geometry BLAS");
    return;
  }
  if (enabled_ && !inst_.pipelines.needs_pt_components) {
    prev_components_tx_.free();
    components_history_valid_ = false;
  }

  /* Sampling::step() clears the reset flag before the draw pass. */
  if (enabled_ && inst_.is_viewport() && inst_.sampling.is_reset()) {
    history_reset_pending_ = true;
  }

  const uint64_t hwrt_sig = inst_.sync.hardware_raytrace_scene_signature();
  if (skip_sync_ && hwrt_sig != last_hwrt_scene_signature_ && tlas_ != nullptr &&
      data_buf_.instance_count > 0u)
  {
    const Span<HardwareRaytraceSceneEntry> hw_entries = inst_.sync.hardware_raytrace_scene_entries();
    const bool use_hw_shadows = inst_.raytracing.use_hardware_shadows();
    const bool use_hw_raycast = inst_.raytracing.use_hardware_raycast();
    Map<draw::ObjectKey, const HardwareRaytraceSceneEntry *> hw_shadow_map;
    Map<draw::ObjectKey, const HardwareRaytraceSceneEntry *> hw_raycast_map;
    hw_shadow_map.reserve(hw_entries.size());
    hw_raycast_map.reserve(hw_entries.size());
    for (const HardwareRaytraceSceneEntry &entry : hw_entries) {
      if (use_hw_shadows && entry.casts_shadow &&
          (entry.shadow_material.flags & GPU_HARDWARE_RAYTRACE_NO_SHADOW) == 0u)
      {
        hw_shadow_map.add(entry.object_key, &entry);
      }
      if (use_hw_raycast && entry.visible_raycast) {
        hw_raycast_map.add(entry.object_key, &entry);
      }
    }
    const int inst_count = std::min<int>(int(data_buf_.instance_count),
                                         int(instance_object_keys_.size()));
    Set<draw::ObjectKey> known_keys;
    known_keys.reserve(inst_count);
    bool any_hidden = false;
    for (int i = 0; i < inst_count; i++) {
      known_keys.add(instance_object_keys_[i]);
      InstanceRecord &ir = instance_buf_[i];
      const uint base_mask = (i < instance_base_vis_masks_.size()) ? instance_base_vis_masks_[i] :
                                                                     ir.visibility_mask;
      uint new_mask = base_mask & ~(PT_RAY_RAYCAST | 0xFFFF0000u);
      if (use_hw_shadows) {
        if (const HardwareRaytraceSceneEntry *const *ep = hw_shadow_map.lookup_ptr(
                instance_object_keys_[i]))
        {
          const HardwareRaytraceSceneEntry &entry = **ep;
          const float term_off = std::clamp(entry.shadow_terminator_geometry_offset, 0.0f, 1.0f);
          new_mask = (new_mask & 0xFFFFu) | (uint(term_off * 65535.0f + 0.5f) << 16u);
          ir.flags = entry.resource_handle.index();
          ir.blocker_shadow_set = (entry.shadow_blocker_set & 0xFFu) |
                                  (ir.blocker_shadow_set & ~0xFFu);
          ir.object_to_world = entry.object_to_world;
          max_shadow_terminator_cutoff_ = std::max(max_shadow_terminator_cutoff_, term_off);
        }
        else {
          new_mask &= ~0x03u;
          ir.flags = 0xFFFFFFFFu;
          any_hidden = true;
        }
      }
      if (use_hw_raycast) {
        if (const HardwareRaytraceSceneEntry *const *rp = hw_raycast_map.lookup_ptr(
                instance_object_keys_[i]))
        {
          new_mask |= PT_RAY_RAYCAST;
          ir._pad_emissive_link.x = (*rp)->resource_handle.index();
          if (!use_hw_shadows || !hw_shadow_map.contains(instance_object_keys_[i])) {
            ir.object_to_world = (*rp)->object_to_world;
          }
        }
        else {
          ir._pad_emissive_link.x = 0xFFFFFFFFu;
        }
      }
      else {
        ir._pad_emissive_link.x = 0xFFFFFFFFu;
      }
      ir.visibility_mask = new_mask;
      tlas_->update_instance({i}, ir.object_to_world, uint8_t(ir.visibility_mask & 0xFFu));
    }
    pt_shadow_has_hidden_ = any_hidden;
    instance_buf_.push_update();
    {
      ScopedTelemetrySample tlas_sample(inst_.telemetry, TelemetryStageId::PTSyncTLAS, "Refit");
      if (!tlas_->build()) {
        fail_upload("failed to refit hardware ray tracing TLAS");
        return;
      }
    }
    last_hwrt_scene_signature_ = hwrt_sig;
    for (const HardwareRaytraceSceneEntry &entry : hw_entries) {
      if ((entry.casts_shadow || entry.visible_raycast) && !known_keys.contains(entry.object_key)) {
        last_depsgraph_update_ = 0;
        break;
      }
    }
  }

  if (!skip_sync_) {
    /* Prune BLAS caches for meshes that are no longer in the scene (e.g. procedural GN). */
    Vector<GeometryKey> unused_meshes;
    for (const auto &item : geometry_.items()) {
      if (item.value.last_used_sync != sync_id_) {
        unused_meshes.append(item.key);
      }
    }
    if (!unused_meshes.is_empty()) {
      int64_t removed_tris = 0;
      for (const GeometryKey &unused_mesh : unused_meshes) {
        if (ObjectGeometry *ug = geometry_.lookup_ptr(unused_mesh)) {
          if (!ug->is_curves && ug->has_gpu_offset) {
            removed_tris += ug->gpu_primitive_count;
          }
          if (ug->blas) {
            retired_geometry_.append({std::move(ug->blas), 4});
          }
        }
        geometry_.remove(unused_mesh);
      }
      wasted_primitive_tris_ += removed_tris;
      /* 仅当失效三角形碎片达到一定比例时才重排整张 primitive_buf_，避免瞬态网格抖动触发全量重建。 */
      if (wasted_primitive_tris_ > std::max<int64_t>(4096, primitive_buf_.size() / 16)) {
        primitives_layout_dirty_ = true;
        primitives_dirty_ = true;
      }
    }

    Vector<uint32_t> unused_materials;
    for (const auto &item : persistent_material_cache_.items()) {
      if (item.value.last_used_sync != sync_id_) {
        unused_materials.append(item.key);
      }
    }
    for (const uint32_t unused_mat : unused_materials) {
      persistent_material_cache_.remove(unused_mat);
    }

    image_avg_cache_.defer = false;
    if (enabled_ && images_pending()) {
      /* No TLAS refit or triangle upload has consumed the deformation yet. Keep both dirty
       * through the next sync even if the mesh pointer and triangle count stay unchanged. */
      if (primitives_dirty_) {
        prim_buf_valid_ = false;
        primitives_layout_dirty_ = true;
        wasted_primitive_tris_ = 0;
      }
      for (blender::Image *image : image_avg_cache_.pending) {
        inst_.manager->add_texture_deferred(image, nullptr, false);
      }
      inst_.materials.queued_textures_count = inst_.manager->deferred_texture_count();
      return;
    }

    /* Retire BLAS scratch, temporary positions and staging before allocating the scene-wide
     * primitive buffers. Never compact two references to the same BLAS independently. */
    VectorSet<gpu::BottomLevelAS *> to_compact;
    for (const auto &item : geometry_.items()) {
      if (item.value.blas && item.value.blas->can_compact()) {
        to_compact.add(item.value.blas.get());
      }
    }
    if (!to_compact.is_empty()) {
      GPU_ray_tracing_blas_compact(to_compact.as_span());
    }

    const bool debug_pt = std::getenv("EEVEE_PT_DEBUG_RESET") != nullptr;
    /* Shadow terminator correction reads primitive normals even for opaque casters.
     * UVs and tangents are only read by alpha/transparent material hits, PT and raycast.
     * Accumulate demand across all instances before assigning offsets to shared geometry. */
    Set<draw::ObjectKey> material_casters;
    for (const HardwareRaytraceSceneEntry &entry : inst_.sync.hardware_raytrace_scene_entries()) {
      if (entry.shadow_alpha.image ||
          (entry.shadow_material.flags &
           (GPU_HARDWARE_RAYTRACE_NO_SHADOW | GPU_HARDWARE_RAYTRACE_SHADOW_BACKFACE_SKIP |
            GPU_HARDWARE_RAYTRACE_SHADOW_FRONTFACE_SKIP)))
      {
        material_casters.add(entry.object_key);
      }
    }
    for (const int i : instances_.index_range()) {
      if ((!enabled_ && (instance_base_vis_masks_[i] & 0x02u)) ||
          material_casters.contains(instance_object_keys_[i]))
      {
        geometry_.lookup(instance_meshes_[i]).needs_tri_aux = true;
      }
    }
    for (const GeometryKey &key : active_meshes_) {
      const ObjectGeometry &geom = geometry_.lookup(key);
      if (!geom.is_curves && (geom.has_tri_aux != geom.needs_tri_aux ||
                              (geom.shares_gpu_records && geom.primitives_dirty)))
      {
        primitives_layout_dirty_ = true;
      }
    }
    auto upload_mesh = [&](ObjectGeometry &geom, bool include_primitives, bool include_aux) {
      const int64_t offset = geom.primitive_offset;
      const int64_t count = geom.local_primitives.size();
      if ((include_primitives &&
           !primitive_buf_.update_sub(offset, count, geom.local_primitives.data())) ||
          (include_aux && geom.needs_tri_aux &&
           !tri_aux_buf_.update_sub(geom.tri_aux_offset, count, geom.local_tri_aux.data())))
      {
        fail_upload("failed to upload mesh geometry to GPU memory");
        return false;
      }
      geom.has_tri_aux = geom.needs_tri_aux;
      geom.primitives_dirty = false;
      geom.tri_aux_dirty = false;
      return true;
    };
    auto upload_curves = [&](ObjectGeometry &geom) {
      if (!curve_seg_buf_.update_sub(
              geom.curve_seg_offset, geom.local_curve_segs.size(), geom.local_curve_segs.data()))
      {
        fail_upload("failed to upload curve segments to GPU memory");
        return false;
      }
      geom.curve_segs_dirty = false;
      return true;
    };
    if (!primitives_layout_dirty_ && primitives_dirty_) {
      if (!prim_buf_valid_) {
        primitives_layout_dirty_ = true;
      }
      else {
        for (const GeometryKey &active_mesh : active_meshes_) {
          const ObjectGeometry &geom = geometry_.lookup(active_mesh);
          if (geom.is_curves) {
            continue;
          }
          if (geom.cpu_data_released) {
            if (!geom.has_gpu_offset ||
                int64_t(geom.primitive_offset) + geom.gpu_primitive_count > primitive_buf_.size())
            {
              primitives_layout_dirty_ = true;
              break;
            }
            continue;
          }
          const int64_t tri_len = geom.local_primitives.size();
          if (geom.local_tri_aux.size() != tri_len || !geom.has_gpu_offset ||
              geom.gpu_primitive_count != int(tri_len) ||
              int64_t(geom.primitive_offset) + tri_len > primitive_buf_.size())
          {
            primitives_layout_dirty_ = true;
            break;
          }
        }
      }
    }

    if (primitives_layout_dirty_ || !prim_buf_valid_) {
      const double upload_start = debug_pt ? BLI_time_now_seconds() : 0.0;
      int64_t count = 0;
      int64_t aux_count = 0;
      int64_t input_count = 0;
      int64_t input_aux_count = 0;
      /* Evaluated meshes may differ in geometry, materials or attributes while still
       * producing identical shader records. Share immutable byte ranges only, leaving
       * BLAS, raycast attributes, lights and instance material tables independent. */
      struct RecordKey {
        Span<unsigned char> bytes;
        uint64_t hash() const
        {
          /* Only sample to find candidates. Always compare every byte on a match. */
          const int64_t len = bytes.size();
          const int64_t sample = std::min<int64_t>(len, 64);
          return get_default_hash(len,
                                  BLI_hash_mm3(bytes.data(), sample, 0u),
                                  BLI_hash_mm3(bytes.data() + len - sample, sample, 0u));
        }
        bool operator==(const RecordKey &other) const
        {
          return bytes.size() == other.bytes.size() &&
                 std::memcmp(bytes.data(), other.bytes.data(), bytes.size()) == 0;
        }
      };
      struct RecordRange {
        ObjectGeometry *owner;
        uint offset;
      };
      Map<RecordKey, RecordRange> prim_ranges;
      Map<RecordKey, RecordRange> aux_ranges;
      auto assign_range = [](Map<RecordKey, RecordRange> &ranges,
                             ObjectGeometry &geom,
                             Span<unsigned char> bytes,
                             int64_t &total) -> uint {
        const uint offset = uint(total);
        if (!geom.blas_allow_update) {
          const RecordRange &range = ranges.lookup_or_add(RecordKey{bytes},
                                                          RecordRange{&geom, offset});
          if (range.owner != &geom) {
            range.owner->shares_gpu_records = true;
            geom.shares_gpu_records = true;
            return range.offset;
          }
        }
        total += geom.gpu_primitive_count;
        return offset;
      };
      for (const GeometryKey &active_mesh : active_meshes_) {
        ObjectGeometry &geom = geometry_.lookup(active_mesh);
        if (geom.is_curves) {
          continue;
        }
        if (geom.cpu_data_released && geom.mesh != nullptr) {
          rebuild_mesh_primitives(
              geom, *geom.mesh, geom.cached_totcol, geom.cached_mesh_needs_tangents, false);
        }
        BLI_assert(!geom.local_primitives.is_empty());
        BLI_assert(geom.local_primitives.size() == geom.local_tri_aux.size());
        geom.gpu_primitive_count = int(geom.local_primitives.size());
        geom.shares_gpu_records = false;
        input_count += geom.gpu_primitive_count;
        geom.primitive_offset = assign_range(
            prim_ranges, geom, geom.local_primitives.as_span().cast<unsigned char>(), count);
        geom.tri_aux_offset = 0xFFFFFFFFu;
        if (geom.needs_tri_aux) {
          input_aux_count += geom.gpu_primitive_count;
          geom.tri_aux_offset = assign_range(
              aux_ranges, geom, geom.local_tri_aux.as_span().cast<unsigned char>(), aux_count);
        }
        geom.has_gpu_offset = true;
        if (size_t(count) > GPU_max_storage_buffer_size() / sizeof(PrimitiveRecord) ||
            size_t(aux_count) > GPU_max_storage_buffer_size() / sizeof(TriAuxRecord))
        {
          fail_upload("mesh geometry exceeds the GPU storage buffer size limit");
          return;
        }
      }
      for (int i = 0; i < instances_.size(); i++) {
        if (const ObjectGeometry *geom = geometry_.lookup_ptr(instance_meshes_[i])) {
          if (!geom->is_curves) {
            instances_[i].primitive_offset = geom->primitive_offset;
          }
        }
      }

      primitive_buf_.resize(std::max<int64_t>(1, count));
      tri_aux_buf_.resize(std::max<int64_t>(1, aux_count));
      if (debug_pt) {
        printf("PTDBG tri_aux triangles=%lld total=%lld input=%lld input_aux=%lld saved_MB=%.1f\n",
               static_cast<long long>(aux_count),
               static_cast<long long>(count),
               static_cast<long long>(input_count),
               static_cast<long long>(input_aux_count),
               double((input_count - count) * sizeof(PrimitiveRecord) +
                      (input_aux_count - aux_count) * sizeof(TriAuxRecord)) /
                   (1024.0 * 1024.0));
      }
      if (!aux_count) {
        const TriAuxRecord empty_aux = {};
        if (!tri_aux_buf_.update_sub(0, 1, &empty_aux)) {
          fail_upload("failed to initialize mesh attributes in GPU memory");
          return;
        }
      }
      if (!count) {
        const PrimitiveRecord empty_primitive = {};
        if (!primitive_buf_.update_sub(0, 1, &empty_primitive)) {
          fail_upload("failed to initialize mesh geometry in GPU memory");
          return;
        }
      }
      else {
        /* Both buffers are packed in first-appearance order. Upload every range once. */
        int64_t prim_end = 0;
        int64_t aux_end = 0;
        for (const GeometryKey &active_mesh : active_meshes_) {
          ObjectGeometry &geom = geometry_.lookup(active_mesh);
          if (geom.is_curves) {
            continue;
          }
          const bool write_prim = geom.primitive_offset == prim_end;
          const bool write_aux = geom.needs_tri_aux && geom.tri_aux_offset == aux_end;
          if (!upload_mesh(geom, write_prim, write_aux)) {
            return;
          }
          if (write_prim) {
            prim_end += geom.gpu_primitive_count;
          }
          if (write_aux) {
            aux_end += geom.gpu_primitive_count;
          }
        }
        BLI_assert(prim_end == count && aux_end == aux_count);
      }
      prim_buf_valid_ = true;
      primitives_layout_dirty_ = false;
      wasted_primitive_tris_ = 0;
      if (debug_pt) {
        printf(
            "PTDBG prim_upload=full dirty_meshes=%d uploaded_tris=%lld total_tris=%lld "
            "upload_ms=%.3f mat_cache_hits=%d mat_cache_misses=%d\n",
            int(active_meshes_.size()),
            static_cast<long long>(count),
            static_cast<long long>(count),
            (BLI_time_now_seconds() - upload_start) * 1000.0,
            mat_cache_hits_,
            mat_cache_misses_);
      }
    }
    else if (primitives_dirty_) {
      const double upload_start = debug_pt ? BLI_time_now_seconds() : 0.0;
      int dirty_meshes = 0;
      int64_t uploaded_tris = 0;
      int64_t uploaded_aux_tris = 0;
      for (const GeometryKey &active_mesh : active_meshes_) {
        ObjectGeometry &geom = geometry_.lookup(active_mesh);
        if (geom.is_curves || !geom.primitives_dirty || geom.cpu_data_released) {
          continue;
        }
        const int64_t tri_len = geom.local_primitives.size();
        if (geom.tri_aux_dirty && geom.needs_tri_aux) {
          uploaded_aux_tris += tri_len;
        }
        if (!upload_mesh(geom, true, geom.tri_aux_dirty)) {
          return;
        }
        dirty_meshes++;
        uploaded_tris += tri_len;
      }
      if (debug_pt) {
        printf(
            "PTDBG prim_upload=sub dirty_meshes=%d uploaded_tris=%lld aux_tris=%lld total_tris=%lld "
            "upload_ms=%.3f mat_cache_hits=%d mat_cache_misses=%d\n",
            dirty_meshes,
            static_cast<long long>(uploaded_tris),
            static_cast<long long>(uploaded_aux_tris),
            static_cast<long long>(primitive_buf_.size()),
            (BLI_time_now_seconds() - upload_start) * 1000.0,
            mat_cache_hits_,
            mat_cache_misses_);
      }
    }
    /* Upload compact 16B CurveSegRecord buffer separately from mesh primitives. */
    if (curve_segs_layout_dirty_ || !curve_seg_buf_valid_) {
      int64_t seg_count = 0;
      for (const GeometryKey &active_mesh : active_meshes_) {
        ObjectGeometry &geom = geometry_.lookup(active_mesh);
        if (!geom.is_curves) {
          continue;
        }
        geom.curve_seg_offset = uint(seg_count);
        geom.gpu_curve_seg_count = int(geom.local_curve_segs.size());
        geom.has_gpu_offset = true;
        seg_count += geom.local_curve_segs.size();
        if (size_t(seg_count) > GPU_max_storage_buffer_size() / sizeof(CurveSegRecord)) {
          fail_upload("curve geometry exceeds the GPU storage buffer size limit");
          return;
        }
      }
      for (int i = 0; i < instances_.size(); i++) {
        if (const ObjectGeometry *geom = geometry_.lookup_ptr(instance_meshes_[i])) {
          if (geom->is_curves) {
            instances_[i].primitive_offset = geom->curve_seg_offset;
            instances_[i].primitive_count = uint(geom->gpu_curve_seg_count);
          }
        }
      }
      curve_seg_buf_.resize(std::max<int64_t>(1, seg_count));
      if (!seg_count) {
        const CurveSegRecord empty_segment = {};
        if (!curve_seg_buf_.update_sub(0, 1, &empty_segment)) {
          fail_upload("failed to initialize curve geometry in GPU memory");
          return;
        }
      }
      else {
        for (const GeometryKey &active_mesh : active_meshes_) {
          ObjectGeometry &geom = geometry_.lookup(active_mesh);
          if (geom.is_curves && !upload_curves(geom)) {
            return;
          }
        }
      }
      curve_seg_buf_valid_ = true;
      curve_segs_layout_dirty_ = false;
    }
    else if (curve_segs_dirty_) {
      for (const GeometryKey &active_mesh : active_meshes_) {
        ObjectGeometry &geom = geometry_.lookup(active_mesh);
        if (!geom.is_curves || !geom.curve_segs_dirty || geom.cpu_data_released) {
          continue;
        }
        if (!upload_curves(geom)) {
          return;
        }
      }
    }
    else if (debug_pt) {
      printf(
          "PTDBG prim_upload=none dirty_meshes=0 uploaded_tris=0 total_tris=%lld upload_ms=0.000 "
          "mat_cache_hits=%d mat_cache_misses=%d\n",
          static_cast<long long>(primitive_buf_.size()),
          mat_cache_hits_,
          mat_cache_misses_);
    }
    /* 纯物体移动/旋转时，跳过上百 MB 的 primitive_buf_ 拷贝与 GPU 上传！ */

    if (!sync_acceleration_structure()) {
      fail_upload("failed to build or update scene TLAS");
      return;
    }
    curve_segs_dirty_ = false;

    /* 锁定 1.0f，由用户 UI 的 Voxel Scale 滑块直接控制；不再被室外大地板/远山放大体素 */
    auto_sharc_scale_ = 1.0f;

    if (world_env_cdf_buf_.size() < 1) {
      world_env_cdf_buf_.resize(1);
      world_env_cdf_buf_[0] = {1.0f, 0u, 0.0f, 0u};
      world_env_cdf_buf_.push_update();
    }

    /* 必须在 primitive_buf_.resize() 之后写入 primitive_count，否则首帧会错误传入 1。 */
    data_buf_.instance_count = instances_.size();
    data_buf_.primitive_count = prim_buf_valid_ ? uint(primitive_buf_.size()) : 0u;
    data_buf_.material_count = materials_.size();
    /* 布局: [0, analytical) 解析灯 | [analytical, cluster_base) 自发光三角形 | [cluster_base, light_count) LightCluster */
    if (enabled_) {
      sync_mesh_lights();
    }
    /* Release CPU primitive mirrors for static meshes now that GPU SSBOs and mesh light CDFs are built. */
    if (prim_buf_valid_) {
      /* Curve offsets are rebuilt from the compact segment records on layout changes. */
      for (const GeometryKey &active_mesh : active_meshes_) {
        ObjectGeometry &geom = geometry_.lookup(active_mesh);
        if (!geom.blas_allow_update && !geom.is_curves && !geom.cpu_data_released) {
          geom.local_primitives.clear_and_shrink();
          geom.local_tri_aux.clear_and_shrink();
          geom.cpu_data_released = true;
        }
      }
    }

    /* Match PT instance flags directly to rasterized hwrt_receiver_id_tx handle index,
     * populate shadow replay entries + raycast visibility masks, and pack textured
     * shadow/raycast alpha images directly indexed by material slot. */
    Map<draw::ObjectKey, uint> hw_shadow_receiver_ids;
    Map<draw::ObjectKey, uint> hw_raycast_ids;
    Map<draw::ObjectKey, Vector<int, 2>> hw_by_key;
    const Span<HardwareRaytraceSceneEntry> hw_entries = inst_.sync.hardware_raytrace_scene_entries();
    const bool use_hw_shadows = inst_.raytracing.use_hardware_shadows();
    const bool use_hw_raycast = inst_.raytracing.use_hardware_raycast();
    hw_shadow_receiver_ids.reserve(hw_entries.size());
    hw_raycast_ids.reserve(hw_entries.size());
    hw_by_key.reserve(hw_entries.size());
    for (const int hw_i : hw_entries.index_range()) {
      const HardwareRaytraceSceneEntry &entry = hw_entries[hw_i];
      if (entry.shell_batch != nullptr) {
        continue;
      }
      if (use_hw_shadows && entry.casts_shadow &&
          (entry.shadow_material.flags & GPU_HARDWARE_RAYTRACE_NO_SHADOW) == 0u)
      {
        hw_shadow_receiver_ids.lookup_or_add(entry.object_key, entry.resource_handle.index());
      }
      if (entry.batch == nullptr) {
        continue;
      }
      if (use_hw_raycast && entry.visible_raycast) {
        hw_raycast_ids.lookup_or_add(entry.object_key, entry.resource_handle.index());
      }
      const bool has_alpha = entry.shadow_alpha.image != nullptr &&
                             ((use_hw_shadows && entry.casts_shadow) ||
                              (use_hw_raycast && entry.visible_raycast));
      const bool has_shadow_flags =
          use_hw_shadows && entry.casts_shadow &&
          (entry.shadow_material.flags &
           (GPU_HARDWARE_RAYTRACE_NO_SHADOW | GPU_HARDWARE_RAYTRACE_THIN_WALLED |
            GPU_HARDWARE_RAYTRACE_SHADOW_BACKFACE_SKIP |
            GPU_HARDWARE_RAYTRACE_SHADOW_FRONTFACE_SKIP)) != 0u;
      if (has_alpha || has_shadow_flags) {
        hw_by_key.lookup_or_add(entry.object_key, Vector<int, 2>{}).append(hw_i);
      }
    }

    auto append_shadow_alpha_image = [&](blender::Image *image,
                                         Map<blender::Image *, uint32_t> &img_offsets,
                                         Vector<uint32_t> &alpha_data) -> uint32_t {
      if (const uint32_t *existing = img_offsets.lookup_ptr(image)) {
        return *existing;
      }
      const uint32_t offset = uint32_t(alpha_data.size());
      void *lock = nullptr;
      ImBuf *buffer = BKE_image_acquire_ibuf(image, nullptr, &lock);
      if (!buffer || buffer->x <= 0 || buffer->y <= 0 ||
          (!buffer->float_buffer.data && !buffer->byte_buffer.data))
      {
        alpha_data.append(1u);
        alpha_data.append(1u);
        alpha_data.append(0xFFFFFFFFu);
        BKE_image_release_ibuf(image, buffer, lock);
        img_offsets.add_overwrite(image, offset);
        return offset;
      }
      const size_t pixels = size_t(buffer->x) * size_t(buffer->y);
      alpha_data.append(uint32_t(buffer->x));
      alpha_data.append(uint32_t(buffer->y));
      const int channels = buffer->channels ? buffer->channels : 4;
      const size_t words = (pixels + 1) / 2;
      alpha_data.resize(alpha_data.size() + words);
      uint32_t *packed = alpha_data.data() + size_t(offset) + 2;
      auto pack_alpha = [&](auto alpha16) {
        for (size_t i = 0; i < pixels / 2; i++) {
          packed[i] = alpha16(2 * i) | (alpha16(2 * i + 1) << 16);
        }
        if (pixels % 2) {
          packed[words - 1] = alpha16(pixels - 1);
        }
      };
      if (image->alpha_mode == IMA_ALPHA_IGNORE ||
          (buffer->float_buffer.data && channels != 4) ||
          (!buffer->float_buffer.data && !buffer->byte_buffer.data))
      {
        std::fill_n(packed, words, 0xFFFFFFFFu);
        if (pixels % 2) {
          packed[words - 1] = 0xFFFFu;
        }
      }
      else if (const float *rgba = buffer->float_buffer.data) {
        pack_alpha([rgba](size_t p) {
          const float a = rgba[p * 4 + 3];
          const float clamped = std::isfinite(a) ? std::clamp(a, 0.0f, 1.0f) : 1.0f;
          return uint32_t(clamped * 65535.0f + 0.5f);
        });
      }
      else {
        /* UNORM8 to UNORM16 is exact byte replication (65535 / 255 = 257). */
        const uchar *bytes = buffer->byte_buffer.data;
        pack_alpha([bytes](size_t p) { return uint32_t(bytes[p * 4 + 3]) * 257u; });
      }
      BKE_image_release_ibuf(image, buffer, lock);
      img_offsets.add_overwrite(image, offset);
      return offset;
    };

    auto lookup_shadow_uv_name = [](const Mesh &mesh, const char *safe_attr) -> StringRef {
      if (safe_attr == nullptr || safe_attr[0] == '\0' || STREQ(safe_attr, "a")) {
        return mesh.default_uv_map_name().is_empty() ? mesh.active_uv_map_name() :
                                                       mesh.default_uv_map_name();
      }
      const StringRef target(safe_attr + 1);
      for (const StringRefNull name : mesh.uv_map_names()) {
        char safe_buf[GPU_MAX_SAFE_ATTR_NAME];
        GPU_vertformat_safe_attr_name(name, safe_buf, sizeof(safe_buf));
        if (target == StringRef(safe_buf)) {
          return name;
        }
      }
      return "";
    };

    pt_shadow_has_alpha_ = false;
    pt_shadow_has_hidden_ = false;
    bool tlas_masks_dirty = false;

    struct PendingAlphaMeta {
      uint32_t mat_index = 0u;
      uint32_t img_offset = 0u;
      uint32_t uv_offset = 0u;
      uint32_t extension = 0u;
      uint32_t flags = 0u;
      float4 uv_x = float4(1.0f, 0.0f, 0.0f, 0.0f);
      float4 uv_y = float4(0.0f, 1.0f, 0.0f, 0.0f);
    };
    Vector<PendingAlphaMeta> pending_alpha_metas;
    struct AlphaUVKey {
      GeometryKey geom_key;
      std::string attr_name;
      uint64_t hash() const
      {
        return get_default_hash(geom_key.hash(), attr_name);
      }
      bool operator==(const AlphaUVKey &other) const
      {
        return geom_key == other.geom_key && attr_name == other.attr_name;
      }
    };
    Map<blender::Image *, uint32_t> alpha_img_offsets;
    Map<AlphaUVKey, uint32_t> alpha_uv_offsets;
    /* Reserve header + metadata later once final materials_.size() is known. */
    Vector<uint32_t> alpha_payload;
    bool any_alpha_entry = false;

    Vector<std::pair<uint, uint>> cloned_material_sources;
    if (!materials_.is_empty()) {
      Vector<bool> mat_claimed(materials_.size(), false);
      Vector<bool> alpha_claimed(materials_.size(), false);

      for (int i = 0; i < instances_.size(); i++) {
        InstanceRecord &ir = instances_[i];
        const uint old_mask = ir.visibility_mask & 0xFFu;
        uint new_mask = ir.visibility_mask & ~PT_RAY_RAYCAST;
        if (i < instance_object_keys_.size()) {
          const draw::ObjectKey &okey = instance_object_keys_[i];
          if (use_hw_shadows) {
            if (const uint *recv_id = hw_shadow_receiver_ids.lookup_ptr(okey)) {
              ir.flags = *recv_id;
            }
            else {
              ir.flags = 0xFFFFFFFFu;
              new_mask &= ~0x03u;
              pt_shadow_has_hidden_ = true;
            }
          }
          if (use_hw_raycast) {
            if (const uint *rc_id = hw_raycast_ids.lookup_ptr(okey)) {
              ir._pad_emissive_link.x = *rc_id;
              new_mask |= PT_RAY_RAYCAST;
            }
            else {
              ir._pad_emissive_link.x = 0xFFFFFFFFu;
            }
          }
          else {
            ir._pad_emissive_link.x = 0xFFFFFFFFu;
          }
        }
        else {
          ir._pad_emissive_link.x = 0xFFFFFFFFu;
        }
        ir.visibility_mask = new_mask;

        if (i < instance_object_keys_.size()) {
          if (const Vector<int, 2> *entry_indices = hw_by_key.lookup_ptr(instance_object_keys_[i]))
          {
            uint slot_count = 0u;
            if (i < instance_meshes_.size()) {
              if (const ObjectGeometry *geom = geometry_.lookup_ptr(instance_meshes_[i])) {
                slot_count = uint(std::max(1, geom->cached_totcol));
              }
            }
            for (const int hw_i : *entry_indices) {
              slot_count = std::max(
                  slot_count, uint(std::max(0, hw_entries[hw_i].material_slot) + 1));
            }
            bool needs_clone = false;
            for (const int hw_i : *entry_indices) {
              const uint mi = ir.material_offset + uint(std::max(0, hw_entries[hw_i].material_slot));
              if (mi < uint(mat_claimed.size()) && (mat_claimed[mi] || alpha_claimed[mi])) {
                needs_clone = true;
                break;
              }
            }
            if (needs_clone && slot_count > 0u &&
                (ir.material_offset + slot_count) <= uint(materials_.size()))
            {
              const uint old_base = ir.material_offset;
              const uint new_base = uint(materials_.size());
              for (uint s = 0u; s < slot_count; s++) {
                MaterialRecord cloned = materials_[old_base + s];
                cloned.flags &= ~(PT_MAT_FLAG_SHADOW_RAYCAST_ONLY_ALPHA |
                                  PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP |
                                  PT_MAT_FLAG_SHADOW_BACKFACE_SKIP |
                                  PT_MAT_FLAG_SHADOW_FRONTFACE_SKIP);
                materials_.append(cloned);
                mat_claimed.append(false);
                alpha_claimed.append(false);
                cloned_material_sources.append({uint(materials_.size() - 1), old_base + s});
              }
              ir.material_offset = new_base;
            }

            for (const int hw_i : *entry_indices) {
              const HardwareRaytraceSceneEntry &entry = hw_entries[hw_i];
              const uint slot = uint(std::max(0, entry.material_slot));
              const uint mi = ir.material_offset + slot;
              if (mi >= uint(materials_.size())) {
                continue;
              }
              if (entry.casts_shadow &&
                  (entry.shadow_material.flags & GPU_HARDWARE_RAYTRACE_NO_SHADOW) != 0u)
              {
                if ((ir.visibility_mask & 0x03u) != 0u) {
                  materials_[mi].flags |= PT_MAT_FLAG_TRANSPARENT_SHADOW |
                                          PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP;
                  mat_claimed[mi] = true;
                  has_transparent_shadows_ = true;
                  if (ir.visibility_mask & 0x01u) {
                    ir.visibility_mask = (ir.visibility_mask & ~0x01u) | 0x02u;
                    if (i < instance_base_vis_masks_.size()) {
                      instance_base_vis_masks_[i] = (instance_base_vis_masks_[i] & ~0x01u) | 0x02u;
                    }
                  }
                }
                continue;
              }
              if (entry.casts_shadow) {
                if ((entry.shadow_material.flags & GPU_HARDWARE_RAYTRACE_THIN_WALLED) != 0u) {
                  materials_[mi].flags |= PT_MAT_FLAG_SHADOW_THIN_WALLED;
                }
                const bool skip_back =
                    (entry.shadow_material.flags & GPU_HARDWARE_RAYTRACE_SHADOW_BACKFACE_SKIP) !=
                    0u;
                const bool skip_front =
                    (entry.shadow_material.flags & GPU_HARDWARE_RAYTRACE_SHADOW_FRONTFACE_SKIP) !=
                    0u;
                if (skip_back || skip_front) {
                  MaterialRecord &mr = materials_[mi];
                  mr.flags |= PT_MAT_FLAG_TRANSPARENT_SHADOW;
                  if (skip_back) {
                    mr.flags |= PT_MAT_FLAG_SHADOW_BACKFACE_SKIP;
                  }
                  if (skip_front) {
                    mr.flags |= PT_MAT_FLAG_SHADOW_FRONTFACE_SKIP;
                  }
                  mat_claimed[mi] = true;
                  has_transparent_shadows_ = true;
                  if (ir.visibility_mask & 0x01u) {
                    ir.visibility_mask = (ir.visibility_mask & ~0x01u) | 0x02u;
                    if (i < instance_base_vis_masks_.size()) {
                      instance_base_vis_masks_[i] = (instance_base_vis_masks_[i] & ~0x01u) | 0x02u;
                    }
                  }
                }
              }
              if (entry.shadow_alpha.image != nullptr && i < instance_meshes_.size()) {
                const ObjectGeometry *geom = geometry_.lookup_ptr(instance_meshes_[i]);
                if (geom != nullptr && !geom->is_curves && geom->mesh != nullptr) {
                  const bool is_default_uv = (entry.shadow_alpha.uv_attribute[0] == '\0') ||
                                             STREQ(entry.shadow_alpha.uv_attribute, "a");
                  uint32_t uv_off = 0xFFFFFFFFu;
                  if (is_default_uv) {
                    uv_off = 0u;
                  }
                  else {
                    const Mesh &mesh = *geom->mesh;
                    const Span<int3> corner_tris = mesh.corner_tris();
                    const StringRef uv_name = lookup_shadow_uv_name(
                        mesh, entry.shadow_alpha.uv_attribute);
                    const bke::AttributeReader<float2> uv_reader =
                        uv_name.is_empty() ?
                            bke::AttributeReader<float2>{} :
                            mesh.attributes().lookup<float2>(uv_name, bke::AttrDomain::Corner);
                    if (corner_tris.size() == geom->cached_tri_count && uv_reader) {
                      const AlphaUVKey ukey{instance_meshes_[i],
                                            std::string(entry.shadow_alpha.uv_attribute)};
                      if (const uint32_t *existing = alpha_uv_offsets.lookup_ptr(ukey)) {
                        uv_off = *existing;
                      }
                      else {
                        uv_off = uint32_t(alpha_payload.size()) + 1u; /* +1 sentinel for non-zero */
                        const VArraySpan<float2> uv_attr(*uv_reader);
                        alpha_payload.reserve(alpha_payload.size() + size_t(corner_tris.size()) * 6u);
                        for (const int3 &tri : corner_tris) {
                          for (int k = 0; k < 3; k++) {
                            const float2 uv = uv_attr[tri[k]];
                            alpha_payload.append(std::bit_cast<uint32_t>(uv.x));
                            alpha_payload.append(std::bit_cast<uint32_t>(uv.y));
                          }
                        }
                        alpha_uv_offsets.add_overwrite(ukey, uv_off);
                      }
                    }
                  }
                  if (uv_off != 0xFFFFFFFFu) {
                    const uint32_t img_off = append_shadow_alpha_image(
                        entry.shadow_alpha.image, alpha_img_offsets, alpha_payload);
                    PendingAlphaMeta meta;
                    meta.mat_index = mi;
                    meta.img_offset = img_off;
                    meta.uv_offset = uv_off;
                    meta.extension = uint32_t(entry.shadow_alpha.extension);
                    meta.flags = (entry.shadow_alpha.nearest ? 1u : 0u) |
                                 (entry.raycast_only_alpha ? 2u : 0u);
                    meta.uv_x = entry.shadow_alpha.uv_x;
                    meta.uv_y = entry.shadow_alpha.uv_y;
                    pending_alpha_metas.append(meta);
                    alpha_claimed[mi] = true;
                    any_alpha_entry = true;
                    if (entry.raycast_only_alpha) {
                      materials_[mi].flags |= PT_MAT_FLAG_SHADOW_RAYCAST_ONLY_ALPHA;
                    }
                    else {
                      pt_shadow_has_alpha_ = true;
                      has_transparent_shadows_ = true;
                      if (ir.visibility_mask & 0x01u) {
                        ir.visibility_mask = (ir.visibility_mask & ~0x01u) | 0x02u;
                        if (i < instance_base_vis_masks_.size()) {
                          instance_base_vis_masks_[i] = (instance_base_vis_masks_[i] & ~0x01u) |
                                                        0x02u;
                        }
                      }
                    }
                  }
                }
              }
            }
          }
        }

        if ((ir.visibility_mask & 0xFFu) != old_mask) {
          tlas_->update_instance({i}, ir.object_to_world, uint8_t(ir.visibility_mask & 0xFFu));
          tlas_masks_dirty = true;
        }
      }
    }

    const int64_t inst_buf_len = std::max<int64_t>(1, instances_.size());
    instance_buf_.resize(inst_buf_len);
    for (int i = 0; i < instances_.size(); i++) {
      instances_[i]._pad_emissive_link.y = geometry_.lookup(instance_meshes_[i]).tri_aux_offset;
      instance_buf_[i] = instances_[i];
    }
    if (instances_.is_empty()) {
      instance_buf_[0] = {};
    }
    if (tlas_masks_dirty && !tlas_->build()) {
      fail_upload("failed to update TLAS visibility masks");
      return;
    }
    {
      ScopedTelemetrySample upload_sample(inst_.telemetry, TelemetryStageId::PTSyncUpload);
      instance_buf_.push_update();
      pt_forward_dummy_u32_buf_.push_update();
    }
    last_hwrt_scene_signature_ = hwrt_sig;

    uint64_t alpha_sig = 14695981039346656037ULL;
    auto hash_u64 = [&](uint64_t v) {
      alpha_sig ^= v;
      alpha_sig *= 1099511628211ULL;
    };
    hash_u64(uint64_t(materials_.size()));
    hash_u64(uint64_t(any_alpha_entry ? 1u : 0u));
    if (any_alpha_entry) {
      for (const PendingAlphaMeta &m : pending_alpha_metas) {
        const uint8_t *mb = reinterpret_cast<const uint8_t *>(&m);
        for (size_t k = 0; k < sizeof(PendingAlphaMeta); k++) {
          hash_u64(uint64_t(mb[k]));
        }
      }
      for (const uint32_t v : alpha_payload) {
        hash_u64(uint64_t(v));
      }
    }
    if (static_cast<gpu::StorageBuf *>(pt_shadow_alpha_buf_) == nullptr ||
        alpha_sig != shadow_alpha_cache_sig_)
    {
      if (any_alpha_entry) {
        const uint32_t mat_count = uint32_t(materials_.size());
        const uint32_t payload_base = 1u + mat_count * 12u;
        pt_shadow_alpha_buf_.resize(size_t(payload_base) + alpha_payload.size());
        std::fill_n(pt_shadow_alpha_buf_.data(), payload_base, 0u);
        pt_shadow_alpha_buf_[0] = mat_count;
        if (!alpha_payload.is_empty()) {
          std::copy_n(alpha_payload.data(),
                      alpha_payload.size(),
                      pt_shadow_alpha_buf_.data() + payload_base);
        }
        for (const PendingAlphaMeta &m : pending_alpha_metas) {
          const size_t base = 1u + size_t(m.mat_index) * 12u;
          pt_shadow_alpha_buf_[base + 0u] = payload_base + m.img_offset;
          pt_shadow_alpha_buf_[base + 1u] = (m.uv_offset == 0u) ? 0u :
                                                                  (payload_base + (m.uv_offset - 1u));
          pt_shadow_alpha_buf_[base + 2u] = m.extension;
          pt_shadow_alpha_buf_[base + 3u] = m.flags;
          for (int k = 0; k < 4; k++) {
            pt_shadow_alpha_buf_[base + 4u + k] = std::bit_cast<uint32_t>(m.uv_x[k]);
            pt_shadow_alpha_buf_[base + 8u + k] = std::bit_cast<uint32_t>(m.uv_y[k]);
          }
        }
      }
      else {
        pt_shadow_alpha_buf_.resize(1);
        pt_shadow_alpha_buf_[0] = 0u;
      }
      pt_shadow_alpha_buf_.push_update();
      shadow_alpha_cache_sig_ = alpha_sig;
    }

    base_material_count_ = int(materials_.size());
    base_has_transparent_shadows_ = has_transparent_shadows_;
    data_buf_.material_count = uint(materials_.size());

    if (scene_only_) {
      allocate_surfaces();
      for (const std::pair<uint, uint> &pair : cloned_material_sources) {
        if (pair.first < uint(materials_.size()) && pair.second < uint(materials_.size()) &&
            materials_[pair.first].surface_grid.y == 0u)
        {
          materials_[pair.first].surface_grid = materials_[pair.second].surface_grid;
        }
      }
      material_buf_.resize(std::max<size_t>(1, materials_.size()));
      for (int i = 0; i < materials_.size(); i++) {
        material_buf_[i] = materials_[i];
      }
      material_buf_.push_update();
      data_buf_.material_count = uint(materials_.size());
      data_buf_.push_update();
      history_.prev_object_to_world = std::move(current_object_to_world_);
      instances_.clear_and_shrink();
    }
    else {
    const uint analytical_light_count = uint(lights_.size());
    data_buf_.analytical_light_count = analytical_light_count;
    for (const LightRecord &el : emissive_lights_) {
      lights_.append(el);
    }
    for (LightRecord cl : emissive_clusters_) {
      cl.spot_flags.x = float(uint(cl.spot_flags.x) + analytical_light_count);
      lights_.append(cl);
    }
    data_buf_.light_count = lights_.size();
    data_buf_.caustic_bounds_min = float4(
        caustic_bounds_min_, has_caustic_glass_ ? 1.0f : 0.0f);
    data_buf_.caustic_bounds_max = float4(caustic_bounds_max_, 0.0f);
    /* 不在 end_sync 额外 push：render() 每帧会统一 push data_buf_（含 jitter/矩阵），省一次上传。 */

    allocate_surfaces();
    for (const std::pair<uint, uint> &pair : cloned_material_sources) {
      if (pair.first < uint(materials_.size()) && pair.second < uint(materials_.size()) &&
          materials_[pair.first].surface_grid.y == 0u)
      {
        materials_[pair.first].surface_grid = materials_[pair.second].surface_grid;
      }
    }
    material_buf_.resize(std::max<size_t>(1, materials_.size()));
    for (int i = 0; i < materials_.size(); i++) {
      material_buf_[i] = materials_[i];
    }
    material_buf_.push_update();

    if (std::getenv("EEVEE_PT_DUMP_MATERIALS")) {
      dump_materials();
    }

    light_buf_.resize(std::max<size_t>(1, lights_.size()));
    for (int i = 0; i < lights_.size(); i++) {
      if (!history_.shadows_enabled) {
        lights_[i].influence_shadow.z = 0.0f;
      }
      light_buf_[i] = lights_[i];
    }
    if (lights_.is_empty()) {
      light_buf_[0] = {};
    }
    {
      /* Resolve deferred procedural mesh volumes now that has_real_vdb_volumes_ reflects the
       * entire scene (fixes object-sync-order disappearance when mixed with real VDBs). */
      if (!deferred_proc_volumes_.is_empty()) {
        if (!has_real_vdb_volumes_) {
          for (const DeferredProcVolume &entry : deferred_proc_volumes_) {
            has_gpu_froxel_volumes_ = true;
            has_volumes_ = true;
            if (entry.emit_cam_only) {
              gpu_froxel_emit_cam_only_count_++;
            }
            gpu_froxel_anisotropy_sum_ += entry.anisotropy;
            gpu_froxel_anisotropy_count_++;
          }
          gpu_froxel_emit_cam_only_ = (gpu_froxel_anisotropy_count_ > 0 &&
                                       gpu_froxel_emit_cam_only_count_ ==
                                           gpu_froxel_anisotropy_count_);
        }
        else {
          const bool use_sparse_vdb =
              (inst_.scene->eevee.pathtracing_volume_mode == PATHTRACING_EEVEE_VOLUME_SPARSE_LPV);
          for (const DeferredProcVolume &entry : deferred_proc_volumes_) {
            bool proc_ok = false;
            if (use_sparse_vdb && entry.ob != nullptr && entry.mesh != nullptr &&
                entry.vn != nullptr)
            {
              VolumeShaderMeta smeta;
              const bool is_principled = STREQ(entry.vn->idname, "ShaderNodeVolumePrincipled");
              const bNodeSocket *ds = find_input_socket_typed(*entry.vn, "Density", SOCK_FLOAT);
              const bool dens_linked = (ds && ds->link != nullptr);
              const bNodeSocket *es = is_principled ?
                                          find_input_socket_typed(
                                              *entry.vn, "Emission Strength", SOCK_FLOAT) :
                                          nullptr;
              const bool em_linked = (es && es->link != nullptr);
              if (dens_linked && is_principled) {
                const float4 col = eval_color_socket(
                    *entry.vn, "Color", float4(0.5f, 0.5f, 0.5f, 1.0f), image_avg_cache_);
                const float3 c3 = math::clamp(
                    float3(col.x, col.y, col.z), float3(0.0f), float3(1.0f));
                const float4 abs_col = eval_color_socket(
                    *entry.vn, "Absorption Color", float4(0.0f, 0.0f, 0.0f, 1.0f), image_avg_cache_);
                const float3 abs_sqrt = float3(sqrtf(std::clamp(abs_col.x, 0.0f, 1.0f)),
                                               sqrtf(std::clamp(abs_col.y, 0.0f, 1.0f)),
                                               sqrtf(std::clamp(abs_col.z, 0.0f, 1.0f)));
                smeta.scatter_rgb = c3;
                smeta.absorb_rgb = (float3(1.0f) - c3) * (float3(1.0f) - abs_sqrt);
              }
              else if (dens_linked && STREQ(entry.vn->idname, "ShaderNodeVolumeScatter")) {
                const float4 col = eval_color_socket(
                    *entry.vn, "Color", float4(0.8f, 0.8f, 0.8f, 1.0f), image_avg_cache_);
                smeta.scatter_rgb = math::max(float3(col.x, col.y, col.z), float3(0.0f));
                smeta.absorb_rgb = float3(0.0f);
              }
              else if (dens_linked && STREQ(entry.vn->idname, "ShaderNodeVolumeAbsorption")) {
                const float4 col = eval_color_socket(
                    *entry.vn, "Color", float4(0.8f, 0.8f, 0.8f, 1.0f), image_avg_cache_);
                smeta.scatter_rgb = float3(0.0f);
                smeta.absorb_rgb = math::max(
                    float3(1.0f) - float3(col.x, col.y, col.z), float3(0.0f));
              }
              else {
                smeta.scatter_rgb = entry.sigma_s;
                smeta.absorb_rgb = entry.sigma_a;
              }
              if (em_linked && is_principled) {
                const float4 em_col = eval_color_socket(
                    *entry.vn, "Emission Color", float4(1.0f), image_avg_cache_);
                smeta.emission_rgb = math::max(
                    float3(em_col.x, em_col.y, em_col.z), float3(0.0f));
              }
              else {
                smeta.emission_rgb = entry.emission;
              }
              smeta.blackbody_intensity = entry.blackbody_intensity;
              smeta.blackbody_tint = entry.blackbody_tint;
              smeta.temperature_kelvin = entry.temperature_kelvin;
              smeta.anisotropy = entry.anisotropy;
              const Span<float3> pos = entry.mesh->vert_positions();
              for (int i = 0; i < entry.instances.size(); i++) {
                const float4x4 o2w = entry.instances[i].second;
                const float4x4 *prev_tf = history_.prev_object_to_world.lookup_ptr(
                    entry.instances[i].first);
                const float4x4 prev_o2w = prev_tf ? *prev_tf : o2w;
                RawVoxelGridCPU cpu_g;
                VolumeGridRecord grecord;
                bool inst_ok = pt_volume_.extract_mesh_volume_grid(entry.ob,
                                                                   entry.mesh_geo_dirty && (i == 0),
                                                                   pos,
                                                                   entry.mesh->corner_verts(),
                                                                   entry.mesh->corner_tris(),
                                                                   entry.vn,
                                                                   entry.lmin,
                                                                   entry.lmax,
                                                                   o2w,
                                                                   prev_o2w,
                                                                   smeta,
                                                                   cpu_g,
                                                                   grecord);
                if (inst_ok) {
                  grecord.link_pad.x = entry.recv_ls;
                  grecord.link_pad.y = entry.world_off;
                  if (entry.hide_camera) {
                    grecord.link_pad.z |= PT_VDB_FLAG_HIDE_CAMERA;
                  }
                  cpu_vdb_grids_.append(std::move(cpu_g));
                  vdb_meta_records_.append(grecord);
                  proc_ok = true;
                }
                else {
                  VolumeRecord vr = {};
                  vr.world_to_local = math::invert(o2w);
                  vr.local_min = float4(entry.lmin, entry.anisotropy);
                  vr.local_max = float4(entry.lmax, 1.0f);
                  vr.sigma_s = float4(entry.sigma_s, 0.0f);
                  vr.sigma_a = float4(entry.sigma_a, 0.0f);
                  vr.emission = float4(entry.emission, 0.0f);
                  vr.link_pad = uint4(entry.recv_ls,
                                      entry.world_off,
                                      entry.hide_camera ? PT_VOL_FLAG_HIDE_CAMERA : 0u,
                                      0u);
                  volumes_.append(vr);
                }
              }
              proc_ok = true;
            }
            if (!proc_ok) {
              for (const auto &inst_pair : entry.instances) {
                VolumeRecord vr = {};
                vr.world_to_local = math::invert(inst_pair.second);
                vr.local_min = float4(entry.lmin, entry.anisotropy);
                vr.local_max = float4(entry.lmax, 1.0f);
                vr.sigma_s = float4(entry.sigma_s, 0.0f);
                vr.sigma_a = float4(entry.sigma_a, 0.0f);
                vr.emission = float4(entry.emission, 0.0f);
                vr.link_pad = uint4(
                    entry.recv_ls, entry.world_off, entry.hide_camera ? PT_VOL_FLAG_HIDE_CAMERA : 0u, 0u);
                volumes_.append(vr);
              }
            }
          }
        }
        deferred_proc_volumes_.clear();
      }
      ScopedTelemetrySample vol_sync_sample(inst_.telemetry, TelemetryStageId::PTSyncVolumes);
      pt_volume_.build_and_upload(
          cpu_vdb_grids_, vdb_meta_records_, vvl_lights_, false, data_buf_);
      cpu_vdb_grids_.clear_and_shrink();
      vdb_meta_records_.clear_and_shrink();
    }

    light_upload_pending_ = true;

    {
      ScopedTelemetrySample vol_buf_sample(inst_.telemetry, TelemetryStageId::PTSyncVolumes);
      if (volumes_.size() > 64) {
        std::fprintf(stderr,
                     "EEVEE PT Volume: %lld analytic volumes exceed GPU cap of 64; extra volumes ignored.\n",
                     static_cast<long long>(volumes_.size()));
      }
      data_buf_.volume_count = uint(volumes_.size());
      volume_buf_.resize(std::max<size_t>(1, volumes_.size()));
      for (int i = 0; i < volumes_.size(); i++) {
        volume_buf_[i] = volumes_[i];
      }
      if (volumes_.is_empty()) {
        volume_buf_[0] = {};
      }
      volume_buf_.push_update();
    }

    dummy_world_env_tx_.ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), GPU_TEXTURE_USAGE_SHADER_READ);

    /* Distinguish lighting edits from camera movement and rigid motion. Continuous edits decay
     * the radiance cache. Changing the number of lights or toggling shadows resets history. */
    auto hash_bytes = [](uint64_t h, const void *data, size_t size) {
      const uint8_t *bytes = static_cast<const uint8_t *>(data);
      for (size_t i = 0; i < size; i++) {
        h ^= uint64_t(bytes[i]);
        h *= 1099511628211ULL;
      }
      return h;
    };
    uint64_t lighting_hash = 14695981039346656037ULL;
    lighting_hash = hash_bytes(lighting_hash, &data_buf_.background, sizeof(data_buf_.background));
    /* The last two components select a per-dispatch sampling table, not a light. */
    lighting_hash = hash_bytes(lighting_hash, &data_buf_.world_env_params, sizeof(float2));
    if (data_buf_.world_env_params.x > 0.5f && !use_captured_world_ && world_env_image_) {
      /* Equal average colors do not imply equal directional illumination. */
      const uint32_t image_uid = world_env_image_->id.session_uid;
      lighting_hash = hash_bytes(lighting_hash, &image_uid, sizeof(image_uid));
      lighting_hash = hash_bytes(
          lighting_hash, &world_env_changeset_, sizeof(world_env_changeset_));
      lighting_hash = hash_bytes(lighting_hash, &world_env_frame_, sizeof(world_env_frame_));
      lighting_hash = hash_bytes(
          lighting_hash, &data_buf_.world_to_env, sizeof(data_buf_.world_to_env));
    }
    const uint32_t lc = uint32_t(lights_.size());
    lighting_hash = hash_bytes(lighting_hash, &lc, sizeof(lc));
    for (const LightRecord &l : lights_) {
      lighting_hash = hash_bytes(lighting_hash, &l.position_type.w, sizeof(float));
      /* 功率变化必须进 hash，否则调亮/调暗后 SHaRC/NRD 留旧亮度残影几十帧。 */
      lighting_hash = hash_bytes(lighting_hash, &l.direction_power.w, sizeof(float));
      lighting_hash = hash_bytes(lighting_hash, &l.fade_inverse_range, sizeof(float));
      lighting_hash = hash_bytes(lighting_hash, &l.falloff_exponent, sizeof(l.falloff_exponent));
      lighting_hash = hash_bytes(lighting_hash, &l.falloff_smooth, sizeof(l.falloff_smooth));
      lighting_hash = hash_bytes(lighting_hash, &l.shader_slot, sizeof(l.shader_slot));
      lighting_hash = hash_bytes(lighting_hash, &l.color_radius, sizeof(l.color_radius));
      lighting_hash = hash_bytes(lighting_hash, &l.influence_shadow, sizeof(l.influence_shadow));
      lighting_hash = hash_bytes(
          lighting_hash, &l.excluded_shadow_sets, sizeof(l.excluded_shadow_sets));
      lighting_hash = hash_bytes(
          lighting_hash, &l.excluded_light_sets, sizeof(l.excluded_light_sets));
    }
    /* A mode switch must invalidate cached indirect light even when the number of sampled
     * lights does not change (e.g. saturated budgets or swapping two material modes). */
    uint64_t visibility_hash = 14695981039346656037ULL;
    has_deferred_alpha_ = false;
    for (const MaterialRecord &material : materials_) {
      const uint coverage = material.flags & (PT_MAT_FLAG_HAS_ALPHA | PT_MAT_FLAG_FORWARD);
      has_deferred_alpha_ |= coverage == PT_MAT_FLAG_HAS_ALPHA;
      const uint mode = (material.flags & PT_MAT_FLAG_APPEARANCE_ONLY) | coverage;
      visibility_hash = hash_bytes(visibility_hash, &mode, sizeof(mode));
    }
    for (const InstanceRecord &instance : instances_) {
      visibility_hash = hash_bytes(visibility_hash, &instance.visibility_mask, sizeof(uint));
      lighting_hash = hash_bytes(lighting_hash, &instance.blocker_shadow_set, sizeof(uint));
    }
    if (history_.nrd_session_started && history_.last_visibility_hash != visibility_hash) {
      lighting_reset_pending_ = true;
      sharc_reset_pending_ = true;
    }
    history_.last_visibility_hash = visibility_hash;
    object_to_instance_idx_.clear();
    object_to_instance_idx_.reserve(instance_object_keys_.size());
    for (int i = 0; i < instance_object_keys_.size(); i++) {
      object_to_instance_idx_.add_overwrite(instance_object_keys_[i], i);
    }
    last_sync_had_curves_ = (sync_curve_triangles_ > 0);
    instances_.clear_and_shrink();
    if (!materials_.is_empty()) {
      lighting_hash = hash_bytes(
          lighting_hash, materials_.data(), materials_.size() * sizeof(MaterialRecord));
    }
    for (const VolumeRecord &v : volumes_) {
      lighting_hash = hash_bytes(lighting_hash, &v.local_min, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &v.local_max, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &v.sigma_s, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &v.sigma_a, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &v.emission, sizeof(float4));
    }
    for (const VolumeGridRecord &vg : pt_volume_.grids_) {
      lighting_hash = hash_bytes(lighting_hash, &vg.scatter_g1, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &vg.absorb_g2, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &vg.emission_bb, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &vg.bb_tint_temp, sizeof(float4));
      lighting_hash = hash_bytes(lighting_hash, &vg.link_pad, sizeof(uint4));
    }
    uint64_t sharc_light_hash = lighting_hash;
    for (const LightRecord &l : lights_) {
      sharc_light_hash = hash_bytes(sharc_light_hash, &l.position_type, sizeof(l.position_type));
      sharc_light_hash = hash_bytes(
          sharc_light_hash, &l.direction_power, sizeof(l.direction_power));
      sharc_light_hash = hash_bytes(sharc_light_hash, &l.spot_flags, sizeof(l.spot_flags));
      sharc_light_hash = hash_bytes(sharc_light_hash, &l.area_right, sizeof(l.area_right));
      sharc_light_hash = hash_bytes(sharc_light_hash, &l.area_up, sizeof(l.area_up));
    }
    /* Reconnecting the prefix cannot re-evaluate a cached incident radiance suffix.
     * Reject that temporal proposal on lighting changes, independently of denoiser
     * history. The current frame's initial and spatial sampling are still valid. */
    const bool radiance_changed = sharc_light_hash != history_.last_sharc_light_hash;
    restir_reset_pending_ |= radiance_changed;
    if (has_surface_view_ && radiance_changed) {
      surface_lighting_dirty_ = true;
    }
    if (history_.nrd_session_started && lighting_hash != history_.last_lighting_hash) {
      /* 仅当灯光数量变化（增/删灯）时才重置 NRD/DLSS 历史；调亮度/色温/Volume 滑块时只快速衰减 SHaRC，避免拖滑块沸腾。 */
      if (lc != history_.last_light_count) {
        lighting_reset_pending_ = true;
      }
      sharc_decay_pending_ = true;
    }
    else if (history_.nrd_session_started && radiance_changed) {
      /* 仅光源或自发光分布变化时才快速衰减 SHaRC 历史，避免移动几何体误清空静态场景缓存。 */
      sharc_decay_pending_ = true;
    }
    history_.last_light_count = lc;
    history_.last_lighting_hash = lighting_hash;
    history_.last_sharc_light_hash = sharc_light_hash;
    }
  }

  const bool materials_pending = inst_.materials.queued_shaders_count > 0 ||
                                 inst_.materials.queued_textures_count > 0;
  if (materials_pending) {
    last_depsgraph_update_ = 0;
  }
  if (scene_only_) {
    return;
  }

  /* Offline rendering waits for all materials before tracing. A later incremental
   * sync can reuse the CPU scene, so publish even when skip_sync_ is now true. */
  if (light_upload_pending_ && (inst_.is_viewport() || !materials_pending)) {
    ScopedTelemetrySample ml_sample(inst_.telemetry, TelemetryStageId::PTSyncMaterialsLights);
    const uint analytical_light_count = data_buf_.analytical_light_count;
    const uint cluster_base = analytical_light_count + uint(emissive_lights_.size());
    Vector<LocalLightBounds> mesh_light_bounds;
    mesh_light_bounds.reserve(emissive_light_bounds_.size() + emissive_cluster_bounds_.size());
    for (LocalLightBounds eb : emissive_light_bounds_) {
      eb.light_index += analytical_light_count;
      mesh_light_bounds.append(eb);
    }
    for (LocalLightBounds cb : emissive_cluster_bounds_) {
      cb.light_index += cluster_base;
      mesh_light_bounds.append(cb);
    }
    light_buf_.push_update();

    build_light_bvh(mesh_light_bounds);
    data_buf_.light_bvh_node_count = uint(light_bvh_nodes_.size());
    data_buf_.sun_light_count = uint(sun_light_indices_.size());
    local_unshadowed_bounds_.clear_and_shrink();
    local_shadowed_bounds_.clear_and_shrink();
    light_bvh_nodes_.clear_and_shrink();
    light_bvh_indices_.clear_and_shrink();
    light_upload_pending_ = false;
  }

  /* Only the synchronized scene knows which compute shader to request. Re-evaluate this
   * even when a static view reuses the TLAS, since the volume feature can be toggled. */
  const bool has_world_vol = (math::length(data_buf_.world_vol_scatter_g.xyz()) +
                              math::length(data_buf_.world_vol_absorb_em.xyz()) +
                              math::length(data_buf_.world_vol_emission.xyz())) > 1e-6f;
  const bool use_volume = (path_tracing_features(inst_.scene->eevee) &
                           PATHTRACING_EEVEE_FEATURE_VOLUME) != 0;
  const bool has_vdb = (inst_.scene->eevee.pathtracing_volume_mode ==
                        PATHTRACING_EEVEE_VOLUME_SPARSE_LPV) &&
                       !pt_volume_.grids_.is_empty();
  has_volumes_ = use_volume &&
                 (has_world_vol || !volumes_.is_empty() || has_vdb || has_gpu_froxel_volumes_);
  if (!has_vdb) {
    data_buf_.vol_lpv_dims_count.w = 0u;
    data_buf_.vol_lpv_params = uint4(0u);
  }
#ifdef WITH_EEVEE_PT_SER
  pipeline_pending_ = !request_viewport_pipelines();
#endif

  denoising_range_ = std::max(10.0f, inst_.camera.data_get().clip_far * 2.0f);

  composite_denoised_tx_ = inst_.render_buffers.nrd_output_tx;
  composite_fallback_mask_tx_ = reuse_dummy_uint_tx_;
  if (reuse_dummy_uint_tx_.ensure_2d(
          gpu::TextureFormat::UINT_32,
          int2(1),
          GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE))
  {
    reuse_dummy_uint_tx_.clear(uint4(0u));
  }
  if (reuse_dummy_uarray_tx_.ensure_2d_array(
          gpu::TextureFormat::UINT_32_32_32_32,
          int2(1),
          2,
          GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE))
  {
    reuse_dummy_uarray_tx_.clear(uint4(0u));
  }
  composite_fallback_mask_tx_ = reuse_dummy_uint_tx_;

  composite_pass_.init();
  composite_pass_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);
  composite_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_COMPOSITE));
  composite_pass_.bind_ssbo("in_aux_buf", &aux_buf_);
  composite_pass_.bind_ssbo("in_primary_surface_buf", &primary_surface_buf_);
  composite_pass_.bind_ubo("pathtracing_data", &data_buf_);
  composite_pass_.bind_texture("primary_tx", &primary_emission_tx_);
  composite_pass_.bind_resources(inst_.gbuffer);
  composite_pass_.bind_resources(inst_.uniform_data);
  composite_pass_.bind_resources(inst_.volume.result);
  composite_pass_.bind_texture("refraction_background_tx", &refraction_background_tx_);
  composite_pass_.bind_texture("transmission_tx", &gbuf_trans_tx_);
  composite_pass_.bind_texture("fallback_mask_tx", &composite_fallback_mask_tx_);
  composite_pass_.push_constant("background_resolved", &refraction_background_resolved_);
  composite_pass_.bind_texture("components_tx", &inst_.render_buffers.pt_components_tx);
  composite_pass_.bind_texture("hiz_tx", &inst_.hiz_buffer.front.ref_tx_);
  composite_pass_.bind_image("in_radiance_img", &inst_.render_buffers.nrd_diffuse_tx);
  composite_pass_.bind_image("in_radiance_spec_img", &inst_.render_buffers.nrd_specular_tx);
  const GPUSamplerState linear = {GPU_SAMPLER_FILTERING_LINEAR};
  composite_pass_.bind_texture("denoised_tx", &composite_denoised_tx_, linear);
  composite_pass_.bind_image("in_denoised_spec_img", &inst_.render_buffers.nrd_output_specular_tx);
  composite_pass_.bind_image("in_denoised_diff_sh1_img",
                             &inst_.render_buffers.nrd_output_diffuse_sh1_tx);
  composite_pass_.bind_image("in_denoised_spec_sh1_img",
                             &inst_.render_buffers.nrd_output_specular_sh1_tx);
  composite_pass_.bind_texture("nrd_normal_roughness_tx",
                               &inst_.render_buffers.nrd_normal_roughness_tx);
  composite_pass_.bind_image("in_direct_img", &inst_.render_buffers.nrd_direct_tx);
  composite_pass_.bind_image("in_shadow_img", &inst_.render_buffers.nrd_shadow_output_tx);
  /* R32F viewZ, so the composite's sky test matches NRD's own denoising-range test. */
  composite_pass_.bind_image("in_viewz_img", &inst_.render_buffers.nrd_viewz_tx);
  composite_pass_.push_constant("denoising_range", denoising_range_);
  /* Newly added DNA fields read as zero in files saved before they existed. */
  const int channels = inst_.scene->eevee.pathtracing_channels_initialized ?
                           inst_.scene->eevee.pathtracing_channels :
                           15;
  composite_pass_.push_constant("raw_only", denoise_enabled() ? 0.0f : 1.0f);
  composite_pass_.push_constant("debug_view", debug_view_);
  composite_pass_.push_constant(
      "use_direct", (channels & PATHTRACING_EEVEE_CHANNEL_DIRECT) ? 1.0f : 0.0f);
  composite_pass_.push_constant(
      "use_diffuse", (channels & PATHTRACING_EEVEE_CHANNEL_DIFFUSE) ? 1.0f : 0.0f);
  composite_pass_.push_constant(
      "use_specular", (channels & PATHTRACING_EEVEE_CHANNEL_SPECULAR) ? 1.0f : 0.0f);
  composite_pass_.push_constant(
      "dlss_rcas",
      resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_DLSS_RR ?
          float(inst_.scene->eevee.pathtracing_dlss_rcas) * 0.01f :
          0.0f);
  composite_pass_.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  caustic_pass_.init();
  caustic_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_CAUSTICS));
  caustic_pass_.bind_ubo("pathtracing_data", &data_buf_);
  caustic_pass_.bind_ssbo("instance_buf", &instance_buf_);
  caustic_pass_.bind_ssbo("primitive_buf", &primitive_buf_);
  caustic_pass_.bind_ssbo("material_buf", &material_buf_);
  caustic_pass_.bind_ssbo("light_buf", &light_buf_);
  caustic_pass_.bind_ssbo("out_caustic_buf", &caustic_buf_);
  caustic_pass_.bind_tlas("scene_as", tlas_.get());
  const int c_grid = std::clamp(int(data_buf_.pt_tuning.z), 64, 512);
  caustic_pass_.dispatch(int3(c_grid / 8, c_grid / 8, 1));
  caustic_pass_.barrier(GPU_BARRIER_SHADER_STORAGE);

  /* sharc_resolve_pass_ 挪到 render() 中并绑定 sync_img，确保与 RTDispatchNode 在 VKRenderGraph 内严格串行。 */
  /* G-Buffer 解包 pass 已挪到 render()：end_sync 时 render_buffers.extent_get() 仍为
   * (0,0), 在这里分配会得到 0×0 纹理并派发 0 组。 */
}

bool PathTracingModule::realtime_1spp() const
{
  if (!enabled_) {
    return false;
  }
  if (inst_.scene->eevee.pathtracing_preset == PATHTRACING_EEVEE_PRESET_REFERENCE) {
    return false;
  }
  if (!inst_.scene->eevee.pathtracing_feature_initialized) {
    return false;
  }
  return (inst_.scene->eevee.pathtracing_feature_flags &
          PATHTRACING_EEVEE_FEATURE_REALTIME_1SPP) != 0;
}

bool PathTracingModule::denoise_enabled() const
{
  if (!enabled_ || sequence_unbiased_final()) {
    return false;
  }
  const bool is_ref_preset =
      (inst_.scene->eevee.pathtracing_preset == PATHTRACING_EEVEE_PRESET_REFERENCE);
  const int channels = inst_.scene->eevee.pathtracing_channels_initialized ?
                           inst_.scene->eevee.pathtracing_channels :
                           15;
  if (is_ref_preset || (channels & PATHTRACING_EEVEE_CHANNEL_DENOISE) == 0 ||
      std::getenv("EEVEE_PT_NO_NRD") != nullptr)
  {
    return false;
  }
  const int denoiser_pref = inst_.scene->eevee.pathtracing_feature_initialized ?
                                inst_.scene->eevee.pathtracing_denoiser_backend :
                                PATHTRACING_EEVEE_DENOISER_AUTO;
  return denoiser_pref != PATHTRACING_EEVEE_DENOISER_NONE;
}

void PathTracingModule::resolve_denoiser(bool /*preview*/)
{
  resolved_denoiser_ = PATHTRACING_EEVEE_DENOISER_NONE;
  reconstruction_pending_ = false;
#ifdef WITH_VULKAN_BACKEND
  denoiser_inputs_pending_ = false;
  if (!denoise_enabled()) {
    return;
  }
  resolved_denoiser_ = PATHTRACING_EEVEE_DENOISER_NRD_SH;
  const int backend = inst_.scene->eevee.pathtracing_feature_initialized ?
                          inst_.scene->eevee.pathtracing_denoiser_backend :
                          PATHTRACING_EEVEE_DENOISER_AUTO;
  const bool oidn3 = backend == PATHTRACING_EEVEE_DENOISER_OIDN3;
  const bool retry_pref = PathTracingEEVEE_DenoiserBackend(backend) !=
                          history_.prev_user_denoiser_pref;
  if (!retry_pref && (oidn3 ? oidn3_runtime_failed_ : dlss_rr_runtime_failed_)) {
    return;
  }
  if (backend == PATHTRACING_EEVEE_DENOISER_AUTO) {
    /* Option A: Prefer DLSS-RR whenever available, including scenes with NPR components
     * (resolve_components handles split lighting reconstruction cleanly). Fall back to
     * NRD_SH only when DLSS-RR is unavailable or fails at runtime. */
  }
  else if (!oidn3 && backend != PATHTRACING_EEVEE_DENOISER_DLSS_RR) {
    return;
  }
  const bool wait = !inst_.is_viewport() || inst_.is_viewport_image_render || inst_.is_image_render;
  const gpu::DlssRrStatus status = oidn3 ? gpu::oidn3_request(wait) : gpu::dlss_rr_request(wait);
  reconstruction_pending_ = status == gpu::DlssRrStatus::Pending;
  if (status == gpu::DlssRrStatus::Ready) {
    resolved_denoiser_ = oidn3 ? PATHTRACING_EEVEE_DENOISER_OIDN3 :
                                 PATHTRACING_EEVEE_DENOISER_DLSS_RR;
  }
#endif
}

bool PathTracingModule::use_direct_reconstruction() const
{
  const bool film_transparent = (inst_.scene != nullptr && inst_.scene->r.alphamode == R_ALPHAPREMUL);
  return use_reconstruction() && resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_OIDN3 &&
         !oidn3_runtime_failed_ && !debug_view_active() && !film_transparent &&
         !inst_.pipelines.needs_pt_components && !inst_.camera.is_panoramic() &&
         inst_.film.scaling_factor_get() == 1 && !inst_.dlss_sr.active();
}

bool PathTracingModule::use_shared_lighting() const
{
  return inst_.pipelines.needs_pt_global_components && denoise_enabled() && !use_reconstruction();
}

bool PathTracingModule::can_decouple_coverage() const
{
  if (!enabled_ || std::getenv("EEVEE_PT_NO_DECOUPLED_COVERAGE") != nullptr) {
    return false;
  }
  if (has_shadow_catcher_ || use_camera_alpha_peel()) {
    return false;
  }
  if (has_volumes_ && !inst_.volume.use_raster_volume()) {
    return false;
  }
  if (!use_shared_lighting()) {
    return false;
  }
  const int2 full_extent = inst_.film.render_extent_get();
  return full_extent.x > 0 && full_extent.y > 0 && trace_extent_get(full_extent) == full_extent;
}

/* Resolve the diagnostic override before sizing the trace textures, so NGX and the
 * path tracer always use the same preset. */
static int dlss_rr_preset_get(const SceneEEVEE &settings)
{
  if (const char *preset = std::getenv("EEVEE_PT_DLSS_PRESET")) {
    switch (preset[0]) {
      case 'D':
      case 'd':
        return 1;
      case 'E':
      case 'e':
        return 2;
      case '0':
        return 3;
    }
  }
  return settings.pathtracing_dlss_preset;
}

int2 PathTracingModule::trace_extent_get(const int2 &full_extent) const
{
  if (!enabled_ || sequence_unbiased_final()) {
    return full_extent;
  }
  const SceneEEVEE &settings = inst_.scene->eevee;
  const char scale_mode = inst_.is_viewport() ? settings.pathtracing_viewport_scale :
                                                settings.pathtracing_render_scale;
  float scale = 1.0f;
  switch (scale_mode) {
    case PATHTRACING_EEVEE_SCALE_100:
      scale = 1.0f;
      break;
    case PATHTRACING_EEVEE_SCALE_75:
      scale = 0.75f;
      break;
    case PATHTRACING_EEVEE_SCALE_67:
      scale = 2.0f / 3.0f;
      break;
    case PATHTRACING_EEVEE_SCALE_50:
      scale = 0.5f;
      break;
  }
  int2 trace_extent(std::max(1, int(std::round(float(full_extent.x) * scale))),
                    std::max(1, int(std::round(float(full_extent.y) * scale))));
  if (scale_mode == PATHTRACING_EEVEE_SCALE_75 &&
      resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_DLSS_RR && (full_extent.x & 1) &&
      (full_extent.y & 1))
  {
    /* NGX 310.9.16 preset F can produce HDR spikes even for uniform input at 3/4 scale
     * when both output dimensions are odd. The driver default may also select F.
     * Trace an extra row to avoid that ratio while preserving the row width, full
     * output and jitter sequence. Only a one-pixel-high film needs a column instead. */
    const int preset = dlss_rr_preset_get(settings);
    if (preset == 0 || preset == 3) {
      if (trace_extent.y < full_extent.y) {
        trace_extent.y++;
      }
      else if (trace_extent.x < full_extent.x) {
        trace_extent.x++;
      }
    }
  }
  return trace_extent;
}

gpu::RTPipeline *PathTracingModule::trace_pipeline_get(bool *r_pending)
{
  if (r_pending) {
    *r_pending = false;
  }
#ifdef WITH_EEVEE_PT_SER
  /* A completed request can still fail at driver compilation or SBT creation. Consume
   * it while polling so the matching Compute fallback joins the same cancellable wait. */
  auto acquire = [&](gpu::RTPipeline *&slot, auto request, auto create, auto... args) {
    if (slot != nullptr) {
      return true;
    }
    /* A failed program leaves the device cache on create(). Keep another instance from
     * consuming it between our ready check and create, which would start a blocking retry. */
    static std::mutex consume_mutex;
    std::unique_lock lock(consume_mutex, std::defer_lock);
    if (r_pending) {
      if (!lock.try_lock() || !request(args...)) {
        *r_pending = true;
        return false;
      }
    }
    else {
      lock.lock();
    }
    slot = create(args...);
    return true;
  };
  if (use_ser_pipeline()) {
    const SerShader shader = trace_ser_shader();
    const Span<uint32_t> miss(reinterpret_cast<const uint32_t *>(&datatoc_pt_miss_spv[0][0]),
                              datatoc_pt_miss_spv_size / 4);
    const Span<uint32_t> hit(reinterpret_cast<const uint32_t *>(&datatoc_pt_closesthit_spv[0][0]),
                             datatoc_pt_closesthit_spv_size / 4);
    if (!acquire(shader.pipeline,
                 gpu::GPU_rt_pipeline_request,
                 gpu::GPU_rt_pipeline_create,
                 shader.name,
                 shader.raygen_spv,
                 miss,
                 hit))
    {
      return nullptr;
    }
    if (shader.pipeline != nullptr && shader.pipeline->is_valid()) {
      return shader.pipeline;
    }
  }
  if (GPU_ray_query_support()) {
    const ComputeShader shader = trace_compute_shader();
    if (acquire(shader.pipeline,
                gpu::GPU_rt_compute_pipeline_request,
                gpu::GPU_rt_compute_pipeline_create,
                shader.name,
                shader.spv) &&
        shader.pipeline != nullptr && shader.pipeline->is_valid())
    {
      return shader.pipeline;
    }
  }
#endif
  return nullptr;
}

bool PathTracingModule::use_camera_alpha_peel() const
{
  /* Accepted and rejected samples must use the same coverage estimator. A rejected layer
   * leaves only the background in the G-buffer. Media also need each sample's own depth. */
  return has_deferred_alpha_ && !has_volumes_ && !inst_.pipelines.needs_pt_components &&
         !inst_.pipelines.deferred.needs_raster_alpha() && inst_.scene->r.alphamode != R_ALPHAPREMUL;
}

void PathTracingModule::capture_camera_background()
{
  if (!tlas_ || !use_camera_alpha_peel()) {
    return;
  }
  /* The camera world can differ from the indirect environment. Borrow the emission snapshot
   * until unpack has read the background behind surviving dithered samples. */
  primary_emission_tx_.ensure_2d(RenderBuffers::color_format,
                                 inst_.render_buffers.extent_get(),
                                 GPU_TEXTURE_USAGE_GENERAL);
  GPU_texture_copy(primary_emission_tx_, inst_.render_buffers.combined_tx);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_FRAMEBUFFER);
}

void PathTracingModule::unpack_gbuffer(draw::View &view,
                                       const int2 trace_extent,
                                       gpu::Texture *fallback_mask_tx)
{
  const eGPUTextureUsage unpack_usage = eGPUTextureUsage(
      GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  gbuf_pos_t_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32, trace_extent, unpack_usage);
  gbuf_norm_rough_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, trace_extent, unpack_usage);
  gbuf_diff_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, trace_extent, unpack_usage);
  gbuf_spec_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, trace_extent, unpack_usage);
  gbuf_emis_trans_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, trace_extent, unpack_usage);
  gbuf_motion_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, trace_extent, unpack_usage);
  prev_motion_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, trace_extent, unpack_usage);
  hist_age_tx_[0].ensure_2d(gpu::TextureFormat::SFLOAT_32, trace_extent, unpack_usage);
  hist_age_tx_[1].ensure_2d(gpu::TextureFormat::SFLOAT_32, trace_extent, unpack_usage);
  gbuf_trans_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, trace_extent, unpack_usage);

  const int prev_age_slot = hist_age_ping_;
  const int curr_age_slot = 1 - hist_age_ping_;

  unpack_pass_.init();
  unpack_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_GBUF_UNPACK));
  /* Raster motion spans shutter endpoints. Temporal reconstruction consumes the displacement
   * since the last rendered sample, including transitions between shutter intervals. */
  const bool shutter_motion = !inst_.is_viewport() && inst_.motion_blur.is_requested();
  float2 velocity_scale(1.0f, 0.0f);
  if (shutter_motion && (data_buf_.pad0 & PT_DATA_FLAG_USE_DEFORM_MV)) {
    const float dt = inst_.scene->r.cfra + inst_.scene->r.subframe - history_.prev_sample_time;
    const float prev = inst_.velocity.step_time_delta_get(STEP_PREVIOUS, STEP_CURRENT);
    const float next = inst_.velocity.step_time_delta_get(STEP_CURRENT, STEP_NEXT);
    /* Both halves of CameraVelocity::surface_velocity point backwards. */
    velocity_scale = float2(prev > 1e-5f ? dt / prev : 0.0f, next > 1e-5f ? dt / next : 0.0f);
  }
  unpack_pass_.push_constant("shutter_motion", shutter_motion);
  unpack_pass_.push_constant("velocity_scale", velocity_scale);
  if ((data_buf_.pad0 & PT_DATA_FLAG_REFRACTION_LAYER) == 0u) {
    taa_velocity_scale_ = velocity_scale;
    taa_use_deform_mv_ = (data_buf_.pad0 & PT_DATA_FLAG_USE_DEFORM_MV) != 0u;
  }
  unpack_pass_.bind_resources(inst_.gbuffer);
  unpack_pass_.bind_ubo("pathtracing_data", &data_buf_);
  unpack_pass_.bind_ssbo("instance_buf", &instance_buf_);
  unpack_pass_.bind_tlas("scene_as", tlas_.get());
  unpack_pass_.push_constant("use_alpha_peel", use_camera_alpha_peel());
  unpack_pass_.push_constant("use_fallback_mask", fallback_mask_tx != nullptr);
  unpack_pass_.bind_texture("in_depth_tx", &inst_.render_buffers.depth_tx);
  unpack_pass_.bind_texture("in_vector_tx", &inst_.render_buffers.vector_tx);
  unpack_pass_.bind_texture("in_emission_tx", &inst_.render_buffers.combined_tx);
  unpack_pass_.bind_texture("in_camera_background_tx", &primary_emission_tx_);
  gpu::Texture *mask_bind = fallback_mask_tx ? fallback_mask_tx :
                                               reuse_dummy_uint_tx_.gpu_texture();
  unpack_pass_.bind_texture("in_fallback_mask_tx", mask_bind);
  unpack_pass_.bind_texture("in_prev_motion_tx", &prev_motion_tx_);
  unpack_pass_.bind_texture("in_prev_hist_age_tx", &hist_age_tx_[prev_age_slot]);
  unpack_pass_.bind_image("out_pos_t_img", &gbuf_pos_t_tx_);
  unpack_pass_.bind_image("out_norm_rough_img", &gbuf_norm_rough_tx_);
  unpack_pass_.bind_image("out_diff_img", &gbuf_diff_tx_);
  unpack_pass_.bind_image("out_spec_img", &gbuf_spec_tx_);
  unpack_pass_.bind_image("out_emis_trans_img", &gbuf_emis_trans_tx_);
  unpack_pass_.bind_image("out_motion_img", &gbuf_motion_tx_);
  unpack_pass_.bind_image("out_trans_img", &gbuf_trans_tx_);
  unpack_pass_.bind_image("out_hist_age_img", &hist_age_tx_[curr_age_slot]);
  unpack_pass_.bind_ssbo("out_primary_surface_buf", &primary_surface_buf_);
  unpack_pass_.dispatch(int3((trace_extent.x + 7) / 8, (trace_extent.y + 7) / 8, 1));
  unpack_pass_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_TEXTURE_FETCH |
                       GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_UPDATE);
  inst_.manager->submit(unpack_pass_, view);
  /* Restore the full-resolution emission and transmittance for composite and NPR. */
  GPU_texture_copy(primary_emission_tx_, inst_.render_buffers.combined_tx);
  /* Auxiliary layers and sparse coverage-reuse fallback never publish motion/age slots. */
  if (fallback_mask_tx == nullptr && !(data_buf_.pad0 & PT_DATA_FLAG_REFRACTION_LAYER)) {
    hist_age_ping_ = curr_age_slot;
    prev_motion_valid_ = true;
    prev_motion_extent_ = trace_extent;
  }
}

gpu::RTDispatchBindings PathTracingModule::trace_bindings(const bool reconstruct)
{
  const bool has_vdb = data_buf_.vol_lpv_dims_count.w != 0u;
  const bool use_froxel = needs_gpu_froxel_volume();
  gpu::RTDispatchBindings b;
  b.tlas = tlas_.get();
  b.pathtracing_data = static_cast<gpu::UniformBuf *>(data_buf_);
  b.ssbos = {instance_buf_, primitive_buf_, material_buf_, light_buf_,
             aux_buf_, caustic_buf_, tri_aux_buf_, ensure_sharc_buf(),
             light_bvh_buf_, light_bvh_indices_buf_, sun_light_indices_buf_,
             neeat_tile_buf_, volume_buf_, sky_guide_buf_, restir_curr_buf_,
             world_env_cdf_buf_, regir_onion_buf_, primary_surface_buf_, pt_volume_.current_grid_buf(),
             surface_samples_,
             rpte_res_curr_buf_, ensure_rpte_res_prev_buf(), rpte_shift_buf_,
             ensure_rpte_temporal_buf(), rpte_dup_map_buf_, rpte_pairing_buf_, rpte_dual_mv_buf_,
             curve_seg_buf_};
  b.samplers = {gbuf_pos_t_tx_, gbuf_norm_rough_tx_, gbuf_diff_tx_,
                gbuf_spec_tx_, gbuf_emis_trans_tx_, gbuf_motion_tx_,
                world_env_gpu_tx_ ? world_env_gpu_tx_ : dummy_world_env_tx_.gpu_texture(),
                gbuf_trans_tx_, inst_.lights.front_shader_texture()};
  b.bindless_textures = active_mat_textures_;
  b.dummy_texture = dummy_world_env_tx_.gpu_texture();
  b.dummy_3d_texture = pt_volume_.dummy_3d_tx_.gpu_texture();
  b.volume_samplers = {
      has_vdb ? pt_volume_.current_brick_atlas() : b.dummy_3d_texture,
      has_vdb ? pt_volume_.current_indirection() : b.dummy_3d_texture,
      (use_froxel && inst_.volume.properties.scattering_tx_) ?
          inst_.volume.properties.scattering_tx_ :
          b.dummy_3d_texture,
      (use_froxel && inst_.volume.properties.extinction_tx_) ?
          inst_.volume.properties.extinction_tx_ :
          b.dummy_3d_texture,
      (use_froxel && inst_.volume.properties.emission_tx_) ?
          inst_.volume.properties.emission_tx_ :
          b.dummy_3d_texture,
      (has_vdb && pt_volume_.current_has_vel_atlas()) ? pt_volume_.current_vel_atlas() :
                                                        b.dummy_3d_texture};
  /* 必须在 sharc_train 派发前绑定 storage_images，令 VKRenderGraph 产生图像依赖从而严格串行 */
  b.storage_images = {(reconstruct ? inst_.render_buffers.dlss_normal_roughness_tx :
                                     inst_.render_buffers.nrd_normal_roughness_tx)
                          .gpu_texture(),
                      inst_.render_buffers.nrd_viewz_tx.gpu_texture(),
                      inst_.render_buffers.nrd_diffuse_tx.gpu_texture(),
                      inst_.render_buffers.nrd_specular_tx.gpu_texture(),
                      inst_.render_buffers.nrd_motion_tx.gpu_texture(),
                      inst_.render_buffers.nrd_direct_tx.gpu_texture(),
                      inst_.render_buffers.nrd_shadow_tx.gpu_texture(),
                      inst_.render_buffers.nrd_direct_diffuse_tx.gpu_texture(),
                      inst_.render_buffers.nrd_direct_specular_tx.gpu_texture(),
                      inst_.render_buffers.nrd_indirect_diffuse_tx.gpu_texture(),
                      inst_.render_buffers.nrd_indirect_specular_tx.gpu_texture(),
                      inst_.render_buffers.nrd_diffuse_sh1_tx.gpu_texture(),
                      inst_.render_buffers.nrd_specular_sh1_tx.gpu_texture()};
  return b;
}

void PathTracingModule::resolve_components(draw::View &view,
                                           const bool temporal,
                                           DeferredLayer &layer,
                                           const int reuse_mode,
                                           const bool write_cache,
                                           const float2 &reuse_jitter)
{
  RenderBuffers &rb = inst_.render_buffers;
  const RenderBuffersInfoData &passes = rb.data;
  const bool lighting = inst_.pipelines.needs_pt_components || (reuse_mode != 0);
  if (!lighting && !write_cache && passes.normal_id < 0 && passes.position_id < 0 &&
      passes.denoising_normal_id < 0 && passes.denoising_diffuse_albedo_id < 0 &&
      passes.denoising_specular_albedo_id < 0 && passes.denoising_roughness_id < 0)
  {
    return;
  }

  const int2 extent = rb.extent_get();
  const bool refractor = (data_buf_.pad0 & PT_DATA_FLAG_REFRACTION_LAYER) != 0u;
  const bool is_reuse = (reuse_mode != 0);
  const bool shared = (reuse_mode == 1) ? frame_cache_.shared_lighting :
                      (reuse_mode == 2) ? false :
                                          ((data_buf_.pad0 & PT_DATA_FLAG_SHARED_LIGHTING) != 0u);
  const bool filtered = (reuse_mode == 0) && shared &&
                        ((data_buf_.pad0 & PT_DATA_FLAG_RAW_ONLY) == 0u);
  const bool skip_swap = is_reuse || (!refractor && components_history_restored_);
  if (!is_reuse && !refractor) {
    components_history_restored_ = false;
  }
  const bool resized = !is_reuse && !refractor &&
                       prev_components_tx_.ensure_2d_array(
                           gpu::TextureFormat::UINT_32_32_32_32,
                           temporal ? extent : int2(1),
                           2,
                           GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  if (!is_reuse && !refractor && has_saved_main_components_ && refr_components_tx_.is_valid()) {
    draw::Texture::swap(rb.pt_components_tx, refr_components_tx_);
    has_saved_main_components_ = false;
  }
  if (!is_reuse && temporal && !refractor && !skip_swap) {
    draw::Texture::swap(rb.pt_components_tx, prev_components_tx_);
  }

  auto &pass = components_pass_;
  pass.init();
  pass.shader_set(inst_.shaders.static_shader_get(PATHTRACING_COMPONENTS));
  pass.bind_resources(inst_.gbuffer);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_image(RBUFS_COLOR_SLOT, &rb.rp_color_tx);
  pass.bind_image(RBUFS_VALUE_SLOT, &rb.rp_value_tx);
  pass.bind_image("components_img", &rb.pt_components_tx);
  pass.bind_image("diffusion_header_img", &inst_.gbuffer.header_tx);
  pass.bind_image("cache_guide_img",
                  write_cache ? &frame_cache_.guide_tx : &reuse_dummy_uarray_tx_);
  pass.bind_image("fallback_mask_img",
                  is_reuse ? &frame_cache_.fallback_mask_tx : &reuse_dummy_uint_tx_);
  bool32_t diffusion_pass = false;
  pass.push_constant("diffusion_pass", &diffusion_pass);
  pass.bind_texture("depth_tx", &rb.depth_tx);
  pass.bind_texture("diffuse_direct_tx", &rb.nrd_direct_diffuse_tx);
  pass.bind_ssbo("in_aux_buf", &aux_buf_);
  pass.bind_ssbo("in_primary_surface_buf", &primary_surface_buf_);
  pass.bind_texture("shadow_tx", &rb.nrd_shadow_output_tx);
  const bool comp_use_sh = filtered && (data_buf_.vol_pad2 & PT_DATA_FLAG2_NRD_SH) != 0u;
  pass.bind_texture("diffuse_indirect_tx",
                    filtered ? &rb.nrd_output_tx :
                    shared ? &rb.nrd_diffuse_tx : &rb.nrd_indirect_diffuse_tx);
  pass.bind_texture("diffuse_indirect_sh1_tx",
                    filtered ? &rb.nrd_output_diffuse_sh1_tx : &rb.nrd_diffuse_sh1_tx);
  pass.bind_texture("specular_direct_tx", &rb.nrd_direct_specular_tx);
  pass.bind_texture("specular_indirect_tx",
                    filtered ? &rb.nrd_output_specular_tx :
                    shared ? &rb.nrd_specular_tx : &rb.nrd_indirect_specular_tx);
  pass.bind_texture("specular_indirect_sh1_tx",
                    filtered ? &rb.nrd_output_specular_sh1_tx : &rb.nrd_specular_sh1_tx);
  pass.bind_texture("nrd_normal_roughness_tx", &rb.nrd_normal_roughness_tx);
  pass.bind_texture("motion_tx", &gbuf_motion_tx_);
  pass.bind_texture("normal_tx", &gbuf_norm_rough_tx_);
  pass.bind_texture("diffuse_tx", &gbuf_diff_tx_);
  pass.bind_texture("specular_tx", &gbuf_spec_tx_);
  pass.bind_texture("transmission_tx", &gbuf_trans_tx_);
  pass.bind_texture("history_tx",
                    is_reuse ? &frame_cache_.comp_tx : &prev_components_tx_);
  pass.bind_texture("cache_guide_tx",
                    is_reuse ? &frame_cache_.guide_tx : &reuse_dummy_uarray_tx_);
  const bool npr_rr = !is_reuse && temporal && !refractor &&
                      (data_buf_.vol_pad2 & PT_DATA_FLAG2_NPR_RR) != 0u &&
                      (data_buf_.pad0 & PT_DATA_FLAG_RAW_ONLY) == 0u;
  pass.bind_texture("rr_indirect_tx",
                    npr_rr ? &rb.nrd_output_tx : &rb.nrd_diffuse_tx,
                    {GPU_SAMPLER_FILTERING_LINEAR});
  pass.push_constant("rr_inv_exposure", npr_rr ? 1.0f / data_buf_.pt_tuning_f.w : 0.0f);
  pass.push_constant("rr_jitter", float2(data_buf_.curr_jitter));
  const bool rr_accumulating = npr_rr && inst_.sampling.kept_sample_count() > 1 &&
                               !sequence_render_active() && !realtime_1spp() &&
                               !inst_.sampling.interactive_mode() && !inst_.is_playback &&
                               !inst_.is_painting &&
                               (data_buf_.vol_pad2 & PT_DATA_FLAG2_NAVIGATING) == 0u;
  pass.push_constant("rr_accumulating", rr_accumulating);
  pass.push_constant("oidn3", (data_buf_.vol_pad2 & PT_DATA_FLAG2_OIDN3_MODE) != 0u);
  pass.push_constant("use_lighting", lighting);
  pass.push_constant("global_lighting",
                     (reuse_mode == 1) ?
                         (inst_.pipelines.needs_pt_global_components ||
                          frame_cache_.shared_lighting) :
                         (inst_.pipelines.needs_pt_global_components || shared));
  pass.push_constant("denoise", !is_reuse && temporal);
  pass.push_constant("shared_lighting", shared);
  pass.push_constant("use_sh", comp_use_sh);
  pass.push_constant("filter_direct",
                     !is_reuse && temporal && (data_buf_.pad0 & PT_DATA_FLAG_FILTER_DIRECT));
  pass.push_constant("sigma_sun",
                     !is_reuse && filtered && (data_buf_.pad0 & PT_DATA_FLAG_SIGMA_SUN));
  pass.push_constant("split_world_sun", !is_reuse && data_buf_.world_env_params.w > 0.0f);
  pass.push_constant("jitter_delta",
                     (reuse_mode == 1) ? float2(frame_cache_.lighting_jitter - reuse_jitter) :
                                         float2(data_buf_.prev_jitter - data_buf_.curr_jitter));
  pass.push_constant("refraction_layer", refractor);
  pass.push_constant("use_history",
                     !is_reuse && temporal && !refractor && components_history_valid_ && !resized);
  pass.push_constant("weight_albedo",
                     (inst_.view_layer->eevee.denoising_pass_flags &
                      EEVEE_DENOISING_PASS_USE_ALBEDO_ROUGHNESS_WEIGHTING) != 0);
  pass.push_constant("use_restir", (data_buf_.pad0 & PT_DATA_FLAG_USE_RESTIR_GI) != 0u);
  pass.push_constant("reuse_mode", reuse_mode);
  pass.push_constant("write_cache", write_cache);
  pass.dispatch(int3((extent.x + 7) / 8, (extent.y + 7) / 8, 1));
  pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  inst_.manager->submit(pass, view);
  if (reuse_mode != 1 && layer.render_surface_diffusion(view) &&
      (passes.diffuse_color_id >= 0 || passes.specular_color_id >= 0 ||
       passes.diffuse_light_id >= 0 || passes.specular_light_id >= 0 ||
       passes.filter_light != int4(-1)))
  {
    /* Only Film and filter outputs need a second dispatch. Combined and NPR sample the
     * convolved bins directly. Keep the temporal history in unscattered lighting space. */
    diffusion_pass = true;
    inst_.manager->submit(pass, view);
  }
  if (!is_reuse && !refractor) {
    components_history_valid_ = temporal;
  }
}

void PathTracingModule::ensure_active_mat_textures()
{
  /* Reuse the raster image cache and its color management, partial updates and mip chain.
   * Resolve after draw-manager uploads, outside sync (creating mips can bind a shader).
   * The RT descriptor supplies its own sampler, leaving the shared texture unmodified. */
  const auto matches = [](const MatTexSlotEntry &entry, const ImageAvgKey &key) {
    return ImageAvgKey{entry.image, entry.framenr} == key;
  };
  if (!mat_textures_dirty_ && !active_mat_textures_.is_empty() &&
      std::equal(mat_tex_list_.begin(),
                 mat_tex_list_.end(),
                 active_mat_tex_keys_.begin(),
                 active_mat_tex_keys_.end(),
                 matches))
  {
    return;
  }
  for (gpu::Texture *texture : active_mat_textures_) {
    if (texture != nullptr) {
      retired_textures_.append({texture, 4});
    }
  }
  active_mat_textures_.clear();
  active_mat_textures_.reserve(mat_tex_list_.size());
  active_mat_tex_keys_.clear();
  active_mat_tex_keys_.reserve(mat_tex_list_.size());
  for (MatTexSlotEntry &entry : mat_tex_list_) {
    active_mat_tex_keys_.append(ImageAvgKey{entry.image, entry.framenr});
    active_mat_textures_.append(
        BKE_image_acquire_gpu_texture(const_cast<blender::Image *>(entry.image),
                                      entry.has_iuser ? &entry.iuser : nullptr));
  }
  mat_textures_dirty_ = false;
}

void PathTracingModule::invalidate_all_temporal_history()
{
  if (has_saved_main_components_ && refr_components_tx_.is_valid() &&
      inst_.render_buffers.pt_components_tx.is_valid())
  {
    draw::Texture::swap(inst_.render_buffers.pt_components_tx, refr_components_tx_);
  }
  has_saved_main_components_ = false;
  history_reset_pending_ = true;
  lighting_reset_pending_ = true;
  sharc_reset_pending_ = true;
  restir_reset_pending_ = true;
  history_.has_prev = false;
  for (PanoFaceHistory &pf : pano_face_history_) {
    pf.has_prev = false;
  }
  prev_motion_valid_ = false;
  prev_composed_valid_ = false;
  taa_history_valid_ = false;
  inst_.sequence.invalidate_taa_history();
  components_history_valid_ = false;
  frame_cache_.valid = false;
}

void PathTracingModule::invalidate_lighting_history()
{
  lighting_reset_pending_ = true;
  sharc_reset_pending_ = true;
  restir_reset_pending_ = true;
  prev_composed_valid_ = false;
  components_history_valid_ = false;
  frame_cache_.valid = false;
}

void PathTracingModule::render_coverage_reuse(draw::View &view,
                                              draw::Framebuffer &combined_fb,
                                              const float2 &camera_jitter,
                                              DeferredLayer &layer)
{
  RenderBuffers &rb = inst_.render_buffers;
  const int2 extent = rb.extent_get();
  if (!frame_cache_.valid || frame_cache_.extent != extent) {
    return;
  }
  const PathTracingData saved_data = static_cast<const PathTracingData &>(data_buf_);
  struct RestoreDataGuard {
    draw::UniformBuffer<PathTracingData> &buf;
    const PathTracingData &saved;
    ~RestoreDataGuard()
    {
      static_cast<PathTracingData &>(buf) = saved;
      buf.push_update();
    }
  } restore_data_guard{data_buf_, saved_data};

  /* Snapshot this coverage sample's fresh raster emission + transmittance before compositing. */
  primary_emission_tx_.ensure_2d(
      RenderBuffers::color_format, extent, GPU_TEXTURE_USAGE_GENERAL);
  GPU_texture_copy(primary_emission_tx_, rb.combined_tx);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_FRAMEBUFFER);

  /* 1. Surface-matched 3x3 lighting reuse from FrameLightingCache; unmatched pixels mark fallback. */
  {
    ScopedTelemetrySample res_sample(inst_.telemetry, TelemetryStageId::PTResolveComponents);
    resolve_components(view, false, layer, /*reuse_mode=*/1, /*write_cache=*/false, camera_jitter);
  }

  /* 2. Sparse zero-history PT fallback for unmatched pixels (dust, thin silhouettes, sharp specular). */
  const uint cov_idx = uint(inst_.sampling.current_coverage_index());
  data_buf_.curr_jitter = camera_jitter;
  data_buf_.sample_index = frame_cache_.lighting_seed + cov_idx * 97u;
  data_buf_.light_domain_counts.w = data_buf_.sample_index;
  data_buf_.pad0 &= ~(PT_DATA_FLAG_PREV_MOTION_VALID | PT_DATA_FLAG_PREV_COMPOSED_VALID |
                      PT_DATA_FLAG_USE_RESTIR_GI | PT_DATA_FLAG_RESET_RESTIR_GI |
                      PT_DATA_FLAG_RESET_SHARC | PT_DATA_FLAG_DECAY_SHARC |
                      PT_DATA_FLAG_RESET_NEEAT | PT_DATA_FLAG_DLSS_RR_MODE |
                      PT_DATA_FLAG_SHARED_LIGHTING | PT_DATA_FLAG_SIGMA_SUN |
                      PT_DATA_FLAG_FILTER_DIRECT | PT_DATA_FLAG_USE_DEFORM_MV);
  data_buf_.pad0 |= PT_DATA_FLAG_DENOISE_OFF | PT_DATA_FLAG_RAW_ONLY |
                    PT_DATA_FLAG_NPR_COMPONENTS;
  data_buf_.vol_pad2 &= ~(PT_DATA_FLAG2_NRD_SH | PT_SKY_GUIDE_PHASE_MASK |
                          PT_DATA_FLAG2_RIGID_MV | PT_DATA_FLAG2_DIRECT_RECONSTRUCT);
  data_buf_.vol_pad2 |= PT_DATA_FLAG2_COVERAGE_REUSE | PT_DATA_FLAG2_GLOBAL_COMPONENTS;
  data_buf_.world_env_params.z = data_buf_.world_env_params.w = 0.0f;
  data_buf_.sub_sample_params = float4(1.0f, 0.0f, 1.0f, 1.0f);
  data_buf_.push_update();

  if (gpu::RTPipeline *active_rt = trace_pipeline_get()) {
    {
      ScopedTelemetrySample gbuf_sample(inst_.telemetry, TelemetryStageId::PTGBufferUnpack);
      unpack_gbuffer(view, extent, frame_cache_.fallback_mask_tx.gpu_texture());
    }
    {
      ScopedTelemetrySample trace_sample(inst_.telemetry, TelemetryStageId::PTTrace);
      gpu::RTDispatchBindings b = trace_bindings(false);
      b.width = uint32_t(extent.x);
      b.height = uint32_t(extent.y);
      b.pathtracing_data = static_cast<gpu::UniformBuf *>(data_buf_);
      if (!active_rt->dispatch(b)) {
        inst_.raytracing.report_hardware_shadow_error("failed to dispatch PT sparse fallback pass");
        return;
      }
    }
    {
      ScopedTelemetrySample res_sample(inst_.telemetry, TelemetryStageId::PTResolveComponents);
      resolve_components(view, false, layer, /*reuse_mode=*/2, /*write_cache=*/false, camera_jitter);
    }
  }

  /* 3. Composite reused lighting (and sparse fallback pixels) onto this coverage sample. */
  data_buf_.pad0 = frame_cache_.lighting_pad0;
  data_buf_.vol_pad2 = frame_cache_.lighting_vol_pad2 | PT_DATA_FLAG2_COVERAGE_REUSE;
  data_buf_.curr_jitter = camera_jitter;
  data_buf_.push_update();
  combined_fb.bind();
  {
    ScopedTelemetrySample comp_sample(inst_.telemetry, TelemetryStageId::PTComposite);
    composite_denoised_tx_ = frame_cache_.reconstruct ? frame_cache_.rr_beauty_tx.gpu_texture() :
                                                        rb.nrd_output_tx.gpu_texture();
    composite_fallback_mask_tx_ = frame_cache_.fallback_mask_tx.gpu_texture();
    refraction_background_tx_ = primary_emission_tx_;
    refraction_background_resolved_ = false;
    inst_.manager->submit(composite_pass_, view);
    composite_denoised_tx_ = rb.nrd_output_tx.gpu_texture();
    composite_fallback_mask_tx_ = reuse_dummy_uint_tx_.gpu_texture();
  }
}

void PathTracingModule::render(draw::View &view,
                               draw::View &main_view,
                               draw::Framebuffer &combined_fb,
                               const float2 &camera_jitter,
                               DeferredLayer &layer)
{
  if (!enabled_ || !tlas_) {
    return;
  }

  BLI_assert(!light_upload_pending_);
  ensure_active_mat_textures();

  if (can_decouple_coverage() && inst_.sampling.is_coverage_reuse_sample() && frame_cache_.valid &&
      frame_cache_.extent == inst_.render_buffers.extent_get())
  {
    render_coverage_reuse(view, combined_fb, camera_jitter, layer);
    return;
  }
  frame_cache_.valid = false;

  {
    ScopedTelemetrySample surf_sample(inst_.telemetry, TelemetryStageId::PTSurfaceEval);
    evaluate_surfaces(main_view);
  }

  /* NRD requires non-jittered projection matrices. The main view is the unjittered one.
   * Blender's winmat uses OpenGL [-1,1] depth; NRD expects DirectX/Vulkan [0,1]. Convert
   * only the Z row (column-major: row 2 = [col][2]); X/Y/W are unchanged, so the shader's
   * clip.xy/clip.w projection stays identical. */
  float4x4 nrd_world_to_view = main_view.viewmat();
  float4x4 nrd_view_to_clip = main_view.winmat();
  if (!main_view.is_persp()) {
    /* Orthographic navigation puts the view origin inside the scene. Measure depth
     * from the near plane so abs(viewZ) cannot fold the two halves onto each other.
     * Keep the product of both matrices unchanged. */
    const float near_z = main_view.near_clip();
    nrd_world_to_view[3][2] -= near_z;
    nrd_view_to_clip[3] += nrd_view_to_clip[2] * near_z;
  }
  for (int col = 0; col < 4; col++) {
    nrd_view_to_clip[col][2] = 0.5f * nrd_view_to_clip[col][2] + 0.5f * nrd_view_to_clip[col][3];
  }
  const bool is_pano = inst_.camera.is_panoramic();
  const int pano_idx = std::clamp(active_face_, 0, 5);
  float4x4 &hist_w2v = is_pano ? pano_face_history_[pano_idx].prev_world_to_view :
                                 history_.prev_world_to_view;
  float4x4 &hist_v2c = is_pano ? pano_face_history_[pano_idx].prev_view_to_clip :
                                 history_.prev_view_to_clip;
  float2 &hist_jitter = is_pano ? pano_face_history_[pano_idx].prev_jitter : history_.prev_jitter;
  bool &hist_has_prev = is_pano ? pano_face_history_[pano_idx].has_prev : history_.has_prev;
  if (!hist_has_prev) {
    /* Motion vectors are reprojections; store the un-jittered matrices so the shader can
     * project the primary hit consistently between frames without a jitter delta. */
    hist_w2v = nrd_world_to_view;
    hist_v2c = nrd_view_to_clip;
    hist_jitter = camera_jitter;
    hist_has_prev = true;
    camera_moved_ = false;
  }
  else {
    camera_moved_ = (hist_w2v != nrd_world_to_view) || (hist_v2c != nrd_view_to_clip);
  }

  const int2 extent = inst_.render_buffers.extent_get();
  if (extent.x <= 0 || extent.y <= 0) {
    return;
  }
  const int2 trace_extent = trace_extent_get(extent);
  const int feat_flags = active_path_tracing_features(inst_.scene->eevee, *this);
  const bool is_ref_preset =
      (inst_.scene->eevee.pathtracing_preset == PATHTRACING_EEVEE_PRESET_REFERENCE);
  const bool seq_active = sequence_render_active();
  const bool seq_unbiased = sequence_unbiased_final();
  const bool is_navigating = inst_.is_viewport() && !inst_.is_viewport_image_render &&
                             (inst_.is_navigating || inst_.is_transforming);
  const bool cycles_align = (inst_.scene->eevee.pathtracing_cycles_alignment != 0);
  const bool caustic_active = has_caustic_glass_ && !is_ref_preset && !seq_unbiased &&
                              !cycles_align &&
                              ((feat_flags & PATHTRACING_EEVEE_FEATURE_CAUSTICS) != 0);
  const bool use_sharc = (feat_flags & PATHTRACING_EEVEE_FEATURE_SHARC) != 0;
  data_buf_.caustic_bounds_min.w = caustic_active ? 1.0f : 0.0f;

  const size_t needed_aux = std::max<size_t>(1, size_t(trace_extent.x) * size_t(trace_extent.y));
  aux_buf_.resize(needed_aux);
  primary_surface_buf_.resize(needed_aux);
  if (aux_buf_gpu_size_ != needed_aux) {
    aux_buf_.clear_to_zero();
    primary_surface_buf_.clear_to_zero();
    aux_buf_gpu_size_ = needed_aux;
  }

  const size_t needed_caustic = caustic_active ?
                                    std::max<size_t>(1, size_t(trace_extent.x) * size_t(trace_extent.y)) :
                                    1u;
  if (!caustic_buf_initialized_ || caustic_buf_.size() != needed_caustic) {
    caustic_buf_.resize(needed_caustic);
    caustic_buf_.clear_to_zero();
    caustic_buf_initialized_ = true;
  }

  const uint sharc_tw = (uint(trace_extent.x) + 3u) / 4u;
  const uint sharc_th = (uint(trace_extent.y) + 3u) / 4u;
  uint target_sharc_cap = 1u;
  if (use_sharc) {
    const uint64_t tile_budget = uint64_t(sharc_tw) * uint64_t(sharc_th) * 8ull;
    const uint64_t geo_budget = std::max<uint64_t>(65536ull, uint64_t(primitive_buf_.size()) * 2ull);
    const uint64_t wanted = std::clamp<uint64_t>(
        std::max(tile_budget, std::min<uint64_t>(geo_budget, PT_SHARC_CAPACITY)),
        65536ull,
        uint64_t(PT_SHARC_CAPACITY));
    target_sharc_cap = 65536u;
    while (target_sharc_cap < uint(wanted) && target_sharc_cap < PT_SHARC_CAPACITY) {
      target_sharc_cap <<= 1u;
    }
  }
  auto &sharc_buf = ensure_sharc_buf();
  /* A restored allocation carries its own capacity across render instances. */
  if (!sharc_buf_initialized_ || sharc_buf.size() != target_sharc_cap) {
    sharc_buf.resize(target_sharc_cap);
    sharc_buf.clear_to_zero();
    sharc_buf_initialized_ = true;
    sharc_reset_pending_ = true;
  }
  data_buf_.resolution = uint2(trace_extent);
  data_buf_.pt_pad1 = uint(extent.x);
  data_buf_.pt_pad2 = uint(extent.y);
  data_buf_.direct_scale = inst_.sampling.direct_scale();
  data_buf_.indirect_scale = inst_.sampling.indirect_scale();
  /* EEVEE's TAA sample index cycles through a short sequence (0..7) in interactive mode,
   * which would replay the same path tracing noise every 8 frames and defeat NRD's temporal
   * accumulation. Use our own monotonically increasing counter for the RNG seed instead. */
  data_buf_.sample_index = is_pano ? pano_face_history_[pano_idx].frame_counter++ :
                                     history_.frame_counter++;
  const uint debug_flags = uint(std::getenv("EEVEE_PT_DEBUG_FLAGS") ?
                                    std::atoi(std::getenv("EEVEE_PT_DEBUG_FLAGS")) :
                                    0);
  const bool use_rr = std::getenv("EEVEE_PT_USE_RR") &&
                      std::atoi(std::getenv("EEVEE_PT_USE_RR")) != 0;
  /* The denoiser can reproject camera motion and object edits within a projection type. */
  const bool resolution_changed = trace_extent != history_.nrd_extent;
  /* Sampling-state resets are tracked from EEVEE's own sample index, not the RNG counter. */
  const uint eevee_sample_index = uint(inst_.sampling.sample_index());
  /* Sampling::step() increments the CPU index after publishing the zero-based GPU index.
   * begin_render_frame() only restores complete, consecutive animation frames. */
  /* Sampling restarts at 0 whenever the viewport camera or the scene changes. This must reset
   * the EEVEE TAA double-buffer (which reprojects a single combined image and cannot tolerate a
   * teleporting camera), but it must NOT reset the NRD history. NRD-Sample keeps accumulating
   * through camera navigation (frameIndex is continuous, accumulationMode stays CONTINUE) and
   * relies on motion vectors plus normal/depth tests to reject stale history. Clearing NRD on
   * every camera move makes its Specular/Diffuse frame counter restart at 0 forever, so the
   * denoised image never converges and stays noisy. The old "red halo" this workaround hid was
   * actually the emission-proxy demodulation bug, now fixed at the shader level. */
  const bool pending_reset = history_reset_pending_;
  /* Changing path depth invalidates both the denoised image and reused paths,
   * even if no material, light or geometry has changed. */
  const uint2 bounce_limits(data_buf_.max_bounces, data_buf_.pt_tuning.x);
  const bool depth_changed = history_.bounce_limits != bounce_limits;
  const bool lighting_reset = lighting_reset_pending_ || depth_changed;
  sharc_reset_pending_ |= depth_changed;
  history_.bounce_limits = bounce_limits;
  const bool sampling_reset = eevee_sample_index == 1 || pending_reset;
  history_reset_pending_ = false;
  lighting_reset_pending_ = false;
  /* Changing projection type also changes the depth convention and ray footprint. */
  const bool projection_changed = hist_v2c[3][3] != nrd_view_to_clip[3][3];
  const bool new_session = !history_.nrd_session_started || resolution_changed || projection_changed;
  /* Switching between raster coverage and layered camera hits changes the primary surface
   * even when visibility masks and light counts are unchanged. World-space caches can stay. */
  const bool camera_alpha_peel = use_camera_alpha_peel();
  const bool reset_camera_history = new_session || lighting_reset ||
                                    history_.prev_camera_alpha_peel != camera_alpha_peel;
  history_.prev_camera_alpha_peel = camera_alpha_peel;
  if (reset_camera_history) {
    prev_composed_valid_ = false;
  }
  const int channels = inst_.scene->eevee.pathtracing_channels_initialized ?
                           inst_.scene->eevee.pathtracing_channels :
                           15;
  const bool reconstruct = use_reconstruction();
  const bool use_oidn3 = resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_OIDN3;
  const bool shared_lighting = use_shared_lighting();
  const bool disable_nrd = !denoise_enabled();
  constexpr int combined_channels = PATHTRACING_EEVEE_CHANNEL_DIRECT |
                                    PATHTRACING_EEVEE_CHANNEL_DIFFUSE |
                                    PATHTRACING_EEVEE_CHANNEL_SPECULAR;
  const bool use_sss = (feat_flags & PATHTRACING_EEVEE_FEATURE_SSS) != 0;
  const bool filter_scatter_sun = (last_sync_had_curves_ || use_sss) &&
                                  !sun_light_indices_.is_empty() && !disable_nrd &&
                                  !reconstruct && !shared_lighting && !debug_view_active() &&
                                  (channels & combined_channels) == combined_channels &&
                                  data_buf_.direct_scale == data_buf_.indirect_scale;
  const int user_pt_spp = (realtime_1spp() || sequence_fast_1spp() ||
                           inst_.scene->eevee.pathtracing_debug_view != 0 ||
                           inst_.scene->eevee.pathtracing_samples_initialized == 0) ?
                              1 :
                              std::clamp(inst_.scene->eevee.pathtracing_samples_per_pixel, 1, 16);
  const int pt_spp = inst_.sampling.is_decoupled_coverage_active() ?
                         inst_.sampling.plan().paths_per_evaluation :
                         ((user_pt_spp > 1) ? user_pt_spp :
                                              std::max(1, inst_.sampling.auto_pt_spp()));
  /* NRD SIGMA 5x5 penumbra estimation dilates fine wire-mesh shadows in viewport and
   * adds 5 GPU dispatches/frame. Route sun direct light through primary direct sampling
   * in both viewport and F12 for 1:1 sharpness and parity. */
  const LightRecord *sun = sun_light_indices_.size() == 1 ?
                               &lights_[sun_light_indices_[0]] :
                               nullptr;
  const float3 to_sun = sun ? -float3(sun->direction_power) : float3(0.0f);
  const bool sigma_sun = false;
  /* The receiver velocity cannot track an independently moving occluder. When Film has
   * several samples and local lights are enumerated, reconstruct their diffuse term in the
   * current frame. In a sequence without moving occluders, keep the finite-light sampling
   * noise in NRD history instead of exposing a new estimate on every Film frame. */
  const bool split_local_diffuse = !disable_nrd && !reconstruct &&
                                   !inst_.pipelines.needs_pt_components && !sigma_sun &&
                                   (!seq_active || has_moving_instance_ ||
                                    inst_.sampling.has_multiple_shutter_steps()) &&
                                   !is_navigating && !realtime_1spp() &&
                                   !debug_view_active() &&
                                   (channels & combined_channels) == combined_channels &&
                                   data_buf_.direct_scale == data_buf_.indirect_scale &&
                                   data_buf_.light_domain_counts.y > 0 &&
                                   data_buf_.light_domain_counts.y <= PT_MAX_ENUM_SHADOWED_LIGHTS &&
                                   data_buf_.light_domain_counts.x <= PT_MAX_ENUM_UNSHADOWED_LIGHTS &&
                                   (inst_.sampling.kept_sample_count() >= 4 ||
                                    (inst_.is_viewport() && inst_.scene->eevee.taa_samples == 0));
  /* SIGMA and the sharp HDR contribution share the fourth diffuse guide component. */
  const bool env_cdf_active = (data_buf_.world_env_params.x > 0.5f) && world_env_cdf_valid_;
  const bool split_world_sun = env_cdf_active && world_sun_table_.y > 0 && !disable_nrd &&
                               !reconstruct && !sigma_sun && !debug_view_active();
  data_buf_.world_env_params.z = split_world_sun ? float(world_sun_table_.x) : 0.0f;
  data_buf_.world_env_params.w = split_world_sun ? float(world_sun_table_.y) : 0.0f;
  /* A raw frame advances the camera and can consume a lighting change without
   * updating the denoiser's history. Never reproject across that gap. */
  const bool denoiser_switched = history_.has_denoiser_prev != !disable_nrd ||
                                 history_.prev_denoiser != resolved_denoiser_ ||
                                 history_.prev_shared_lighting != shared_lighting ||
                                 history_.prev_filter_scatter_sun != filter_scatter_sun ||
                                 history_.prev_split_world_sun != split_world_sun ||
                                 history_.prev_split_local_diffuse != split_local_diffuse ||
                                 history_.prev_sigma_sun != sigma_sun;
  history_.prev_split_world_sun = split_world_sun;
  history_.prev_split_local_diffuse = split_local_diffuse;
  history_.prev_sigma_sun = sigma_sun;
  history_.prev_filter_scatter_sun = filter_scatter_sun;
  history_.prev_denoiser = resolved_denoiser_;
  history_.prev_shared_lighting = shared_lighting;
  history_.has_denoiser_prev = false;

  const bool use_neeat = !is_ref_preset && ((feat_flags & PATHTRACING_EEVEE_FEATURE_NEEAT) != 0);
  const bool use_regir = use_neeat && (inst_.scene->eevee.pathtracing_light_sampling == 0) &&
                         (data_buf_.light_bvh_roots.w != PT_BVH_ROOT_INVALID) &&
                         (data_buf_.light_count > data_buf_.sun_light_count + 8u);

  const float sharc_ui_scale = std::clamp(data_buf_.pt_tuning_f.x, 0.25f, 4.0f);
  const float eff_sharc_scale = auto_sharc_scale_ * sharc_ui_scale;
  data_buf_.sharc_auto_params.x = auto_sharc_scale_;
  data_buf_.sharc_auto_params.y = env_cdf_active ? 1.0f : 0.0f;

  if (use_sharc && (!prev_use_sharc_ ||
                    fabsf(eff_sharc_scale - history_.prev_sharc_scale_eff) > 1e-4f ||
                    fabsf(data_buf_.pt_tuning_f.y - history_.prev_sharc_roughness) > 1e-4f))
  {
    sharc_reset_pending_ = true;
  }
  prev_use_sharc_ = use_sharc;
  history_.prev_sharc_scale_eff = eff_sharc_scale;
  history_.prev_sharc_roughness = data_buf_.pt_tuning_f.y;

  /* 旧 BSL ReSTIR GI 已被 Stage C2 4-Pass ReSTIR PT-E 替代，仅留 1 槽占位以省去多余显存 */
  const bool viewport_nonblocking_aux = inst_.is_viewport() && !inst_.is_viewport_image_render;
  const bool use_restir_gi_wanted = (feat_flags & PATHTRACING_EEVEE_FEATURE_RESTIR_GI) != 0;
  bool rpte_ready = true;
#ifdef WITH_EEVEE_PT_SER
  if (use_restir_gi_wanted && viewport_nonblocking_aux && GPU_ray_query_support()) {
    auto poll_rpte = [](gpu::RTPipeline *slot, const char *pname, const char *spv_ptr, int spv_sz) {
      return slot != nullptr ||
             gpu::GPU_rt_compute_pipeline_request(
                 pname, Span<uint32_t>(reinterpret_cast<const uint32_t *>(spv_ptr), spv_sz / 4));
    };
    rpte_ready = poll_rpte(rpte_dupmap_pipe_, "EEVEE_RPTE_DUP", &datatoc_pt_rpte_dupmap_spv[0][0], datatoc_pt_rpte_dupmap_spv_size) &&
                 poll_rpte(rpte_temporal_pipe_, "EEVEE_RPTE_TMP", &datatoc_pt_rpte_temporal_spv[0][0], datatoc_pt_rpte_temporal_spv_size) &&
                 poll_rpte(rpte_spatial_pipe_, "EEVEE_RPTE_SPA", &datatoc_pt_rpte_spatial_spv[0][0], datatoc_pt_rpte_spatial_spv_size) &&
                 poll_rpte(rpte_resolve_pipe_, "EEVEE_RPTE_RES", &datatoc_pt_rpte_resolve_spv[0][0], datatoc_pt_rpte_resolve_spv_size);
  }
#endif
  const bool use_restir_gi = use_restir_gi_wanted && rpte_ready;

  /* Guide ordinary RR camera lighting only. Other passes consume the original environment
   * sample or its density (visibility ratios, path replay, split lighting). */
  const bool guide_sky = resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_DLSS_RR &&
                         !disable_nrd && env_cdf_active && !split_world_sun &&
                         !inst_.pipelines.needs_pt_components && !shared_lighting &&
                         inst_.render_buffers.data.shadow_id < 0 && !use_restir_gi_wanted &&
                         !has_volumes_ && data_buf_.vol_lpv_dims_count.w == 0u &&
                         !debug_view_active() && !inst_.camera.is_panoramic() &&
                         !is_ref_preset && !seq_unbiased &&
                         (channels & combined_channels) == combined_channels;
  uint sky_phase = 0u;
  if (guide_sky) {
    const int2 tiles = math::divide_ceil(trace_extent, int2(PT_SKY_GUIDE_TILE));
    sky_guide_buf_.resize((int64_t(tiles.x) * tiles.y * 3 + 3) & ~int64_t(3));
    sky_phase = sky_guide_phase_;
    const bool keep_seq_1spp_guide = seq_active && inst_.sampling.kept_sample_count() == 1 &&
                                     history_.nrd_session_started && !sequence_cut_detected_ &&
                                     !reset_camera_history && !denoiser_switched;
    if (!sky_phase || reset_camera_history || denoiser_switched ||
        (sampling_reset && !keep_seq_1spp_guide))
    {
      sky_guide_buf_.clear_to_zero();
      sky_phase = 1u;
    }
  }
  else {
    sky_guide_buf_.resize(4);
  }
  /* Do not publish a partially updated bank on pipeline creation or dispatch failure. */
  sky_guide_phase_ = 0u;
  const size_t needed_restir = 1u;
  if (restir_buf_gpu_size_ != needed_restir) {
    restir_curr_buf_.resize(needed_restir);
    restir_hist_buf_[0].resize(needed_restir);
    restir_hist_buf_[1].resize(needed_restir);
    restir_curr_buf_.clear_to_zero();
    restir_hist_buf_[0].clear_to_zero();
    restir_hist_buf_[1].clear_to_zero();
    restir_buf_gpu_size_ = needed_restir;
  }

  const size_t needed_rpte = use_restir_gi ? needed_aux : 4u;
  auto &rpte_prev = ensure_rpte_res_prev_buf();
  auto &rpte_temporal = ensure_rpte_temporal_buf();
  const bool rpte_size_mismatch = rpte_px_size_ != needed_rpte ||
                                  size_t(rpte_res_curr_buf_.size()) != needed_rpte ||
                                  size_t(rpte_prev.size()) != needed_rpte ||
                                  size_t(rpte_temporal.size()) != needed_rpte ||
                                  size_t(rpte_shift_buf_.size()) != needed_rpte * 3u;
  if (rpte_size_mismatch) {
    /* VKStorageBuffer / VKTexture already retire old GPU handles via device.resources.deref_resource
     * until timeline completion, so no mid-frame GPU_finish() stall is needed here. */
    const bool keep_restored_rpte =
        rpte_history_restored_ && use_restir_gi &&
        size_t(rpte_prev.size()) == needed_rpte &&
        size_t(rpte_temporal.size()) == needed_rpte;
    rpte_res_curr_buf_.resize(needed_rpte);
    rpte_shift_buf_.resize(needed_rpte * 3u);
    rpte_dup_map_buf_.resize((needed_rpte + 3u) & ~size_t(3u));
    rpte_dual_mv_buf_.resize((needed_rpte + 3u) & ~size_t(3u));
    rpte_res_curr_buf_.clear_to_zero();
    rpte_shift_buf_.clear_to_zero();
    rpte_dup_map_buf_.clear_to_zero();
    rpte_dual_mv_buf_.clear_to_zero();
    if (!keep_restored_rpte) {
      rpte_prev.resize(needed_rpte);
      rpte_temporal.resize(needed_rpte);
      rpte_prev.clear_to_zero();
      rpte_temporal.clear_to_zero();
      restir_reset_pending_ = true;
    }
    rpte_px_size_ = needed_rpte;
    rpte_history_restored_ = false;
  }

  const bool reset_restir_now = reset_camera_history || restir_reset_pending_ ||
                                (sequence_cut_detected_ && eevee_sample_index == 1) ||
                                (use_restir_gi && !prev_use_restir_gi_);
  prev_use_restir_gi_ = use_restir_gi;
  restir_reset_pending_ = false;

  /* Only the active ReSTIR spatial passes read the pairing table. A new image render
   * creates a new instance, so avoid uploading it for ordinary PT. */
  if (use_restir_gi && !rpte_pairing_uploaded_) {
    /* The random permutations are scene independent. Build them once per process. */
    static const auto packed_tables = []() {
      constexpr int kPairDims[3] = {254, 230, 210};
      constexpr size_t kTotalPairElems = 254 * 254 + 230 * 230 + 210 * 210;
      std::vector<int32_t> packed_tables(kTotalPairElems, 0);
      size_t write_off = 0;
      auto rng_step = [](uint32_t &s) -> uint32_t {
        s = s * 747796405u + 2891336453u;
        uint32_t w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
        return (w >> 22u) ^ w;
      };
      for (int t = 0; t < 3; t++) {
        const int D = kPairDims[t];
        const int num_links = (D * D) / 2;
        Vector<uint32_t> buf_a(size_t(D) * size_t(D));
        Vector<uint32_t> buf_b(size_t(D) * size_t(D));
        for (int i = 0; i < D * D; i++) {
          buf_a[i] = uint32_t(i / 2);
        }
        uint32_t *src_b = buf_a.data();
        uint32_t *dst_b = buf_b.data();
        /* Eq. 3, sigma = 16 pixels (a uniform disk of radius 30). */
        constexpr int sigma = 16;
        for (int it = 0; it < sigma * sigma / 2; it++) {
          const int off = (it & 1);
          for (int by = 0; by < D / 2; by++) {
            for (int bx = 0; bx < D / 2; bx++) {
              const int sx = (bx * 2 + off) % D;
              const int sy = (by * 2 + off) % D;
              const int idx[4] = {
                  sy * D + sx,
                  sy * D + ((sx + 1) % D),
                  ((sy + 1) % D) * D + sx,
                  ((sy + 1) % D) * D + ((sx + 1) % D),
              };
              uint32_t ids[4] = {src_b[idx[0]], src_b[idx[1]], src_b[idx[2]], src_b[idx[3]]};
              uint32_t rstate = uint32_t((by * D + bx) * 1973u ^ (it * 2654435761u) ^ (D * 7919u));
              for (int k = 3; k > 0; k--) {
                const int j = int(rng_step(rstate) % uint32_t(k + 1));
                std::swap(ids[k], ids[j]);
              }
              for (int k = 0; k < 4; k++) {
                dst_b[idx[k]] = ids[k];
              }
            }
          }
          std::swap(src_b, dst_b);
        }
        Vector<int> slot0(num_links, -1), slot1(num_links, -1);
        for (int y = 0; y < D; y++) {
          for (int x = 0; x < D; x++) {
            const uint32_t lid = src_b[y * D + x];
            const int pxy = (y << 16) | x;
            if (slot0[lid] < 0) {
              slot0[lid] = pxy;
            }
            else {
              slot1[lid] = pxy;
            }
          }
        }
        for (int y = 0; y < D; y++) {
          for (int x = 0; x < D; x++) {
            const uint32_t lid = src_b[y * D + x];
            const int my_xy = (y << 16) | x;
            const int partner_xy = (slot0[lid] == my_xy) ? slot1[lid] : slot0[lid];
            int dx = (partner_xy & 0xFFFF) - x;
            int dy = (partner_xy >> 16) - y;
            if (dx > D / 2) dx -= D;
            if (dx < -D / 2) dx += D;
            if (dy > D / 2) dy -= D;
            if (dy < -D / 2) dy += D;
            packed_tables[write_off + size_t(y) * size_t(D) + size_t(x)] =
                int32_t(uint32_t(uint16_t(dx)) | (uint32_t(uint16_t(dy)) << 16));
          }
        }
        for (int y = 0; y < D; y++) {
          for (int x = 0; x < D; x++) {
            const int32_t pd = packed_tables[write_off + size_t(y) * size_t(D) + size_t(x)];
            const int dx = int(int16_t(uint16_t(pd & 0xFFFF)));
            const int dy = int(int16_t(uint16_t((pd >> 16) & 0xFFFF)));
            BLI_assert(!(dx == 0 && dy == 0));
            const int px2 = ((x + dx) % D + D) % D;
            const int py2 = ((y + dy) % D + D) % D;
            const int32_t pd_back = packed_tables[write_off + size_t(py2) * size_t(D) + size_t(px2)];
            const int bdx = int(int16_t(uint16_t(pd_back & 0xFFFF)));
            const int bdy = int(int16_t(uint16_t((pd_back >> 16) & 0xFFFF)));
            BLI_assert(bdx == -dx && bdy == -dy);
            (void)bdx;
            (void)bdy;
          }
        }
        write_off += size_t(D) * size_t(D);
      }
      return packed_tables;
    }();
    const size_t kTotalPairElems = packed_tables.size();
    rpte_pairing_buf_.resize(int64_t(kTotalPairElems));
    std::copy_n(packed_tables.data(), kTotalPairElems, rpte_pairing_buf_.data());
    rpte_pairing_buf_.push_update();
    rpte_pairing_uploaded_ = true;
  }

  const float regir_cell_sz = 0.25f * std::clamp(data_buf_.pt_tuning_f.x, 0.25f, 4.0f);
  if (regir_onion_buf_.size() != PT_ONION_BUF_FLOAT4_COUNT ||
      fabsf(regir_cell_sz - prev_onion_cell_size_) > 1e-5f)
  {
    regir_onion_buf_.resize(PT_ONION_BUF_FLOAT4_COUNT);
    for (int i = 0; i < PT_ONION_BUF_FLOAT4_COUNT; i++) {
      regir_onion_buf_[i] = float4(0.0f);
    }
    constexpr float c_pi = 3.1415926535f;
    const int num_groups = PT_ONION_DETAIL_LAYERS;
    float inner_r_norm = 1.0f;
    int total_cells = 1;
    int ring_cursor = 0;
    struct LocalLG {
      float inner_r, outer_r, inv_log, eq_angle, layer_scale;
      int layer_count, cells_per_layer, ring_off, ring_cnt, cell_off;
    };
    struct LocalRing {
      float cell_angle, inv_cell_angle;
      int cell_off, cell_cnt;
    };
    Vector<LocalLG> lgs;
    Vector<LocalRing> rings;
    for (int g = 0; g < num_groups; g++) {
      const int partitions = g * 4 + 8;
      const int layer_cnt = (g < num_groups - 1) ? 1 : (PT_ONION_COVERAGE_LAYERS + 1);
      const float r_ratio = (float(partitions) + c_pi) / (float(partitions) - c_pi);
      const float outer_r_norm = inner_r_norm * powf(r_ratio, float(layer_cnt));
      const float eq_angle = 2.0f * c_pi / float(partitions);

      LocalLG lg = {};
      lg.ring_off = ring_cursor;
      lg.inner_r = inner_r_norm;
      lg.outer_r = outer_r_norm;
      lg.inv_log = 1.0f / logf(r_ratio);
      lg.eq_angle = eq_angle;
      lg.ring_cnt = partitions / 4 + 1;
      lg.layer_scale = r_ratio;
      lg.cell_off = total_cells;
      lg.layer_count = layer_cnt;

      LocalRing r0 = {};
      r0.cell_cnt = partitions;
      r0.cell_off = 0;
      r0.inv_cell_angle = float(partitions) / (2.0f * c_pi);
      r0.cell_angle = 1.0f / r0.inv_cell_angle;
      rings.append(r0);
      ring_cursor++;

      int cpl = partitions;
      for (int ri = 1; ri < lg.ring_cnt; ri++) {
        LocalRing rk = {};
        rk.cell_cnt = std::max(1, int(floorf(float(partitions) * cosf(float(ri) * eq_angle))));
        rk.cell_off = cpl;
        rk.inv_cell_angle = float(rk.cell_cnt) / (2.0f * c_pi);
        rk.cell_angle = 1.0f / rk.inv_cell_angle;
        rings.append(rk);
        ring_cursor++;
        cpl += rk.cell_cnt * 2;
      }
      lg.cells_per_layer = cpl;
      lgs.append(lg);
      inner_r_norm = outer_r_norm;
      total_cells += cpl * layer_cnt;
    }

    /* ComputeOnionJitterCurve (使用归一化 inner=1.0 计算与 cellSize 无关的曲线系数) */
    Vector<float> cubic_factors;
    Vector<float> linear_factors;
    for (int gi = 0; gi < lgs.size(); gi++) {
      const LocalLG &lg = lgs[gi];
      for (int li = 0; li < lg.layer_count; li++) {
        const float ir = lg.inner_r * powf(lg.layer_scale, float(li));
        const float orad = ir * lg.layer_scale;
        const float mrad = (ir + orad) * 0.5f;
        float max_cr = 0.0f;
        for (int ri = 0; ri < lg.ring_cnt; ri++) {
          const LocalRing &rg = rings[lg.ring_off + ri];
          const float m_el = lg.eq_angle * float(ri);
          const float v_el = (ri == 0) ? (lg.eq_angle * 0.5f) : (m_el - lg.eq_angle * 0.5f);
          const float3 mp(mrad * cosf(m_el), mrad * sinf(m_el), 0.0f);
          const float3 vp(orad * cosf(rg.cell_angle) * cosf(v_el),
                          orad * sinf(v_el),
                          orad * sinf(rg.cell_angle) * cosf(v_el));
          max_cr = std::max(max_cr, math::length(mp - vp));
        }
        if (gi < lgs.size() - 1) {
          cubic_factors.append(max_cr * powf(mrad, -1.0f / 3.0f));
        }
        else {
          linear_factors.append(max_cr / mrad);
        }
      }
    }
    float cubic_med = 0.0f;
    if (!cubic_factors.is_empty()) {
      std::sort(cubic_factors.begin(), cubic_factors.end());
      cubic_med = cubic_factors[cubic_factors.size() / 2];
    }
    float lin_sum = 0.0f;
    for (float lf : linear_factors) {
      lin_sum += lf;
    }
    const float lin_avg = lin_sum / std::max(float(linear_factors.size()), 1.0f);

    /* 按 regir_cell_sz 缩放到世界空间半径后写入 regir_onion_buf_ */
    for (int gi = 0; gi < lgs.size() && gi < 8; gi++) {
      const LocalLG &lg = lgs[gi];
      regir_onion_buf_[gi * 3 + 0] = float4(
          lg.inner_r * regir_cell_sz, lg.outer_r * regir_cell_sz, lg.inv_log, float(lg.layer_count));
      regir_onion_buf_[gi * 3 + 1] = float4(
          1.0f / lg.eq_angle, float(lg.cells_per_layer), float(lg.ring_off), float(lg.ring_cnt));
      regir_onion_buf_[gi * 3 + 2] = float4(
          lg.eq_angle, lg.layer_scale, float(lg.cell_off), 0.0f);
    }
    for (int ri = 0; ri < rings.size() && ri < 52; ri++) {
      const LocalRing &rg = rings[ri];
      regir_onion_buf_[24 + ri] = float4(
          rg.cell_angle, rg.inv_cell_angle, float(rg.cell_off), float(rg.cell_cnt));
    }
    regir_onion_buf_.push_update();
    onion_cell_count_ = uint(std::min<int>(total_cells, int(PT_REGIR_CAPACITY)));
    onion_num_layer_groups_ = uint(num_groups);
    onion_cubic_root_factor_ = cubic_med;
    onion_linear_factor_ = lin_avg;
    prev_onion_cell_size_ = regir_cell_sz;
  }

  /* Separate jittered thin-lens ray origin (used by rays & SHaRC LOD) from the unjittered
   * world-snapped ReGIR Onion grid origin so small camera shifts never invalidate cells. */
  const float3 regir_cam_loc = main_view.location();
  const float regir_snap = std::max(regir_cell_sz * 2.0f, 0.1f);
  const float3 regir_origin = math::floor(regir_cam_loc / regir_snap + float3(0.5f)) * regir_snap;
  data_buf_.camera_pos_pad = float4(view.location(), 0.0f);
  data_buf_.regir_center_cell = float4(regir_origin, regir_cell_sz);
  data_buf_.regir_onion_factors = float4(
      float(onion_num_layer_groups_), onion_cubic_root_factor_, onion_linear_factor_, 0.5f);

  const size_t needed_neeat = use_regir ? size_t(std::max<uint>(onion_cell_count_, 1u)) : 1u;
  const bool neeat_alloc = (neeat_tile_gpu_size_ != needed_neeat);
  if (neeat_alloc) {
    neeat_tile_buf_.resize(needed_neeat);
    for (size_t i = 0; i < needed_neeat; i++) {
      neeat_tile_buf_[i] = {};
      neeat_tile_buf_[i].cand_lights0 = uint4(0xFFFFFFFFu);
      neeat_tile_buf_[i].cand_lights1 = uint4(0xFFFFFFFFu);
    }
    neeat_tile_buf_.push_update();
    neeat_tile_gpu_size_ = needed_neeat;
  }

  data_buf_.neeat_params = uint4(uint(needed_neeat), 1u, uint(needed_neeat), history_.frame_counter);
  const float clamp_vol_dir = max_ff(inst_.scene->eevee.clamp_volume_direct, 0.0f);
  const float clamp_vol_ind = max_ff(inst_.scene->eevee.clamp_volume_indirect, 0.0f);
  data_buf_.regir_counts = uint4(use_regir ? onion_cell_count_ : 0u,
                                 8u,
                                 std::bit_cast<uint>(clamp_vol_dir),
                                 std::bit_cast<uint>(clamp_vol_ind));
  data_buf_.sharc_capacity = target_sharc_cap;
  data_buf_.mat_tex_count = uint(active_mat_textures_.size());
  const bool use_psr = !is_ref_preset && !seq_unbiased &&
                       ((feat_flags & PATHTRACING_EEVEE_FEATURE_PSR) != 0);
  const bool disable_rr_ui = ((feat_flags & PATHTRACING_EEVEE_FEATURE_RR) == 0);
  pt_volume_.ensure_dummy_3d();

  bool filter_direct = false;
  if (inst_.pipelines.needs_pt_components && !disable_nrd && !sigma_sun) {
    filter_direct = data_buf_.light_count > data_buf_.analytical_light_count ||
                    (use_neeat &&
                     (data_buf_.light_domain_counts.y > PT_MAX_ENUM_SHADOWED_LIGHTS ||
                      data_buf_.light_domain_counts.x > PT_MAX_ENUM_UNSHADOWED_LIGHTS));
    for (const LightRecord &light : lights_) {
      const int type = int(light.position_type.w);
      if (filter_direct || type == LA_AREA ||
          (type == LA_SUN ? light.spot_flags.z : light.color_radius.w) > 0.0f)
      {
        filter_direct = true;
        break;
      }
    }
  }

  if (seq_active && !seq_unbiased &&
      inst_.scene->eevee.pathtracing_seq_sharc_policy ==
          PATHTRACING_EEVEE_SEQ_SHARC_CUT_RESET_DECAY &&
      !sequence_cut_detected_ && eevee_sample_index == 1 && !new_session &&
      (has_moving_instance_ || lighting_reset))
  {
    sharc_decay_pending_ = true;
  }
  const bool cut_first_sample = sequence_cut_detected_ && (eevee_sample_index == 1);
  const bool prev_mv_ready = prev_motion_valid_ && (prev_motion_extent_ == trace_extent) &&
                             !new_session && !cut_first_sample;
  const float sample_time = inst_.scene->r.cfra + inst_.scene->r.subframe;
  const bool shutter_step = inst_.motion_blur.is_requested() &&
                            sample_time != history_.prev_sample_time;
  const bool use_rigid_mv = inst_.is_viewport() ||
                            (!new_session && (eevee_sample_index == 1 || shutter_step) &&
                             !cut_first_sample && (!seq_active || !seq_unbiased));
  const bool use_deform_mv =
      use_rigid_mv && (!seq_active || inst_.scene->eevee.pathtracing_seq_use_deform_mv);
  /* components_comp reprojects with current-frame gbuf_motion_tx_ (only needs hist_has_prev),
   * and animated object motion (sharc_decay_pending_) must not wipe camera-space history. */
  const bool components_prev_ready =
      prev_mv_ready || (hist_has_prev && !new_session && !cut_first_sample);
  components_history_valid_ &= components_prev_ready && !reset_camera_history && !lighting_reset &&
                               !sharc_reset_pending_ && !denoiser_switched;
  const bool film_transparent = (inst_.scene->r.alphamode == R_ALPHAPREMUL);
  const bool use_froxel = needs_gpu_froxel_volume();
  const bool use_volumetric_shadows = (inst_.scene->eevee.flag & SCE_EEVEE_VOLUMETRIC_SHADOWS) != 0;
  /* Diffuse path reuse leaves the separate glossy continuation budget intact. */
  const bool full_spec_depth = !inst_.is_viewport() && disable_nrd && !reconstruct && !use_sharc;
  const bool direct_reconstruct = use_direct_reconstruction();
  const bool nrd_use_sh = inst_.render_buffers.nrd_use_sh;
  const PathTracingEEVEE_DenoiserBackend user_denoiser_pref =
      inst_.scene->eevee.pathtracing_feature_initialized ?
          PathTracingEEVEE_DenoiserBackend(inst_.scene->eevee.pathtracing_denoiser_backend) :
          PATHTRACING_EEVEE_DENOISER_AUTO;
  const bool denoiser_retry = new_session || user_denoiser_pref != history_.prev_user_denoiser_pref;
  if (denoiser_retry) {
    oidn3_runtime_failed_ = false;
    dlss_rr_runtime_failed_ = false;
    history_.prev_user_denoiser_pref = user_denoiser_pref;
  }
  const float active_dlss_boost =
      (inst_.scene->eevee.pathtracing_dlss_exp_boost > 0.0f) ?
          std::clamp(inst_.scene->eevee.pathtracing_dlss_exp_boost, 0.25f, 16.0f) :
          1.0f;
  data_buf_.pt_tuning_f.w =
      (resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_DLSS_RR && !disable_nrd) ?
          exp2f(std::clamp(inst_.scene->view_settings.exposure, -8.0f, 8.0f)) * active_dlss_boost :
          1.0f;
  /* Both OIDN3 and DLSS RR reconstruct a single RGB signal. For NPR pixels this must
   * be indirect surface radiance before closure gains and the camera medium. A traced
   * volume, unlike raster volume compositing, is part of the signal itself. */
  const bool npr_rr = reconstruct && inst_.pipelines.deferred.has_npr_payload() &&
                      !debug_view_active() &&
                      (!has_volumes_ ||
                       (inst_.volume.enabled() && inst_.volume.use_raster_volume()));
  data_buf_.vol_pad2 =
      (sky_phase << PT_SKY_GUIDE_PHASE_SHIFT) |
      (inst_.pipelines.needs_pt_global_components ? PT_DATA_FLAG2_GLOBAL_COMPONENTS : 0u) |
      (has_deferred_alpha_ ? PT_DATA_FLAG2_HAS_DEFERRED_ALPHA : 0u) |
      (film_transparent ? PT_DATA_FLAG2_FILM_TRANSPARENT : 0u) |
      (has_shadow_catcher_ ? PT_DATA_FLAG2_HAS_SHADOW_CATCHER : 0u) |
      (has_light_linking_ ? PT_DATA_FLAG2_HAS_LIGHT_LINKING : 0u) |
      ((is_ref_preset || seq_unbiased) ? PT_DATA_FLAG2_REFERENCE_PRESET : 0u) |
      (!inst_.is_viewport() ? PT_DATA_FLAG2_FINAL_RENDER : 0u) |
      (filter_scatter_sun ? PT_DATA_FLAG2_FILTER_SCATTER_SUN : 0u) |
      (split_local_diffuse ? PT_DATA_FLAG2_SPLIT_LOCAL_DIFFUSE : 0u) |
      (npr_rr ? PT_DATA_FLAG2_NPR_RR : 0u) |
      (use_froxel ? PT_DATA_FLAG2_GPU_FROXEL_VOLUME : 0u) |
      (use_froxel && gpu_froxel_emit_cam_only_ ? PT_DATA_FLAG2_GPU_FROXEL_EMIT_CAM_ONLY : 0u) |
      (is_navigating ? PT_DATA_FLAG2_NAVIGATING : 0u) |
      (use_froxel && use_volumetric_shadows ? PT_DATA_FLAG2_VOLUMETRIC_SHADOWS : 0u) |
      (cycles_align ? PT_DATA_FLAG2_CYCLES_ALIGNMENT : 0u) |
      (full_spec_depth ? PT_DATA_FLAG2_FULL_SPEC_DEPTH : 0u) |
      (direct_reconstruct ? PT_DATA_FLAG2_DIRECT_RECONSTRUCT : 0u) |
      (use_oidn3 ? PT_DATA_FLAG2_OIDN3_MODE : 0u) |
      ((channels & PATHTRACING_EEVEE_CHANNEL_DIFFUSE) == 0 ? PT_DATA_FLAG2_DISABLE_DIFFUSE : 0u) |
      ((channels & PATHTRACING_EEVEE_CHANNEL_SPECULAR) == 0 ? PT_DATA_FLAG2_DISABLE_SPECULAR : 0u) |
      (use_rigid_mv ? PT_DATA_FLAG2_RIGID_MV : 0u) |
      (nrd_use_sh ? PT_DATA_FLAG2_NRD_SH : 0u);
  if ((channels & PATHTRACING_EEVEE_CHANNEL_DIRECT) == 0) {
    data_buf_.direct_scale = 0.0f;
  }
  if (use_froxel) {
    const VolumesInfoData &vdata = inst_.volume.data_get();
    const float ortho_z_off = main_view.is_persp() ? 0.0f : main_view.near_clip();
    data_buf_.froxel_winmat_finite = vdata.winmat_finite;
    data_buf_.froxel_depth_params = float4(
        vdata.depth_near - ortho_z_off,
        main_view.is_persp() ? vdata.depth_far : (vdata.depth_far - ortho_z_off),
        vdata.depth_distribution,
        main_view.is_persp() ? 1.0f : 0.0f);
    const float em_z_scale = float(std::max(1, vdata.tex_size.z)) /
                             float(std::max(1, inst_.volume.prop_emission_depth()));
    const float g_avg = (gpu_froxel_anisotropy_count_ > 0) ?
                            (gpu_froxel_anisotropy_sum_ / float(gpu_froxel_anisotropy_count_)) :
                            0.0f;
    data_buf_.froxel_info = float4(std::clamp(g_avg, -0.95f, 0.95f),
                                   em_z_scale,
                                   std::max(fabsf(vdata.view_z_end), 1.0f),
                                   float(std::max(1, vdata.tex_size.z)));
    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }
  else {
    data_buf_.froxel_winmat_finite = float4x4::identity();
    data_buf_.froxel_depth_params = float4(0.0f);
    data_buf_.froxel_info = float4(0.0f);
  }
  data_buf_.pad0 = debug_flags | (use_rr ? 16u : 0u) |
                   (has_transparent_shadows_ ? PT_DATA_FLAG_HAS_TRANSPARENT_SHADOW : 0u) |
                   (prev_mv_ready ? PT_DATA_FLAG_PREV_MOTION_VALID : 0u) |
                   (use_deform_mv ? PT_DATA_FLAG_USE_DEFORM_MV : 0u) |
                   (prev_composed_valid_ ? PT_DATA_FLAG_PREV_COMPOSED_VALID : 0u) |
                   (use_sharc ? PT_DATA_FLAG_USE_SHARC : 0u) |
                   (use_neeat ? PT_DATA_FLAG_USE_NEEAT : 0u) |
                   (use_regir ? PT_DATA_FLAG_USE_REGIR : 0u) |
                   (inst_.pipelines.needs_pt_components ? PT_DATA_FLAG_NPR_COMPONENTS : 0u) |
                   (shared_lighting ? PT_DATA_FLAG_SHARED_LIGHTING : 0u) |
                   (filter_direct ? PT_DATA_FLAG_FILTER_DIRECT : 0u) |
                   (sigma_sun ? PT_DATA_FLAG_SIGMA_SUN : 0u) |
                   (inst_.render_buffers.data.shadow_id >= 0 ? PT_DATA_FLAG_SHADOW_PASS : 0u) |
                   (reconstruct ? PT_DATA_FLAG_DLSS_RR_MODE : 0u) |
                   ((new_session || sharc_reset_pending_) ? PT_DATA_FLAG_RESET_SHARC : 0u) |
                   ((lighting_reset || sharc_decay_pending_) ? PT_DATA_FLAG_DECAY_SHARC : 0u) |
                   ((new_session || lighting_reset || sharc_decay_pending_ || neeat_alloc) ?
                        PT_DATA_FLAG_RESET_NEEAT :
                        0u) |
                   (has_volumes_ ? PT_DATA_FLAG_HAS_VOLUMES : 0u) |
                   (has_volumes_ && inst_.volume.enabled() && inst_.volume.use_raster_volume() ?
                        PT_DATA_FLAG_RASTER_VOLUME :
                        0u) |
                   (use_sss ? PT_DATA_FLAG_USE_SSS : 0u) |
                   (use_psr ? PT_DATA_FLAG_USE_PSR : 0u) |
                   (disable_rr_ui ? PT_DATA_FLAG_DISABLE_RR : 0u) |
                   ((!reconstruct && disable_nrd) ? PT_DATA_FLAG_DENOISE_OFF : 0u) |
                   (use_restir_gi ? PT_DATA_FLAG_USE_RESTIR_GI : 0u) |
                   (reset_restir_now ? PT_DATA_FLAG_RESET_RESTIR_GI : 0u);
  sharc_reset_pending_ = false;
  sharc_decay_pending_ = false;
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    if (use_sharc) {
      printf("PTDBG sharc_reset=%d capacity=%u\n",
             int((data_buf_.pad0 & PT_DATA_FLAG_RESET_SHARC) != 0u),
             target_sharc_cap);
    }
    printf("PTDBG viewport=%d sample=%u pending=%d sampling_reset=%d new_session=%d "
           "res_changed=%d rng=%u extent=%dx%d\n",
           int(inst_.is_viewport()), eevee_sample_index, int(pending_reset),
           int(sampling_reset), int(new_session), int(resolution_changed), data_buf_.sample_index,
           extent.x, extent.y);
    fflush(stdout);
  }
  const bool disable_taa = std::getenv("EEVEE_PT_NO_TAA") != nullptr;
  const bool validation_enabled = !reconstruct &&
                                  ((channels & PATHTRACING_EEVEE_CHANNEL_VALIDATION) != 0 ||
                                   std::getenv("EEVEE_PT_NRD_VALIDATE") != nullptr);
  history_.nrd_session_started = true;
  history_.nrd_extent = trace_extent;
  /* The EEVEE TAA double-buffer still resets on sampling restarts (camera navigation, scene
   * edits). Only the NRD history is allowed to survive those, since it has motion vectors to
   * reject stale samples. */
  if (new_session || sampling_reset) {
    taa_history_valid_ = false;
  }
  /* history_.prev_jitter is the genuine previous-frame jitter consumed by NRD's jitter delta. It is
   * updated at the end of every frame (see below). Only a true new session has no valid
   * previous frame; a camera move must keep it so NRD can reproject correctly. */
  if (new_session) {
    history_.prev_jitter = camera_jitter;
  }
  if (disable_taa) {
    taa_history_valid_ = false;
  }
  /* Debug frames are not accumulated (see TaaResources::bypass_taa), and switching back to
   * Composite must not blend in those un-accumulated frames. Reset history while a debug
   * view is active and on the first frame after leaving it. */
  const bool debug_view_active = debug_view_ > 0.5f;
  const bool debug_view_changed = debug_view_active || debug_view_was_active_;
  if (debug_view_changed) {
    taa_history_valid_ = false;
  }
  debug_view_was_active_ = debug_view_active;

  primary_emission_tx_.ensure_2d(RenderBuffers::color_format, extent, GPU_TEXTURE_USAGE_GENERAL);

  /* Keep DLSS-RR / NRD input dense by default. Hidden 3/4 sparse sampling causes age-gated
   * discontinuities under nonlinear reconstruction. */
  data_buf_.pt_pad3 = 4u;
  /* Film resolves local shadows within this exposure. Align the Owen-Sobol block to
   * the kept samples even if a warmup prefix ended halfway through a stratum. */
  data_buf_.light_domain_counts.w = data_buf_.sample_index;
  if (split_local_diffuse && seq_active && !should_discard_film_sample()) {
    const uint kept = uint(inst_.sampling.kept_sample_count());
    const uint index = eevee_sample_index - uint(inst_.sampling.discard_count()) - 1u;
    data_buf_.light_domain_counts.w = ((data_buf_.sample_index - index) / kept) * kept + index;
  }
  data_buf_.taa_history_valid = taa_history_valid_ ? 1u : 0u;
  data_buf_.prev_world_to_view = hist_w2v;
  data_buf_.prev_view_to_clip = hist_v2c;
  data_buf_.curr_world_to_view = nrd_world_to_view;
  data_buf_.curr_view_to_clip = nrd_view_to_clip;
  data_buf_.curr_jitter = camera_jitter;
  data_buf_.prev_jitter = hist_jitter;
  data_buf_.sub_sample_params = float4(1.0f, 0.0f, float(pt_spp), 1.0f);
  data_buf_.reuse_params = uint4(history_.sharc_train_index, 0u, 0u, 0u);
  const float vdb_dt_frames = (!new_session && sample_time > history_.prev_sample_time) ?
                                  (sample_time - history_.prev_sample_time) :
                                  0.0f;
  data_buf_.vol_lpv_params.z = std::bit_cast<uint>(vdb_dt_frames);
  data_buf_.push_update();

  /* Resolve point-independent nodes once for every consumer, including secondary hits,
   * ReGIR, participating media and photon emission. Never read the results back to the CPU. */
  if (inst_.lights.has_uniform_light_shaders() && data_buf_.analytical_light_count > 0) {
    ScopedTelemetrySample ls_sample(inst_.telemetry, TelemetryStageId::PTLightShaders);
    draw::PassSimple pass = {"PathTracing.LightShaders"};
    pass.shader_set(inst_.shaders.static_shader_get(PATHTRACING_LIGHT_SHADERS));
    pass.bind_ubo("pathtracing_data", &data_buf_);
    pass.bind_ssbo("light_buf", &light_buf_);
    pass.bind_ssbo("shader_results", inst_.lights.uniform_shader_results());
    pass.dispatch(int3((data_buf_.analytical_light_count + 63u) / 64u, 1, 1));
    pass.barrier(GPU_BARRIER_SHADER_STORAGE);
    inst_.manager->submit(pass, view);
  }
  if (caustic_active) {
    ScopedTelemetrySample caust_sample(inst_.telemetry, TelemetryStageId::PTCaustics);
    caustic_pass_.init();
    caustic_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_CAUSTICS));
    caustic_pass_.bind_ubo("pathtracing_data", &data_buf_);
    caustic_pass_.bind_ssbo("instance_buf", &instance_buf_);
    caustic_pass_.bind_ssbo("primitive_buf", &primitive_buf_);
    caustic_pass_.bind_ssbo("material_buf", &material_buf_);
    caustic_pass_.bind_ssbo("light_buf", &light_buf_);
    caustic_pass_.bind_ssbo("out_caustic_buf", &caustic_buf_);
    caustic_pass_.bind_texture("in_depth_tx", &inst_.render_buffers.depth_tx);
    caustic_pass_.bind_tlas("scene_as", tlas_.get());
    const int c_grid = std::clamp(int(data_buf_.pt_tuning.z), 64, 512);
    caustic_pass_.dispatch(int3(c_grid / 8, c_grid / 8, 1));
    caustic_pass_.barrier(GPU_BARRIER_SHADER_STORAGE);
    inst_.manager->submit(caustic_pass_, view);
  }
  last_pt_spp_ = pt_spp;

  gpu::RTPipeline *active_rt = trace_pipeline_get();

  if (use_sharc) {
    sharc_resolve_pass_.init();
    sharc_resolve_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_SHARC_RESOLVE));
    sharc_resolve_pass_.bind_ubo("pathtracing_data", &data_buf_);
    sharc_resolve_pass_.bind_ssbo("sharc_buf", &ensure_sharc_buf());
    sharc_resolve_pass_.bind_image("sync_img", &inst_.render_buffers.nrd_diffuse_tx);
    sharc_resolve_pass_.dispatch(int3(int(target_sharc_cap / 64u), 1, 1));
    sharc_resolve_pass_.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  const bool sharc_reset_now = (data_buf_.pad0 & PT_DATA_FLAG_RESET_SHARC) != 0u;
  if (use_sharc && sharc_reset_now) {
    ScopedTelemetrySample sh_res_sample(inst_.telemetry, TelemetryStageId::PTSharcResolve);
    inst_.manager->submit(sharc_resolve_pass_, view);
  }

  if (active_rt == nullptr) {
    inst_.raytracing.report_hardware_shadow_error("failed to create the PT ray tracing pipeline");
    return;
  }
  if (inst_.pipelines.needs_pt_components || sigma_sun) {
    /* Primary trace & active denoiser overwrite every full-coverage target unconditionally,
     * and inactive denoiser / component targets are 1x1 dummies; clear only targets that may
     * retain unwritten pooled pixels. */
    const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    auto clear_pooled = [&](draw::TextureFromPool &tex) {
      if (gpu::Texture *gpu_tex = tex) {
        GPU_texture_clear(gpu_tex, GPU_DATA_FLOAT, zero4);
      }
    };
    if (sigma_sun) {
      clear_pooled(inst_.render_buffers.nrd_shadow_output_tx);
    }
    if (inst_.pipelines.needs_pt_components) {
      clear_pooled(inst_.render_buffers.nrd_direct_diffuse_tx);
      clear_pooled(inst_.render_buffers.nrd_direct_specular_tx);
      if (!shared_lighting) {
        clear_pooled(inst_.render_buffers.nrd_indirect_diffuse_tx);
        clear_pooled(inst_.render_buffers.nrd_indirect_specular_tx);
      }
    }
  }
  {
    {
      ScopedTelemetrySample gbuf_sample(inst_.telemetry, TelemetryStageId::PTGBufferUnpack);
      unpack_gbuffer(view, trace_extent);
    }
    /* 2. 在主光追之前全量重建 360° ReGIR 1.3 Onion 格子（屏幕上/外/背后全就绪） */
    if (use_regir) {
      ScopedTelemetrySample regir_sample(inst_.telemetry, TelemetryStageId::PTReGIR);
      neeat_resolve_pass_.init();
      neeat_resolve_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_NEEAT_RESOLVE));
      neeat_resolve_pass_.bind_ubo("pathtracing_data", &data_buf_);
      neeat_resolve_pass_.bind_ssbo("neeat_tile_buf", &neeat_tile_buf_);
      neeat_resolve_pass_.bind_ssbo("light_buf", &light_buf_);
      neeat_resolve_pass_.bind_ssbo("light_bvh_buf", &light_bvh_buf_);
      neeat_resolve_pass_.bind_ssbo("light_bvh_indices_buf", &light_bvh_indices_buf_);
      neeat_resolve_pass_.bind_ssbo("regir_onion_buf", &regir_onion_buf_);
      neeat_resolve_pass_.bind_tlas("scene_as", tlas_.get());
      neeat_resolve_pass_.bind_image("sync_img", &inst_.render_buffers.nrd_diffuse_tx);
      neeat_resolve_pass_.dispatch(int3((int(needed_neeat) + 63) / 64, 1, 1));
      neeat_resolve_pass_.barrier(GPU_BARRIER_SHADER_STORAGE);
      inst_.manager->submit(neeat_resolve_pass_, view);
    }

    /* 2. 独立 W/4 x H/4 SHaRC 训练 Pass（完全脱离主渲染 Warp） */
    gpu::RTDispatchBindings b = trace_bindings(reconstruct);

#ifdef WITH_EEVEE_PT_SER
    if (use_sharc && GPU_ray_query_support()) {
      if (sharc_train_pipeline_ == nullptr &&
          (!viewport_nonblocking_aux ||
           gpu::GPU_rt_compute_pipeline_request("EEVEE_PT_SHARC_TRAIN", sharc_train_spv())))
      {
        sharc_train_pipeline_ = gpu::GPU_rt_compute_pipeline_create("EEVEE_PT_SHARC_TRAIN",
                                                                  sharc_train_spv());
      }
      if (sharc_train_pipeline_ != nullptr && sharc_train_pipeline_->is_valid()) {
        ScopedTelemetrySample sh_tr_sample(inst_.telemetry, TelemetryStageId::PTSharcTrain);
        b.width = sharc_tw;
        b.height = sharc_th;
        if (!sharc_train_pipeline_->dispatch(b)) {
          inst_.raytracing.report_hardware_shadow_error("failed to dispatch PT SHaRC training pass");
          sharc_reset_pending_ = true;
          return;
        }
        /* Advance the 4x4 phase only on actual dispatch. */
        history_.sharc_train_index++;
      }
      else if (!viewport_nonblocking_aux) {
        inst_.raytracing.report_hardware_shadow_error("failed to create the PT SHaRC pipeline");
        return;
      }
    }
#endif
    if (use_sharc && !sharc_reset_now) {
      ScopedTelemetrySample sh_res_sample(inst_.telemetry, TelemetryStageId::PTSharcResolve);
      /* 非重置帧在 Train 之后立刻 Resolve，使滑动视角新露出的区域当帧就能命中 SHaRC */
      inst_.manager->submit(sharc_resolve_pass_, view);
    }

    /* 3. 统一派发 SER (RayGen + HitObject + ReorderThread) 或 Compute RayQuery 主渲染 */
    {
      ScopedTelemetrySample trace_sample(inst_.telemetry, TelemetryStageId::PTTrace);
      b.width = uint32_t(trace_extent.x);
      b.height = uint32_t(trace_extent.y);
      if (pt_spp <= 1) {
        b.pathtracing_data = static_cast<gpu::UniformBuf *>(data_buf_);
        if (!active_rt->dispatch(b)) {
          inst_.raytracing.report_hardware_shadow_error("failed to dispatch PT trace pass");
          invalidate_all_temporal_history();
          rpte_px_size_ = 0;
          return;
        }
      }
      else {
        const uint base_sample_idx = data_buf_.sample_index;
        for (int sub = 0; sub < pt_spp; sub++) {
          if (sub_data_bufs_[sub] == nullptr) {
            sub_data_bufs_[sub] = std::make_unique<draw::UniformBuffer<PathTracingData>>();
          }
          PathTracingData &sd = static_cast<PathTracingData &>(*sub_data_bufs_[sub]);
          sd = static_cast<const PathTracingData &>(data_buf_);
          sd.sample_index = base_sample_idx * uint(pt_spp) + uint(sub);
          sd.light_domain_counts.w = data_buf_.light_domain_counts.w * uint(pt_spp) + uint(sub);
          sd.sub_sample_params = float4(
              1.0f / float(sub + 1), float(sub), float(pt_spp), (sub + 1 == pt_spp) ? 1.0f : 0.0f);
          sub_data_bufs_[sub]->push_update();
          b.pathtracing_data = static_cast<gpu::UniformBuf *>(*sub_data_bufs_[sub]);
          if (!active_rt->dispatch(b)) {
            inst_.raytracing.report_hardware_shadow_error("failed to dispatch PT trace pass");
            invalidate_all_temporal_history();
            rpte_px_size_ = 0;
            return;
          }
        }
        b.pathtracing_data = static_cast<gpu::UniformBuf *>(data_buf_);
      }
    }
    if (sky_phase) {
      sky_guide_phase_ = 1u + ((sky_phase - 1u + uint(pt_spp)) % 3u);
    }
    pt_volume_.on_render_tick();

#ifdef WITH_EEVEE_PT_SER
    if (use_restir_gi && GPU_ray_query_support()) {
      ScopedTelemetrySample rpte_sample(inst_.telemetry, TelemetryStageId::PTRPTE);
      auto get_rpte = [&](gpu::RTPipeline *&slot,
                          const char *pname,
                          const char *spv_ptr,
                          int spv_sz) -> gpu::RTPipeline * {
        if (slot == nullptr) {
          slot = gpu::GPU_rt_compute_pipeline_create(
              pname,
              Span<uint32_t>(reinterpret_cast<const uint32_t *>(spv_ptr), spv_sz / 4));
        }
        return (slot != nullptr && slot->is_valid()) ? slot : nullptr;
      };
      gpu::RTPipeline *p_dup = get_rpte(
          rpte_dupmap_pipe_, "EEVEE_RPTE_DUP", &datatoc_pt_rpte_dupmap_spv[0][0], datatoc_pt_rpte_dupmap_spv_size);
      gpu::RTPipeline *p_tmp = get_rpte(
          rpte_temporal_pipe_, "EEVEE_RPTE_TMP", &datatoc_pt_rpte_temporal_spv[0][0], datatoc_pt_rpte_temporal_spv_size);
      gpu::RTPipeline *p_spa = get_rpte(
          rpte_spatial_pipe_, "EEVEE_RPTE_SPA", &datatoc_pt_rpte_spatial_spv[0][0], datatoc_pt_rpte_spatial_spv_size);
      gpu::RTPipeline *p_res = get_rpte(
          rpte_resolve_pipe_, "EEVEE_RPTE_RES", &datatoc_pt_rpte_resolve_spv[0][0], datatoc_pt_rpte_resolve_spv_size);
      bool rpte_ok = (p_dup && p_tmp && p_spa && p_res);
      if (rpte_ok) {
        gpu::RTDispatchBindings br = b;
        br.width = uint32_t(trace_extent.x);
        br.height = uint32_t(trace_extent.y);
        br.depth = 1u;

        /* 1. LDS 17x17 Duplication Map (16x16 workgroup) */
        br.wg_x = 16u;
        br.wg_y = 16u;
        rpte_ok = rpte_ok && p_dup->dispatch(br);

        /* 2. Temporal Hybrid Shift (Dual MV + DLSS-RR Stagnancy Decorrelation) */
        br.wg_x = 8u;
        br.wg_y = 8u;
        rpte_ok = rpte_ok && p_tmp->dispatch(br);

        /* 3. Involution Paired Spatial Reuse (DLSS-RR: 2 张配对表, NRD: 3 张配对表) */
        br.depth = reconstruct ? 2u : 3u;
        rpte_ok = rpte_ok && p_spa->dispatch(br);

        /* 4. Paired MIS Resolve + Vector Shading -> out_diffuse_img & 写回 rpte_res_prev */
        br.depth = 1u;
        rpte_ok = rpte_ok && p_res->dispatch(br);
      }
      if (!rpte_ok) {
        inst_.raytracing.report_hardware_shadow_error("failed to dispatch PT ReSTIR pass");
        restir_reset_pending_ = true;
        rpte_px_size_ = 0;
      }
    }
#endif
  }
  /* Compute frame delta in milliseconds before publishing the current sample time.
   * Multi-sample offline stills and intra-frame samples share the same scene instant
   * (dt_frames == 0); scale their delta to a sub-frame slice rather than a full 16.67 ms
   * 60 Hz frame step so temporal denoisers do not over-decay static accumulation. */
  const float scene_fps = float(inst_.scene->r.frs_sec) /
                          std::max(1.0f, float(inst_.scene->r.frs_sec_base));
  const float dt_frames = sample_time - history_.prev_sample_time;
  float frame_dt_ms = 16.67f;
  const double now_wall = BLI_time_now_seconds();
  if (!inst_.is_viewport()) {
    if (!new_session && dt_frames > 1e-4f && scene_fps > 1e-3f) {
      frame_dt_ms = std::clamp((dt_frames / scene_fps) * 1000.0f, 1.0f, 250.0f);
    }
    else if (!new_session && scene_fps > 1e-3f) {
      /* Intra-frame repeated samples share the same scene instant (dt_frames <= 1e-4f);
       * pass a minimal sub-millisecond delta so 4 samples in a 30fps frame do not report
       * 83ms / 58ms to NRD / DLSS-RR and over-decay static accumulation. */
      frame_dt_ms = 0.1f;
    }
  }
  else if (!new_session && history_.prev_wall_time > 0.0) {
    frame_dt_ms = std::clamp(float((now_wall - history_.prev_wall_time) * 1000.0), 1.0f, 250.0f);
  }
  history_.prev_wall_time = now_wall;
  /* Match the time and matrices of the last sample consumed by the denoiser. */
  history_.prev_sample_time = sample_time;
  hist_w2v = nrd_world_to_view;
  hist_v2c = nrd_view_to_clip;

#ifdef WITH_VULKAN_BACKEND
  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {

    gpu::NrdDenoiseInput nrd_input;
    nrd_input.viewport_id = is_pano ?
                                static_cast<const void *>(&pano_face_tokens_[pano_idx]) :
                                (animation_slot_ ? static_cast<const void *>(animation_slot_) :
                                                   this);
    nrd_input.is_still_render = !inst_.is_viewport() && !animation_slot_ && !seq_active;
    nrd_input.frame_time_delta_ms = frame_dt_ms;
    nrd_input.color = inst_.render_buffers.nrd_diffuse_tx;
    nrd_input.specular = inst_.render_buffers.nrd_specular_tx;
    nrd_input.normal_roughness = inst_.render_buffers.nrd_normal_roughness_tx;
    nrd_input.viewz = inst_.render_buffers.nrd_viewz_tx;
    nrd_input.motion = inst_.render_buffers.nrd_motion_tx;
    nrd_input.output = inst_.render_buffers.nrd_output_tx;
    nrd_input.output_specular = inst_.render_buffers.nrd_output_specular_tx;
    nrd_input.color_sh1 = inst_.render_buffers.nrd_diffuse_sh1_tx;
    nrd_input.specular_sh1 = inst_.render_buffers.nrd_specular_sh1_tx;
    nrd_input.output_sh1 = inst_.render_buffers.nrd_output_diffuse_sh1_tx;
    nrd_input.output_specular_sh1 = inst_.render_buffers.nrd_output_specular_sh1_tx;
    nrd_input.use_sh = nrd_use_sh;
    nrd_input.shadow = inst_.render_buffers.nrd_shadow_tx;
    nrd_input.shadow_output = inst_.render_buffers.nrd_shadow_output_tx;
    nrd_input.has_sun = sigma_sun;
    if (sigma_sun) {
      const float3 normalized = math::normalize(to_sun);
      nrd_input.sun_direction[0] = normalized.x;
      nrd_input.sun_direction[1] = normalized.y;
      nrd_input.sun_direction[2] = normalized.z;
    }
    nrd_input.validation = nullptr;
    if (validation_enabled) {
      nrd_input.validation = inst_.render_buffers.nrd_validation_tx;
    }
    nrd_input.width = trace_extent.x;
    nrd_input.height = trace_extent.y;
    nrd_input.view_to_clip = nrd_view_to_clip.base_ptr();
    nrd_input.world_to_view = nrd_world_to_view.base_ptr();
    nrd_input.denoising_range = denoising_range_;
    nrd_input.strand_material_id = PT_NRD_MATERIAL_STRAND;
    /* NRDSettings.h:124 defines sampleUv = pixelUv + cameraJitter. Blender's
     * window_translate_m4(+2j/res) shifts the projected image by +j, so sampling
     * happens at pixelUv - j/res. After Y-flip to top-down NRD space, pass (-j.x, +j.y). */
    const float2 trace_jitter_scale = float2(trace_extent) /
                                          float2(std::max(extent.x, 1), std::max(extent.y, 1));
    nrd_input.camera_jitter[0] = -camera_jitter.x * trace_jitter_scale.x;
    nrd_input.camera_jitter[1] = camera_jitter.y * trace_jitter_scale.y;
    nrd_input.camera_jitter_prev[0] = -hist_jitter.x * trace_jitter_scale.x;
    nrd_input.camera_jitter_prev[1] = hist_jitter.y * trace_jitter_scale.y;
    nrd_input.reset_history = reset_camera_history || denoiser_switched || debug_view_changed ||
                              (sequence_cut_detected_ && eevee_sample_index == 1) ||
                              std::getenv("EEVEE_PT_NO_NRD_HISTORY") != nullptr;

    bool denoised = false;
    if (reconstruct) {
      gpu::DlssRrInput dlss_in;
      dlss_in.viewport_id = nrd_input.viewport_id;
      dlss_in.color = inst_.render_buffers.nrd_diffuse_tx;
      /* Both reconstruction filters consume the same HDR signal and guides.
       * The NRD specular and direct targets hold albedos in this layout. */
      dlss_in.diffuse_albedo = inst_.render_buffers.nrd_specular_tx;
      dlss_in.specular_albedo = inst_.render_buffers.nrd_direct_tx;
      dlss_in.normal_roughness = inst_.render_buffers.dlss_normal_roughness_tx;
      dlss_in.depth = inst_.render_buffers.nrd_viewz_tx;              /* 正线性viewZ */
      dlss_in.motion = inst_.render_buffers.nrd_motion_tx;
      dlss_in.output = inst_.render_buffers.nrd_output_tx;
      dlss_in.trace_width = trace_extent.x;
      dlss_in.trace_height = trace_extent.y;
      dlss_in.out_width = extent.x;
      dlss_in.out_height = extent.y;
      dlss_in.frame_time_delta_ms = frame_dt_ms;
      dlss_in.reset_history = nrd_input.reset_history || denoiser_retry;
      if (use_oidn3) {
        const bool oidn_flip = std::getenv("EEVEE_PT_OIDN3_FLIP_JITTER") != nullptr &&
                               std::atoi(std::getenv("EEVEE_PT_OIDN3_FLIP_JITTER")) != 0;
        const float oidn_sign = oidn_flip ? -1.0f : 1.0f;
        dlss_in.camera_jitter[0] = oidn_sign * camera_jitter.x * trace_jitter_scale.x;
        dlss_in.camera_jitter[1] = oidn_sign * (-camera_jitter.y * trace_jitter_scale.y);
        dlss_in.auto_exposure = !(seq_active && inst_.scene->eevee.pathtracing_seq_lock_exposure);
        ScopedTelemetrySample oidn_sample(inst_.telemetry, TelemetryStageId::PTDenoiseOIDN3);
        if (!dlss_in.reset_history && gpu::oidn3_failed(dlss_in.viewport_id)) {
          oidn3_runtime_failed_ = true;
          invalidate_all_temporal_history();
        }
        denoised = !oidn3_runtime_failed_ && gpu::oidn3_denoise(dlss_in);
        oidn3_runtime_failed_ = !denoised;
      }
      else {
        dlss_in.specular_hit_distance = inst_.render_buffers.nrd_shadow_tx;
        dlss_in.diffuse_hit_distance = inst_.render_buffers.nrd_diffuse_sh1_tx;
        dlss_in.responsivity_mask = inst_.render_buffers.nrd_specular_sh1_tx;
        const char *jsign_env = std::getenv("EEVEE_PT_DLSS_JITTER_SIGN");
        const float jsign = (jsign_env != nullptr) ?
                                ((std::atoi(jsign_env) < 0) ? -1.0f : 1.0f) :
                                ((inst_.scene->eevee.pathtracing_dlss_jitter_sign != 0) ? -1.0f : 1.0f);
        const char *spec_reproj_env = std::getenv("EEVEE_PT_DLSS_SPEC_REPROJ");
        dlss_in.preset = dlss_rr_preset_get(inst_.scene->eevee);
        dlss_in.spec_reproj_mode = (spec_reproj_env != nullptr) ?
                                       std::atoi(spec_reproj_env) :
                                       int(inst_.scene->eevee.pathtracing_dlss_spec_reproj);
        const int mv_mode = int(inst_.scene->eevee.pathtracing_dlss_mv_sign);
        dlss_in.mv_scale[0] = (mv_mode == 1 || mv_mode == 3) ? -1.0f : 1.0f;
        dlss_in.mv_scale[1] = (mv_mode == 1 || mv_mode == 2) ? -1.0f : 1.0f;
        float jx = jsign * camera_jitter.x * trace_jitter_scale.x;
        float jy = jsign * (-camera_jitter.y * trace_jitter_scale.y);
        if (const char *jm = std::getenv("EEVEE_PT_DLSS_JITTER_MODE")) {
          const int m = std::atoi(jm);
          const float ax = camera_jitter.x * trace_jitter_scale.x;
          const float ay = camera_jitter.y * trace_jitter_scale.y;
          if (m == 1) { jx = -ax; jy =  ay; }
          else if (m == 2) { jx = -ax; jy = -ay; } /* NRD-Sample (-x, -y) */
          else if (m == 3) { jx =  ax; jy = -ay; }
          else if (m == 4) { jx =  ax; jy =  ay; }
        }
        dlss_in.camera_jitter[0] = jx;
        dlss_in.camera_jitter[1] = jy;
        dlss_in.world_to_view = nrd_world_to_view.base_ptr();
        dlss_in.view_to_clip = nrd_view_to_clip.base_ptr();
        dlss_in.auto_exposure = (seq_active && inst_.scene->eevee.pathtracing_seq_lock_exposure != 0) ?
                                    false :
                                    (inst_.scene->eevee.pathtracing_dlss_auto_exp == 0);
        dlss_in.pre_exposure = std::max(data_buf_.pt_tuning_f.w, 1e-4f);
        dlss_in.reset_history |= dlss_in.preset != history_.prev_dlss_preset;
        history_.prev_dlss_preset = dlss_in.preset;
        ScopedTelemetrySample dlss_sample(inst_.telemetry, TelemetryStageId::PTDenoiseDLSSRR);
        if (!dlss_in.reset_history && gpu::dlss_rr_failed(dlss_in.viewport_id)) {
          dlss_rr_runtime_failed_ = true;
          invalidate_all_temporal_history();
        }
        denoised = !dlss_rr_runtime_failed_ && gpu::dlss_rr_denoise(dlss_in);
        dlss_rr_runtime_failed_ = !denoised;
      }
    }
    else {
      ScopedTelemetrySample nrd_sample(inst_.telemetry, TelemetryStageId::PTDenoiseNRD);
      denoised = !disable_nrd && gpu::nrd_denoise(nrd_input);
    }
    history_.has_denoiser_prev = denoised;
    const bool force_raw_fallback = !denoised && !disable_nrd;
    const bool is_ser_active = (active_rt == rt_pipeline_ ||
                                active_rt == rt_ser_surface_pipeline_ ||
                                active_rt == rt_ser_simple_vol_pipeline_);
    const bool is_surf_active = (active_rt == rt_surface_pipeline_ ||
                                 active_rt == rt_ser_surface_pipeline_);
    const bool is_svol_active = (active_rt == rt_simple_vol_pipeline_ ||
                                 active_rt == rt_ser_simple_vol_pipeline_);
    if (Scene *orig_scene = DEG_get_original(inst_.scene);
        orig_scene != nullptr && orig_scene->runtime != nullptr)
    {
      const std::string active_backend =
          is_ser_active ? (is_surf_active ? "RayGen + SER (Surface)" :
                           is_svol_active ? "RayGen + SER (Simple Vol)" :
                                            "RayGen + SER") :
                          (is_surf_active ? "Compute RayQuery (Surface)" :
                           is_svol_active ? "Compute RayQuery (Simple Vol)" :
                                            "Compute RayQuery");
      const std::string active_denoiser =
          is_ref_preset        ? "Off (Reference)" :
          denoised             ? (use_oidn3 ? "OIDN3" :
                                  reconstruct ? "DLSS-RR" :
                                  shared_lighting ? "NRD (Split Passes)" :
                                                    "NRD") :
          force_raw_fallback   ? "Raw (Denoiser Failed)" :
                                 "Off";
      const int scale_pct = int(std::round(100.0f * float(trace_extent.x) /
                                           float(std::max(1, extent.x))));
      const std::string active_scale =
          seq_unbiased ? "100% (Unbiased Seq)" : (std::to_string(scale_pct) + "%");
      if (orig_scene->runtime->eevee_performance.pt_auto_status_publish(
              active_backend, active_denoiser, active_scale) &&
          BLI_thread_is_main())
      {
        WM_main_add_notifier(NC_SCENE | ND_RENDER_OPTIONS, orig_scene);
      }
    }
    if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
      printf("PTDBG dispatch=%s trace=%dx%d components=%d denoiser=%s shared=%d direct=%s "
             "surface_only=%d simple_vol=%d spp=%d sky_phase=%u\n",
             is_ser_active ? "SER" : "Compute",
             trace_extent.x,
             trace_extent.y,
             int(inst_.pipelines.needs_pt_components),
             denoised ? (use_oidn3 ? "OIDN3" : reconstruct ? "DLSS-RR" : "NRD") :
                        (force_raw_fallback ? "failed" : "off"),
             int(shared_lighting),
             sigma_sun ? "SIGMA" : (filter_direct ? "filtered" : "raw"),
             int(is_surf_active),
             int(is_svol_active),
             pt_spp,
             sky_phase);
      fflush(stdout);
    }
    if (force_raw_fallback) {
      data_buf_.pad0 |= PT_DATA_FLAG_RAW_ONLY;
      data_buf_.vol_pad2 &= ~PT_DATA_FLAG2_DIRECT_RECONSTRUCT;
      data_buf_.push_update();
    }
    /* REBLUR and ReSTIR must finish before any reader consumes the camera lighting. */
    const bool component_history = filter_direct ||
                                   (reconstruct && inst_.pipelines.needs_pt_components);
    const bool capture_frame_cache = can_decouple_coverage() &&
                                     inst_.sampling.is_decoupled_coverage_active() &&
                                     inst_.sampling.is_lighting_sample() &&
                                     !should_discard_film_sample() && denoised && !is_pano &&
                                     (trace_extent == extent);
    if (capture_frame_cache) {
      const eGPUTextureUsage cache_usage = eGPUTextureUsage(
          GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
      frame_cache_.comp_tx.ensure_2d_array(
          gpu::TextureFormat::UINT_32_32_32_32, extent, 2, cache_usage);
      frame_cache_.guide_tx.ensure_2d_array(
          gpu::TextureFormat::UINT_32_32_32_32, extent, 2, cache_usage);
      frame_cache_.fallback_mask_tx.ensure_2d(
          gpu::TextureFormat::UINT_32, extent, cache_usage);
    }
    {
      ScopedTelemetrySample res_sample(inst_.telemetry, TelemetryStageId::PTResolveComponents);
      resolve_components(view,
                         denoised && component_history,
                         layer,
                         /*reuse_mode=*/0,
                         capture_frame_cache);
    }
    if (capture_frame_cache && inst_.render_buffers.pt_components_tx.is_valid()) {
      GPU_texture_copy(frame_cache_.comp_tx, inst_.render_buffers.pt_components_tx);
    }
    combined_fb.bind();
    {
      ScopedTelemetrySample comp_sample(inst_.telemetry, TelemetryStageId::PTComposite);
      /* The opaque pass has no previous layer. Keep the unused sampler valid. */
      composite_denoised_tx_ = inst_.render_buffers.nrd_output_tx.gpu_texture();
      composite_fallback_mask_tx_ = reuse_dummy_uint_tx_.gpu_texture();
      refraction_background_tx_ = primary_emission_tx_;
      refraction_background_resolved_ = false;
      inst_.manager->submit(composite_pass_, view);
    }
    if (capture_frame_cache) {
      if (reconstruct && inst_.render_buffers.nrd_output_tx.is_valid()) {
        frame_cache_.rr_beauty_tx.ensure_2d(
            RenderBuffers::color_format,
            extent,
            GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
        GPU_texture_copy(frame_cache_.rr_beauty_tx, inst_.render_buffers.nrd_output_tx);
      }
      frame_cache_.extent = extent;
      frame_cache_.lighting_jitter = camera_jitter;
      frame_cache_.lighting_seed = data_buf_.sample_index;
      frame_cache_.lighting_pad0 = data_buf_.pad0;
      frame_cache_.lighting_vol_pad2 = data_buf_.vol_pad2;
      frame_cache_.shared_lighting = shared_lighting;
      frame_cache_.reconstruct = reconstruct;
      frame_cache_.denoised = denoised;
      frame_cache_.valid = true;
    }
    prev_composed_valid_ = true;
    /* Publish motion only after all camera consumers. Refraction writes to the other slot. */
    draw::Texture::swap(gbuf_motion_tx_, prev_motion_tx_);

    if (denoised && validation_enabled) {
      /* Only the validation overlay reads the composited color. The primary snapshot is
       * consumed and will be refreshed before the next layer. */
      GPU_texture_copy(primary_emission_tx_, inst_.render_buffers.combined_tx);
      validation_pass_.init();
      validation_pass_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);
      validation_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_VALIDATION));
      validation_pass_.bind_image("in_validation_img",
                                  &inst_.render_buffers.nrd_validation_tx);
      validation_pass_.bind_image("in_base_img", &primary_emission_tx_);
      validation_pass_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      combined_fb.bind();
      inst_.manager->submit(validation_pass_, view);
    }

    taa_history_valid_ = true;
    hist_jitter = camera_jitter;
  }
#endif

  /* A successful incremental TLAS refit skips the full upload. Publish its changed
   * transforms too, or the next full sync replays motion from before the refit.
   * Consume the pending snapshot only once, even when rendering multiple samples. */
  if (!current_object_to_world_.is_empty()) {
    if (skip_sync_) {
      for (const auto &item : current_object_to_world_.items()) {
        history_.prev_object_to_world.add_overwrite(item.key, item.value);
      }
      current_object_to_world_.clear();
    }
    else {
      history_.prev_object_to_world = std::move(current_object_to_world_);
    }
  }
}

void PathTracingModule::render_refraction_layer(draw::View &view,
                                                draw::Framebuffer &combined_fb,
                                                const bool trace_lighting,
                                                DeferredLayer &layer)
{
  if (!enabled_ || !tlas_ || !primary_emission_tx_.is_valid()) {
    return;
  }
  ScopedTelemetrySample refr_sample(inst_.telemetry, TelemetryStageId::PTRefractionLayer);
  const PathTracingData saved_data = static_cast<const PathTracingData &>(data_buf_);
  struct RestoreDataGuard {
    draw::UniformBuffer<PathTracingData> &buf;
    const PathTracingData &saved;
    ~RestoreDataGuard()
    {
      static_cast<PathTracingData &>(buf) = saved;
      buf.push_update();
    }
  } restore_data_guard{data_buf_, saved_data};
  /* Keep camera jitter and sample index. Never train caches, advance the denoiser or
   * reproject an opaque surface onto the refractor in front of it. */
  data_buf_.pad0 &= ~(PT_DATA_FLAG_PREV_MOTION_VALID | PT_DATA_FLAG_PREV_COMPOSED_VALID |
                      PT_DATA_FLAG_USE_RESTIR_GI | PT_DATA_FLAG_RESET_RESTIR_GI |
                      PT_DATA_FLAG_RESET_SHARC | PT_DATA_FLAG_DECAY_SHARC |
                      PT_DATA_FLAG_RESET_NEEAT | PT_DATA_FLAG_DLSS_RR_MODE |
                      PT_DATA_FLAG_SHARED_LIGHTING | PT_DATA_FLAG_SIGMA_SUN |
                      PT_DATA_FLAG_FILTER_DIRECT | PT_DATA_FLAG_USE_DEFORM_MV);
  data_buf_.pad0 |= PT_DATA_FLAG_DENOISE_OFF | PT_DATA_FLAG_RAW_ONLY |
                    PT_DATA_FLAG_REFRACTION_LAYER;
  data_buf_.vol_pad2 &= ~(PT_DATA_FLAG2_NRD_SH | PT_SKY_GUIDE_PHASE_MASK | PT_DATA_FLAG2_RIGID_MV);
  data_buf_.world_env_params.z = data_buf_.world_env_params.w = 0.0f;
  data_buf_.caustic_bounds_min.w = 0.0f;
  if (trace_lighting) {
    gpu::RTPipeline *pipeline = trace_pipeline_get();
    if (pipeline == nullptr) {
      return;
    }
    const bool is_cov_reuse = inst_.sampling.is_coverage_reuse_sample();
    const int refr_spp = is_cov_reuse ? 1 : last_pt_spp_;
    if (is_cov_reuse) {
      const uint cov_idx = uint(inst_.sampling.current_coverage_index());
      data_buf_.sample_index += cov_idx * 131u;
      data_buf_.light_domain_counts.w = data_buf_.sample_index;
    }
    data_buf_.push_update();
    const int2 extent = trace_extent_get(inst_.render_buffers.extent_get());
    unpack_gbuffer(view, extent);
    gpu::RTDispatchBindings bindings = trace_bindings(false);
    bindings.width = uint32_t(extent.x);
    bindings.height = uint32_t(extent.y);
    if (refr_spp <= 1) {
      if (!pipeline->dispatch(bindings)) {
        inst_.raytracing.report_hardware_shadow_error("failed to dispatch PT refraction trace pass");
        return;
      }
    }
    else {
      const uint base_sample_idx = data_buf_.sample_index;
      for (int sub = 0; sub < refr_spp; sub++) {
        if (sub_data_bufs_[sub] == nullptr) {
          sub_data_bufs_[sub] = std::make_unique<draw::UniformBuffer<PathTracingData>>();
        }
        PathTracingData &sd = static_cast<PathTracingData &>(*sub_data_bufs_[sub]);
        sd = static_cast<const PathTracingData &>(data_buf_);
        sd.sample_index = base_sample_idx * uint(refr_spp) + uint(sub);
        sd.light_domain_counts.w = data_buf_.light_domain_counts.w * uint(refr_spp) +
                                   uint(sub);
        sd.sub_sample_params = float4(1.0f / float(sub + 1),
                                      float(sub),
                                      float(refr_spp),
                                      (sub + 1 == refr_spp) ? 1.0f : 0.0f);
        sub_data_bufs_[sub]->push_update();
        bindings.pathtracing_data = static_cast<gpu::UniformBuf *>(*sub_data_bufs_[sub]);
        if (!pipeline->dispatch(bindings)) {
          inst_.raytracing.report_hardware_shadow_error(
              "failed to dispatch PT refraction trace pass");
          return;
        }
      }
      bindings.pathtracing_data = static_cast<gpu::UniformBuf *>(data_buf_);
    }
  }
  /* Emission-only materials still need zero light channels and their own pass values.
   * Allow spatial-only filtering for noisy refractors when denoising is enabled. */
  const bool refr_spatial = trace_lighting && denoise_enabled() && !sequence_unbiased_final() &&
                            inst_.pipelines.needs_pt_components;
  if (refr_spatial) {
    data_buf_.pad0 |= PT_DATA_FLAG_FILTER_DIRECT;
    data_buf_.push_update();
  }
  /* Swap main-layer pt_components_tx into dedicated scratch before refraction writes (O(1)). */
  if (inst_.pipelines.needs_pt_components && !has_saved_main_components_ &&
      inst_.render_buffers.pt_components_tx.is_valid())
  {
    const int2 comp_extent = inst_.render_buffers.extent_get();
    refr_components_tx_.ensure_2d_array(
        gpu::TextureFormat::UINT_32_32_32_32,
        comp_extent,
        2,
        GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
    draw::Texture::swap(inst_.render_buffers.pt_components_tx, refr_components_tx_);
    has_saved_main_components_ = true;
  }
  resolve_components(view, refr_spatial, layer);
  if (trace_lighting) {
    combined_fb.bind();
    composite_denoised_tx_ = inst_.render_buffers.nrd_output_tx.gpu_texture();
    composite_fallback_mask_tx_ = reuse_dummy_uint_tx_.gpu_texture();
    refraction_background_tx_ = inst_.pipelines.forward.background_color();
    refraction_background_resolved_ = inst_.pipelines.forward.background_resolved() &&
                                      inst_.volume.enabled();
    BLI_assert(refraction_background_tx_ != nullptr);
    inst_.manager->submit(composite_pass_, view);
    refraction_background_tx_ = nullptr;
  }
}

void PathTracingModule::rebuild_mesh_primitives(ObjectGeometry &geometry,
                                                const Mesh &mesh,
                                                const int material_slot_count,
                                                const bool mesh_needs_tangents,
                                                const bool allow_fast_update)
{
  const Span<int3> corner_tris = mesh.corner_tris();
  const int triangle_count = corner_tris.size();
  const Span<float3> positions = mesh.vert_positions();
  const Span<int> corner_verts = mesh.corner_verts();
  const bool single_slot = material_slot_count <= 1;

  const VArraySpan<int> material_indices =
      single_slot ? VArraySpan<int>() :
                    *mesh.attributes().lookup_or_default<int>(
                        "material_index", bke::AttrDomain::Face, 0);
  const StringRef uv_name = mesh.default_uv_map_name().is_empty() ? mesh.active_uv_map_name() :
                                                                     mesh.default_uv_map_name();
  const VArraySpan<float2> uv_attr = *mesh.attributes().lookup_or_default<float2>(
      uv_name.is_empty() ? "UVMap" : uv_name, bke::AttrDomain::Corner, float2(0.0f));

  const bool can_fast_update =
      allow_fast_update && !geometry.cpu_data_released &&
      geometry.cached_totcol == material_slot_count &&
      geometry.local_primitives.size() == triangle_count &&
      geometry.local_tri_aux.size() == triangle_count &&
      geometry.cached_corner_verts == corner_verts.data() &&
      geometry.cached_uv_data == uv_attr.data() &&
      geometry.cached_mat_index_data == (single_slot ? nullptr : material_indices.data()) &&
      geometry.has_gpu_offset && geometry.gpu_primitive_count == triangle_count &&
      (!mesh_needs_tangents || geometry.cached_mesh_needs_tangents);

  const bke::MeshNormalDomain norm_domain = mesh.normals_domain();
  /* Changing normal interpolation leaves positions and motion vectors intact. Both
   * denoisers can accept the previous lighting for many frames after a shading edit.
   * Keep history for ordinary deformation within the same interpolation domain. */
  if (enabled_ && inst_.is_viewport() && geometry.cached_normal_domain &&
      *geometry.cached_normal_domain != norm_domain)
  {
    invalidate_lighting_history();
    inst_.film.discard_history();
  }
  geometry.cached_normal_domain = norm_domain;
  Array<uint> packed_vert_normals;
  Span<float3> corner_normals;
  Span<float3> custom_face_normals;
  if (norm_domain == bke::MeshNormalDomain::Point) {
    const Span<float3> vert_normals = mesh.vert_normals();
    packed_vert_normals.reinitialize(vert_normals.size());
    threading::parallel_for(vert_normals.index_range(), 1024, [&](const IndexRange range) {
      for (const int vi : range) {
        packed_vert_normals[vi] = pt_pack_oct_normal_snorm16x2(vert_normals[vi]);
      }
    });
  }
  else if (norm_domain == bke::MeshNormalDomain::Corner) {
    corner_normals = mesh.corner_normals();
  }
  else if (mesh.attributes().contains("custom_normal")) {
    custom_face_normals = mesh.face_normals();
  }

  const Span<int> tri_faces = single_slot && custom_face_normals.is_empty() ?
                                  Span<int>() :
                                  mesh.corner_tri_faces();
  auto write_normals = [&](PrimitiveRecord &primitive, const int tri_index, const uint packed_fn) {
    const int3 &tri = corner_tris[tri_index];
    primitive.normal_packed = packed_fn;
    if (norm_domain == bke::MeshNormalDomain::Face) {
      const uint shading = custom_face_normals.is_empty() ?
                               packed_fn :
                               pt_pack_oct_normal_snorm16x2(custom_face_normals[tri_faces[tri_index]]);
      primitive.normal0_packed = shading;
      primitive.normal1_packed = shading;
      primitive.normal2_packed = shading;
    }
    else if (norm_domain == bke::MeshNormalDomain::Point) {
      primitive.normal0_packed = packed_vert_normals[corner_verts[tri.x]];
      primitive.normal1_packed = packed_vert_normals[corner_verts[tri.y]];
      primitive.normal2_packed = packed_vert_normals[corner_verts[tri.z]];
    }
    else {
      primitive.normal0_packed = pt_pack_oct_normal_snorm16x2(corner_normals[tri.x]);
      primitive.normal1_packed = pt_pack_oct_normal_snorm16x2(corner_normals[tri.y]);
      primitive.normal2_packed = pt_pack_oct_normal_snorm16x2(corner_normals[tri.z]);
    }
  };

  auto write_tangent = [](PrimitiveRecord &primitive,
                          const TriAuxRecord &aux_tri,
                          const float3 &e1,
                          const float3 &e2,
                          const float3 &fn) {
    primitive.material_triangle_and_sign &= ~(1u << 31u);
    const float2 duv1 = aux_tri.uv1 - aux_tri.uv0;
    const float2 duv2 = aux_tri.uv2 - aux_tri.uv0;
    const float det = duv1.x * duv2.y - duv1.y * duv2.x;
    float3 tang(1.0f, 0.0f, 0.0f);
    if (fabsf(det) > 1e-10f) {
      const float inv_det = 1.0f / det;
      const float3 t_raw = (e1 * duv2.y - e2 * duv1.y) * inv_det;
      const float3 b_raw = (e2 * duv1.x - e1 * duv2.x) * inv_det;
      const float3 t_orth = t_raw - fn * math::dot(fn, t_raw);
      if (math::length_squared(t_orth) > 1e-12f) {
        tang = math::normalize(t_orth);
        if (math::dot(math::cross(fn, tang), b_raw) < 0.0f) {
          primitive.material_triangle_and_sign |= 1u << 31u;
        }
      }
    }
    else {
      const float3 up = fabsf(fn.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) :
                                               float3(1.0f, 0.0f, 0.0f);
      tang = math::normalize(math::cross(up, fn));
    }
    primitive.tangent_packed = pt_pack_oct_normal_snorm16x2(tang);
  };

  if (can_fast_update) {
    threading::parallel_for(corner_tris.index_range(), 512, [&](const IndexRange range) {
      for (const int tri_index : range) {
        const int3 &tri = corner_tris[tri_index];
        const float3 v0 = positions[corner_verts[tri.x]];
        const float3 v1 = positions[corner_verts[tri.y]];
        const float3 v2 = positions[corner_verts[tri.z]];
        const float3 face_normal = math::cross(v1 - v0, v2 - v0);
        const float3 fn = math::length_squared(face_normal) > 1e-20f ?
                              math::normalize(face_normal) :
                              float3(0.0f, 0.0f, 1.0f);
        PrimitiveRecord &primitive = geometry.local_primitives[tri_index];
        write_normals(primitive, tri_index, pt_pack_oct_normal_snorm16x2(fn));
        primitive.area = 0.5f * math::length(face_normal);
        if (mesh_needs_tangents) {
          write_tangent(primitive, geometry.local_tri_aux[tri_index], v1 - v0, v2 - v0, fn);
        }
      }
    });
    /* The UV buffer is unchanged when only the positions and tangent frame move. */
    return;
  }

  const uint default_tangent = pt_pack_oct_normal_snorm16x2(float3(1.0f, 0.0f, 0.0f));
  geometry.local_tri_aux.resize(triangle_count);
  geometry.local_primitives.resize(triangle_count);
  threading::parallel_for(corner_tris.index_range(), 512, [&](const IndexRange range) {
    for (const int tri_index : range) {
      const int3 &tri = corner_tris[tri_index];
      PrimitiveRecord primitive = {};
      if (single_slot) {
        primitive.material_triangle_and_sign = uint(tri_index);
      }
      else {
        primitive.material_id = uint(
            std::clamp(material_indices[tri_faces[tri_index]], 0, material_slot_count - 1));
      }
      const float3 v0 = positions[corner_verts[tri.x]];
      const float3 v1 = positions[corner_verts[tri.y]];
      const float3 v2 = positions[corner_verts[tri.z]];
      const float3 face_normal = math::cross(v1 - v0, v2 - v0);
      const float3 fn = math::length_squared(face_normal) > 1e-20f ?
                            math::normalize(face_normal) :
                            float3(0.0f, 0.0f, 1.0f);
      write_normals(primitive, tri_index, pt_pack_oct_normal_snorm16x2(fn));
      primitive.area = 0.5f * math::length(face_normal);
      TriAuxRecord aux_tri = {};
      aux_tri.uv0 = uv_attr[tri.x];
      aux_tri.uv1 = uv_attr[tri.y];
      aux_tri.uv2 = uv_attr[tri.z];
      if (mesh_needs_tangents) {
        write_tangent(primitive, aux_tri, v1 - v0, v2 - v0, fn);
      }
      else {
        primitive.tangent_packed = default_tangent;
      }
      geometry.local_primitives[tri_index] = primitive;
      geometry.local_tri_aux[tri_index] = aux_tri;
    }
  });

  geometry.material_triangles.clear();
  geometry.material_triangles.resize(std::max(material_slot_count, 1), 0u);
  if (single_slot) {
    geometry.material_triangles[0] = uint(triangle_count);
  }
  else {
    for (PrimitiveRecord &primitive : geometry.local_primitives) {
      primitive.material_triangle_and_sign |= geometry.material_triangles[primitive.material_id]++;
    }
  }
  geometry.light_triangles.clear();
  geometry.cached_totcol = material_slot_count;
  geometry.cached_corner_verts = corner_verts.data();
  geometry.cached_uv_data = uv_attr.data();
  geometry.cached_mat_index_data = single_slot ? nullptr : material_indices.data();
  geometry.cached_mesh_needs_tangents = mesh_needs_tangents;
  geometry.tri_aux_dirty = true;
  geometry.cpu_data_released = false;
}

static int4 pt_local_shadow_receiver_rect(const draw::View &view,
                                           int2 extent,
                                           float3 center,
                                           float radius,
                                           const LightData *area_light = nullptr)
{
  const int4 full(int2(0), extent);
  for (const float4 &plane : view.frustum_planes_get()) {
    if (math::dot(plane.xyz(), center) + plane.w < -radius) {
      return int4(0);
    }
  }
  const float4x4 matrix = view.persmat();
  float2 lo(1.0f), hi(-1.0f);
  if (area_light != nullptr && is_area_light(area_light->type)) {
    const float3 ax = math::normalize(area_light->x_axis());
    const float3 ay = math::normalize(area_light->y_axis());
    const float3 az = math::normalize(area_light->z_axis());
    for (const int corner : IndexRange(8)) {
      const float sx = (corner & 1) ? radius : -radius;
      const float sy = (corner & 2) ? radius : -radius;
      const float sz = (corner & 4) ? 0.0f : -radius;
      const float3 world_pt = center + ax * sx + ay * sy + az * sz;
      const float4 clip = matrix * float4(world_pt, 1.0f);
      if (!(clip.w > 1e-6f)) {
        return full;
      }
      const float2 ndc = clip.xy() / clip.w;
      lo = math::min(lo, ndc);
      hi = math::max(hi, ndc);
    }
  }
  else {
    for (const int corner : IndexRange(8)) {
      const float3 sign((corner & 1) ? 1 : -1, (corner & 2) ? 1 : -1, (corner & 4) ? 1 : -1);
      const float4 clip = matrix * float4(center + sign * radius, 1.0f);
      if (!(clip.w > 1e-6f)) {
        return full;
      }
      const float2 ndc = clip.xy() / clip.w;
      lo = math::min(lo, ndc);
      hi = math::max(hi, ndc);
    }
  }
  if (hi.x < -1.0f || lo.x > 1.0f || hi.y < -1.0f || lo.y > 1.0f) {
    return int4(0);
  }
  const float2 scale = float2(extent) * 0.5f;
  const int2 begin = math::clamp(
      int2(math::floor((math::clamp(lo, float2(-1), float2(1)) + 1.0f) * scale)) - 1,
      int2(0),
      extent);
  const int2 end = math::clamp(
      int2(math::ceil((math::clamp(hi, float2(-1), float2(1)) + 1.0f) * scale)) + 1,
      int2(0),
      extent);
  return int4(begin, math::max(end - begin, int2(0)));
}

bool PathTracingModule::has_pt_hardware_shadow_pipeline() const
{
#ifdef WITH_EEVEE_PT_SER
  return rt_shadow_pipeline_ != nullptr && rt_shadow_pipeline_->is_valid();
#else
  return false;
#endif
}

bool PathTracingModule::can_use_pt_hardware_shadows() const
{
#ifdef WITH_EEVEE_PT_SER
  return (enabled_ || scene_only_) && tlas_ != nullptr && prim_buf_valid_ &&
         data_buf_.instance_count > 0u && rt_shadow_pipeline_ != nullptr &&
         rt_shadow_pipeline_->is_valid();
#else
  return false;
#endif
}

bool PathTracingModule::fill_pt_shadow_forward_bindings(PTShadowForwardBindings &r_bindings)
{
  gpu::TopLevelAS *as = tlas_.get();
  if ((!enabled_ && !scene_only_) || as == nullptr) {
    if (!empty_tlas_) {
      empty_tlas_ = gpu::TopLevelASPtr(GPU_ray_tracing_tlas_alloc("EEVEEEmptyTLAS"));
      if (!empty_tlas_->build()) {
        empty_tlas_.reset();
        return false;
      }
    }
    as = empty_tlas_.get();
  }
  if (as == nullptr) {
    return false;
  }
  if (static_cast<gpu::StorageBuf *>(instance_buf_) == nullptr) {
    instance_buf_.resize(1);
    instance_buf_[0] = {};
    instance_buf_.push_update();
  }
  if (static_cast<gpu::StorageBuf *>(material_buf_) == nullptr) {
    material_buf_.resize(1);
    material_buf_[0] = {};
    material_buf_.push_update();
  }
  if (surface_samples_.capacity() <= 0) {
    surface_samples_.set_capacity(1);
  }
  if (static_cast<gpu::StorageBuf *>(pt_shadow_alpha_buf_) == nullptr) {
    pt_shadow_alpha_buf_.resize(1);
    pt_shadow_alpha_buf_[0] = 0u;
    pt_shadow_alpha_buf_.push_update();
  }
  r_bindings.tlas = as;
  r_bindings.instances = instance_buf_;
  r_bindings.primitives = primitive_buf_;
  r_bindings.tri_aux = tri_aux_buf_;
  r_bindings.materials = material_buf_;
  r_bindings.surface_samples = surface_samples_;
  r_bindings.shadow_alpha = pt_shadow_alpha_buf_;
  r_bindings.shadow_geometry_flags = (pt_shadow_has_alpha_ ? 1u : 0u) |
                                     (has_transparent_shadows_ ? 2u : 0u) | 4u |
                                     (pt_shadow_has_hidden_ ? 8u : 0u);
  return true;
}

void PathTracingModule::ensure_surfaces_evaluated()
{
  if (!surface_batches_.is_empty()) {
    ScopedTelemetrySample surf_sample(inst_.telemetry, TelemetryStageId::PTSurfaceEval);
    evaluate_surfaces(inst_.main_view.surface_eval_view());
  }
}

bool PathTracingModule::render_hardware_shadows(draw::View &view,
                                                gpu::Texture *depth_tx,
                                                gpu::Texture *visibility_tx,
                                                gpu::Texture *overlap_tx,
                                                int2 extent,
                                                bool from_prepass,
                                                gpu::Texture *hit_world_pos_tx,
                                                gpu::Texture *hit_normal_tx,
                                                gpu::Texture *hit_identity_tx,
                                                bool request_overlap,
                                                gpu::Texture *receiver_mask_tx)
{
#ifndef WITH_EEVEE_PT_SER
  UNUSED_VARS(view,
              depth_tx,
              visibility_tx,
              overlap_tx,
              extent,
              from_prepass,
              hit_world_pos_tx,
              hit_normal_tx,
              hit_identity_tx,
              request_overlap,
              receiver_mask_tx);
  return false;
#else
  if (!rt_shadow_pipeline_ || !rt_shadow_pipeline_->is_valid() || tlas_ == nullptr ||
      visibility_tx == nullptr || extent.x <= 0 || extent.y <= 0)
  {
    return false;
  }
  const bool hit_receiver = (hit_world_pos_tx != nullptr && hit_normal_tx != nullptr &&
                             hit_identity_tx != nullptr);
  const int lights_len = inst_.lights.light_count();
  Vector<PTShadowLightRecord> active_lights;
  int max_w = 0;
  int max_h = 0;
  const bool tight_rect = !hit_receiver && !inst_.raytracing.has_material_shadow_shaders() &&
                          !inst_.pipelines.has_hardware_receiver_depth && !from_prepass &&
                          !inst_.pipelines.deferred.uses_hardware_shadow_prepass();
  ensure_surfaces_evaluated();
  for (int i = 0; i < lights_len; i++) {
    const LightData &light = inst_.lights.sync_light(i);
    if (light.hwrt_shadow_layer < 0) {
      continue;
    }
    int4 rect(int2(0), extent);
    float influence_radius = 0.0f;
    if (!is_sun_light(light.type) && tight_rect) {
      const float radius = light.local.local.influence_radius_max;
      if (radius > 0.0f && std::isfinite(radius)) {
        influence_radius = radius * (1.0f + 1e-5f) + 1e-6f;
        rect = pt_local_shadow_receiver_rect(
            view, extent, light.position(), influence_radius, &light);
        if (rect.z == 0 || rect.w == 0) {
          continue;
        }
      }
    }
    PTShadowLightRecord rec = {};
    if (is_sun_light(light.type)) {
      const int world_sun_slot = (light.color.x < 0.0f) ?
                                     inst_.lights.world_sun_direction_offset(i) :
                                     -1;
      rec.layer_type_slot_pad = int4(light.hwrt_shadow_layer, 0, world_sun_slot, 0);
      rec.dir_or_pos_radius = float4(math::normalize(float3(light.sun.direction)),
                                     light.hwrt_shadow_size);
    }
    else {
      rec.layer_type_slot_pad = int4(light.hwrt_shadow_layer, int(light.type), -1, 0);
      rec.dir_or_pos_radius = float4(light.position(), light.hwrt_shadow_size);
      rec.x_axis_size_x = float4(
          light.x_axis(), is_area_light(light.type) ? light.area.hwrt_shadow_half_size.x : 0.0f);
      rec.y_axis_size_y = float4(
          light.y_axis(), is_area_light(light.type) ? light.area.hwrt_shadow_half_size.y : 0.0f);
      const float3 shadow_offset = light.x_axis() * light.local.local.shadow_position.x +
                                   light.y_axis() * light.local.local.shadow_position.y +
                                   light.z_axis() * light.local.local.shadow_position.z;
      rec.shadow_offset_infl = float4(shadow_offset, influence_radius);
      const float3 z_ax = math::normalize(light.z_axis());
      const float spot_tan_v = is_spot_light(light.type) ? light.spot.spot_tan : -1.0f;
      rec.z_axis_spot_tan = float4(z_ax, spot_tan_v);
      const float2 s_inv = is_spot_light(light.type) ? light.spot.spot_size_inv : float2(1.0f);
      const float sh_rad = is_area_light(light.type) ?
                               math::length(light.area.size) :
                               light.local.local.shape_radius;
      rec.spot_size_inv_pad = float4(s_inv.x, s_inv.y, sh_rad, 0.0f);
    }
    rec.link_mask_pad = uint4(light.shadow_set_membership.x, light.shadow_set_membership.y, 0u, 0u);
    rec.receiver_rect = rect;
    max_w = std::max(max_w, rect.z);
    max_h = std::max(max_h, rect.w);
    active_lights.append(rec);
  }
  if (active_lights.is_empty() || max_w <= 0 || max_h <= 0) {
    return true;
  }

  const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  pt_shadow_dummy_2d_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), GPU_TEXTURE_USAGE_SHADER_READ, zero4);
  if (pt_shadow_dummy_uint_tx_.ensure_2d(
          gpu::TextureFormat::UINT_32_32_32_32, int2(1), GPU_TEXTURE_USAGE_SHADER_READ))
  {
    pt_shadow_dummy_uint_tx_.clear(uint4(0u));
  }
  pt_shadow_dummy_arr_tx_.ensure_2d_array(
      gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ, zero4);
  if (pt_shadow_dummy_uarr_tx_.ensure_2d_array(
          gpu::TextureFormat::UINT_32, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ))
  {
    pt_shadow_dummy_uarr_tx_.clear(uint4(0u));
  }
  if (pt_shadow_dummy_overlap_tx_.ensure_2d_array(
          gpu::TextureFormat::UNORM_8,
          int2(1),
          1,
          GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE))
  {
    pt_shadow_dummy_overlap_tx_.clear(float4(0.0f));
  }
  if (pt_shadow_dummy_mat_tx_.ensure_2d(
          gpu::TextureFormat::UNORM_8_8_8_8, int2(1), GPU_TEXTURE_USAGE_SHADER_READ))
  {
    pt_shadow_dummy_mat_tx_.clear(float4(1.0f));
  }

  ensure_active_mat_textures();
  data_buf_.push_update();

  const bool prepass_normal_complete = !inst_.pipelines.has_raycast ||
                                       !inst_.pipelines.deferred.has_raycast_hidden_prepass();
  gpu::Texture *prepass_normal = (from_prepass && prepass_normal_complete) ?
                                     inst_.render_buffers.prepass_normal_tx.gpu_texture() :
                                     nullptr;
  const int receiver_source = hit_receiver ? 3 : (!from_prepass ? 0 : (prepass_normal ? 1 : 2));
  const SceneEEVEE &options = inst_.scene->eevee;
  const float saturation = enabled_ ? 1.0f : options.hardware_raytracing_shadow_color_intensity;
  const float transparency = enabled_ ? 1.0f : options.hardware_raytracing_shadow_transparency;
  const bool nav_throttle = inst_.is_viewport() && !inst_.is_viewport_image_render &&
                            (inst_.is_navigating || inst_.is_transforming);
  /* Reduce samples while navigating, keeping visibility through layered casters stable. */
  const int sample_count = nav_throttle ? 1 :
                                          clamp_i(options.hardware_raytracing_shadow_samples, 1, 16);
  const bool write_overlap = request_overlap && overlap_tx != nullptr;
  const char *soft_term_env = std::getenv("BLENDER_EEVEE_HWRT_SOFT_TERMINATOR");
  const bool soft_term_requested =
      (soft_term_env != nullptr) && (soft_term_env[0] != '\0') &&
      !(soft_term_env[0] == '0' && soft_term_env[1] == '\0');
  const bool allow_soft_terminator =
      soft_term_requested && !hit_receiver && !write_overlap && !has_transparent_shadows_;
  const bool use_receiver_mask = enabled_ && from_prepass && !hit_receiver &&
                                 prepass_normal != nullptr &&
                                 !inst_.pipelines.deferred.has_world_surface();
  const uint opt_flags = ((hit_receiver || inst_.pipelines.hardware_shadow_classifies_receivers()) ?
                              (1u << 0u) :
                              0u) |
                         (write_overlap ? (1u << 1u) : 0u) |
                         ((!hit_receiver && inst_.pipelines.has_hardware_receiver_depth) ?
                              (1u << 2u) :
                              0u) |
                         (GPU_ray_tracing_position_fetch_support() ? (1u << 3u) : 0u) |
                         (has_transparent_shadows_ ? (1u << 4u) : 0u) |
                         (allow_soft_terminator ? (1u << 5u) : 0u) |
                         (use_receiver_mask ? (1u << 6u) : 0u) |
                         ((receiver_mask_tx != nullptr && !hit_receiver) ? (1u << 8u) : 0u);

  PTShadowPassHeader hdr = {};
  hdr.viewinv = view.viewinv();
  hdr.wininv = view.wininv();
  hdr.resolution_receiver = int4(extent.x, extent.y, receiver_source, int(active_lights.size()));
  hdr.shadow_params = float4(
      float(sample_count), saturation, transparency, max_shadow_terminator_cutoff_);
  hdr.options = uint4(uint(inst_.sampling.rng_sample_index()),
                      opt_flags,
                      data_buf_.instance_count,
                      data_buf_.primitive_count);

  gpu::StorageBuf *world_sun_buf = inst_.lights.culled_lights_for_shadows();
  gpu::StorageBuf *dummy_u32 = pt_forward_dummy_u32_buf_;
  gpu::StorageBuf *curve_buf = (curve_seg_buf_.size() > 0) ?
                                   static_cast<gpu::StorageBuf *>(curve_seg_buf_) :
                                   dummy_u32;

  gpu::RTDispatchBindings b;
  b.tlas = tlas_.get();
  b.pathtracing_data = data_buf_;
  b.ssbos = {
      instance_buf_,
      primitive_buf_,
      material_buf_,
      dummy_u32,
      dummy_u32, /* inline shadow header (binding 6) */
      dummy_u32, /* inline shadow lights (binding 7) */
      tri_aux_buf_,
      world_sun_buf ? world_sun_buf : dummy_u32,
      dummy_u32, /* unused slot (binding 10) */
      dummy_u32, /* unused slot (binding 11) */
      dummy_u32,
      dummy_u32, /* unused slot (binding 13) */
      dummy_u32,
      dummy_u32, /* unused slot (binding 15) */
      dummy_u32, /* unused slot (binding 32) */
      dummy_u32,
      dummy_u32,
      dummy_u32,
      dummy_u32,
      surface_samples_,
      dummy_u32, /* 20 -> binding 49 */
      dummy_u32, /* 21 -> binding 50 */
      dummy_u32, /* 22 -> binding 51 */
      dummy_u32, /* 23 -> binding 52 */
      dummy_u32, /* 24 -> binding 53 */
      dummy_u32, /* 25 -> binding 54 */
      dummy_u32, /* 26 -> binding 55 */
      curve_buf, /* 27 -> binding 56 */
  };
  b.inline_ssbos.append({4u, &hdr, sizeof(hdr)});
  if (!active_lights.is_empty()) {
    b.inline_ssbos.append(
        {5u, active_lights.data(), size_t(active_lights.size()) * sizeof(PTShadowLightRecord)});
  }
  /* All SSBO bindings are read-only now that legacy shadow tint capture is removed. */
  b.rw_ssbo_binding_mask = 0ULL;
  b.samplers = {
      hit_receiver ? hit_world_pos_tx :
                     (depth_tx ? depth_tx : pt_shadow_dummy_2d_tx_.gpu_texture()),
      (hit_receiver || !inst_.gbuffer.header_tx.is_valid()) ?
          pt_shadow_dummy_uarr_tx_.gpu_texture() :
          inst_.gbuffer.header_tx.gpu_texture(),
      (hit_receiver || !inst_.gbuffer.normal_tx.is_valid()) ?
          pt_shadow_dummy_arr_tx_.gpu_texture() :
          inst_.gbuffer.normal_tx.gpu_texture(),
      hit_receiver ? hit_normal_tx :
                     (prepass_normal ? prepass_normal : pt_shadow_dummy_2d_tx_.gpu_texture()),
      hit_receiver ? hit_identity_tx :
                     (inst_.render_buffers.hwrt_receiver_id_tx.is_valid() ?
                          inst_.render_buffers.hwrt_receiver_id_tx.gpu_texture() :
                          pt_shadow_dummy_uint_tx_.gpu_texture()),
      (receiver_mask_tx != nullptr && !hit_receiver) ? receiver_mask_tx :
                                                       pt_shadow_dummy_mat_tx_.gpu_texture(),
  };
  b.storage_images = {
      visibility_tx,
      write_overlap ? overlap_tx : pt_shadow_dummy_overlap_tx_.gpu_texture(),
  };
  b.bindless_textures = active_mat_textures_;
  b.dummy_texture = pt_shadow_dummy_mat_tx_.gpu_texture();
  b.width = uint32_t(max_w);
  b.height = uint32_t(max_h);
  b.depth = uint32_t(active_lights.size());
  return rt_shadow_pipeline_->dispatch(b);
#endif
}

void PathTracingModule::dump_materials() const
{
  const char *dump = std::getenv("EEVEE_PT_DUMP_MATERIALS");
  const char *path = "pt_materials.json";
  if (dump != nullptr && dump[0] != '\0' && !(dump[0] == '1' && dump[1] == '\0')) {
    path = dump;
  }

  FILE *file = std::fopen(path, "w");
  if (file == nullptr) {
    printf("[PT] Failed to open material dump '%s'\n", path);
    return;
  }

  std::fprintf(file,
               "{\n  \"material_count\": %d,\n  \"materials\": [\n",
               int(materials_.size()));
  for (int i = 0; i < materials_.size(); i++) {
    const MaterialRecord &material = materials_[i];
    const std::string name = i < material_names_.size() ? material_names_[i] : "<unknown>";
    const bool fallback = i < material_is_fallback_.size() && material_is_fallback_[i] != 0;
    std::fprintf(file,
                 "    {\"index\": %d, \"name\": \"%s\", \"fallback\": %s, "
                 "\"base_color\": [%.6f, %.6f, %.6f], \"roughness\": %.6f, "
                 "\"metallic\": %.6f, \"transmission\": %.6f, \"ior\": %.6f, "
                 "\"flags\": %u, \"tex_base\": %d, \"tex_rough\": %d, \"tex_norm\": %d, "
                 "\"tex_alpha\": %d, \"tex_trans\": %d, \"surface_channels\": %u}%s\n",
                 i,
                 json_escape(name).c_str(),
                 fallback ? "true" : "false",
                 material.base_color.x,
                 material.base_color.y,
                 material.base_color.z,
                 material.params.x,
                 material.params.y,
                 material.params.z,
                 material.params.w,
                 material.flags,
                 material.tex_indices0.x,
                 material.tex_indices0.y,
                 material.tex_indices0.w,
                 material.tex_indices1.y,
                 material.tex_indices1.z,
                 material.surface_grid.z,
                 i + 1 < materials_.size() ? "," : "");
  }
  std::fprintf(file, "  ]\n}\n");
  std::fclose(file);
  printf("[PT] Materials dumped to %s (%d materials)\n", path, int(materials_.size()));
}

}  // namespace blender::eevee
