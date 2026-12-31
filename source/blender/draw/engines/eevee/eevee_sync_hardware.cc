/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Sync-time material proxies from Nuru c603d408e9f3.
 * Traversal uses bounded physical proxies, not the NPR display graph.
 */

#include "BKE_compute_context_cache.hh"
#include "BKE_image.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_object.hh"
#include "BLI_hash.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_rotation.hh"
#include "BLI_string_utf8.hh"
#include "DEG_depsgraph.hh"
#include "DNA_image_types.h"
#include "DNA_node_types.h"
#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include "GPU_pass.hh"
#include "GPU_vertex_format.hh"
#include "NOD_shader.h"
#include "NOD_socket_value_inference.hh"

#include "eevee_instance.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace blender::eevee {

struct HardwareMaterialProxy : GPUHardwareRaytraceShadowMaterial {
  GPUHardwareRaytraceShadowAlpha shadow_alpha;
};

static const bNodeLink *shadow_alpha_input_link(const bNodeSocket *socket)
{
  const bNodeLink *link = socket ? socket->link : nullptr;
  /* Resolve reroutes without changing the graph or following muted links. */
  while (link && (link->flag & NODE_LINK_VALID) && link->is_used()) {
    if (link->fromnode->type_legacy != NODE_REROUTE) {
      return link;
    }
    link = link->fromnode->input_sockets().first()->link;
  }
  return nullptr;
}

static GPUHardwareRaytraceShadowAlpha shadow_alpha_texture(const bNodeSocket *alpha_socket)
{
  const bNodeLink *alpha = shadow_alpha_input_link(alpha_socket);
  if (!alpha || alpha->fromnode->type_legacy != SH_NODE_TEX_IMAGE ||
      StringRef(alpha->fromsock->identifier) != "Alpha")
  {
    return {};
  }
  const bNode &node = *alpha->fromnode;
  blender::Image *image = id_cast<blender::Image *>(node.id);
  const auto *texture = static_cast<const NodeTexImage *>(node.storage);
  if (node.flag & NODE_MUTED || !image || !texture ||
      !ELEM(image->source, IMA_SRC_FILE, IMA_SRC_GENERATED) ||
      texture->projection != SHD_PROJ_FLAT ||
      !ELEM(texture->interpolation, SHD_INTERP_LINEAR, SHD_INTERP_CLOSEST))
  {
    return {};
  }

  GPUHardwareRaytraceShadowAlpha result;
  result.image = image;
  result.image_update = image->runtime ? image->runtime->update_count : 0;
  result.extension = texture->extension;
  result.nearest = texture->interpolation == SHD_INTERP_CLOSEST;
  SNPRINTF_UTF8(result.uv_attribute, "%s", "a");
  const bNodeLink *uv = shadow_alpha_input_link(node.input_by_identifier("Vector"_ustr));
  if (uv && uv->fromnode->type_legacy == SH_NODE_MAPPING) {
    const bNode &mapping = *uv->fromnode;
    if (mapping.flag & NODE_MUTED ||
        !ELEM(mapping.custom1, NODE_MAPPING_TYPE_POINT, NODE_MAPPING_TYPE_VECTOR))
    {
      return {};
    }
    const bNodeSocket *location = mapping.input_by_identifier("Location"_ustr);
    const bNodeSocket *rotation = mapping.input_by_identifier("Rotation"_ustr);
    const bNodeSocket *scale = mapping.input_by_identifier("Scale"_ustr);
    if (!location || location->link || !rotation || rotation->link || !scale || scale->link) {
      return {};
    }
    const float3 translation = mapping.custom1 == NODE_MAPPING_TYPE_POINT ?
                                   float3(location->default_value_typed<bNodeSocketValueVector>()->value) :
                                   float3(0);
    const float3 angles(rotation->default_value_typed<bNodeSocketValueVector>()->value);
    const float3 factors(scale->default_value_typed<bNodeSocketValueVector>()->value);
    const float4x4 transform = math::from_loc_rot_scale<float4x4>(
        translation, math::EulerXYZ(angles), factors);
    result.uv_x = float4(transform[0][0], transform[1][0], transform[3][0], 0);
    result.uv_y = float4(transform[0][1], transform[1][1], transform[3][1], 0);
    uv = shadow_alpha_input_link(mapping.input_by_identifier("Vector"_ustr));
    if (!uv) {
      return {};
    }
  }
  if (uv) {
    if (uv->fromnode->type_legacy != SH_NODE_UVMAP || !uv->fromnode->storage ||
        uv->fromnode->custom1 != 0 || (uv->fromnode->flag & NODE_MUTED))
    {
      return {};
    }
    const auto *uv_map = static_cast<const NodeShaderUVMap *>(uv->fromnode->storage);
    if (uv_map->uv_map[0]) {
      char safe_name[GPU_MAX_SAFE_ATTR_NAME];
      GPU_vertformat_safe_attr_name(uv_map->uv_map, safe_name, sizeof(safe_name));
      SNPRINTF_UTF8(result.uv_attribute, "a%s", safe_name);
    }
  }
  return result;
}

static float3 socket_color_value(const bNodeSocket *socket)
{
  if (socket == nullptr || socket->default_value == nullptr) {
    return float3(0.0f);
  }
  const float *rgba = static_cast<const bNodeSocketValueRGBA *>(socket->default_value)->value;
  return float3(rgba[0], rgba[1], rgba[2]);
}

static float socket_float_value(const bNodeSocket *socket)
{
  if (socket == nullptr || socket->default_value == nullptr) {
    return 0.0f;
  }
  return static_cast<const bNodeSocketValueFloat *>(socket->default_value)->value;
}

static std::optional<float3> static_socket_color_value(const bNodeSocket *socket,
                                                       nodes::SocketValueInferencer &inferencer)
{
  if (!socket || !socket->link) {
    return socket_color_value(socket);
  }
  const bNodeLink *link = shadow_alpha_input_link(socket);
  if (link && link->fromnode->type_legacy == SH_NODE_RGB &&
      !(link->fromnode->flag & NODE_MUTED))
  {
    return socket_color_value(link->fromsock);
  }
  return inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float3>();
}

static float inferred_socket_float_value(const bNodeSocket *socket,
                                         nodes::SocketValueInferencer &inferencer)
{
  if (socket == nullptr) {
    return 0.0f;
  }
  if (const std::optional<float> value = inferencer.get_socket_value({nullptr, socket})
                                               .get_if_primitive<float>())
  {
    return *value;
  }
  return socket_float_value(socket);
}

static bool inferred_socket_float_is_dynamic(const bNodeSocket *socket,
                                             nodes::SocketValueInferencer &inferencer)
{
  if (socket == nullptr || socket->link == nullptr) {
    return false;
  }
  /* Linked float inputs only stay static when the inferencer can constant-fold them. */
  return !inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float>().has_value();
}

static const bNodeSocket *material_output_surface_socket(const blender::Material *blender_mat)
{
  const bNode *output_node = ntreeShaderOutputNode(
      const_cast<bNodeTree *>(blender_mat->nodetree), SHD_OUTPUT_EEVEE);
  if (output_node == nullptr) {
    return nullptr;
  }
  return bke::node_find_socket(*output_node, SOCK_IN, "Surface"_ustr);
}

static const bNodeSocket *material_shadow_output_surface_socket(
    const blender::Material *blender_mat)
{
  const bNode *ray_out = ntreeShaderRaySurfaceOutputNode(blender_mat->nodetree);
  if (ray_out != nullptr && !ray_out->is_muted()) {
    const bNodeSocket *ray_sock = bke::node_find_socket(*ray_out, SOCK_IN, "Surface"_ustr);
    if (ray_sock != nullptr && ray_sock->link != nullptr && ray_sock->link->is_used()) {
      return ray_sock;
    }
  }
  return material_output_surface_socket(blender_mat);
}

struct LinkedShaderNode {
  const bNode *node = nullptr;
  /** Accumulated Mix/Add Shader weight along the path from the surface output. */
  float weight = 1.0f;
};

static void linked_shader_nodes_append(const bNodeSocket *shader_socket,
                                       nodes::SocketValueInferencer &inferencer,
                                       const int depth,
                                       const float weight,
                                       Vector<LinkedShaderNode> &nodes)
{
  if (shader_socket == nullptr || shader_socket->link == nullptr || depth > 16) {
    return;
  }
  const bNode *node = shader_socket->link->fromnode;
  if (node == nullptr) {
    return;
  }

  switch (node->type_legacy) {
    case NODE_REROUTE: {
      const Span<const bNodeSocket *> inputs = node->input_sockets();
      if (!inputs.is_empty()) {
        linked_shader_nodes_append(inputs[0], inferencer, depth + 1, weight, nodes);
      }
      return;
    }
    case SH_NODE_ADD_SHADER: {
      const Span<const bNodeSocket *> inputs = node->input_sockets();
      if (inputs.size() > 0) {
        linked_shader_nodes_append(inputs[0], inferencer, depth + 1, weight, nodes);
      }
      if (inputs.size() > 1) {
        linked_shader_nodes_append(inputs[1], inferencer, depth + 1, weight, nodes);
      }
      return;
    }
    case SH_NODE_MIX_SHADER: {
      const Span<const bNodeSocket *> inputs = node->input_sockets();
      if (inputs.size() < 3) {
        return;
      }
      const float fac = math::clamp(inferred_socket_float_value(inputs[0], inferencer), 0.0f, 1.0f);
      if (fac < 1.0f - 1.0e-3f) {
        linked_shader_nodes_append(inputs[1], inferencer, depth + 1, weight * (1.0f - fac), nodes);
      }
      if (fac > 1.0e-3f) {
        linked_shader_nodes_append(inputs[2], inferencer, depth + 1, weight * fac, nodes);
      }
      return;
    }
    default:
      nodes.append({node, weight});
      return;
  }
}

static Vector<LinkedShaderNode> linked_shader_nodes_weighted_from_surface(
    const blender::Material *blender_mat, nodes::SocketValueInferencer &inferencer)
{
  Vector<LinkedShaderNode> nodes;
  linked_shader_nodes_append(
      material_output_surface_socket(blender_mat), inferencer, 0, 1.0f, nodes);
  return nodes;
}

static Vector<const bNode *> linked_shader_nodes_from_surface(const blender::Material *blender_mat,
                                                             nodes::SocketValueInferencer &inferencer)
{
  Vector<const bNode *> nodes;
  for (const LinkedShaderNode &linked :
       linked_shader_nodes_weighted_from_surface(blender_mat, inferencer))
  {
    nodes.append(linked.node);
  }
  return nodes;
}

static Vector<const bNode *> linked_shader_nodes_from_socket(const bNodeSocket *shader_socket,
                                                            nodes::SocketValueInferencer &inferencer)
{
  Vector<LinkedShaderNode> weighted;
  linked_shader_nodes_append(shader_socket, inferencer, 0, 1.0f, weighted);
  Vector<const bNode *> nodes;
  for (const LinkedShaderNode &linked : weighted) {
    nodes.append(linked.node);
  }
  return nodes;
}

/* Read-only scalar constant folder evaluated strictly under RAY_TYPE_SHADOW semantics
 * matching gpu_shader_material_light_path.bsl.hh. Returns std::nullopt if dynamic. */
static std::optional<float> shadow_ray_constant_float(const bNodeSocket *socket,
                                                      nodes::SocketValueInferencer &inferencer,
                                                      const int depth = 0)
{
  if (socket == nullptr || depth > 16) {
    return std::nullopt;
  }
  if (socket->link == nullptr) {
    return socket_float_value(socket);
  }
  const bNodeLink *link = shadow_alpha_input_link(socket);
  if (link == nullptr) {
    return socket_float_value(socket);
  }
  const bNode &node = *link->fromnode;
  if (node.flag & NODE_MUTED) {
    return std::nullopt;
  }
  switch (node.type_legacy) {
    case SH_NODE_VALUE:
      return socket_float_value(link->fromsock);
    case SH_NODE_LIGHT_PATH: {
      const StringRef output = link->fromsock->identifier;
      if (output == "Is Shadow Ray") {
        return 1.0f;
      }
      if (output == "Is Camera Ray" || output == "Is Diffuse Ray" || output == "Is Glossy Ray" ||
          output == "Is Singular Ray" || output == "Is Reflection Ray" ||
          output == "Is Transmission Ray" || output == "Is Volume Scatter Ray" ||
          output == "Diffuse Depth" || output == "Glossy Depth" ||
          output == "Transmission Depth" || output == "Transparent Depth" ||
          output == "Portal Depth")
      {
        return 0.0f;
      }
      return std::nullopt;
    }
    case SH_NODE_MATH: {
      const auto inputs = node.input_sockets();
      if (inputs.is_empty()) {
        return std::nullopt;
      }
      const std::optional<float> a = shadow_ray_constant_float(inputs[0], inferencer, depth + 1);
      if (!a.has_value()) {
        return std::nullopt;
      }
      const int op = node.custom1;
      float res = 0.0f;
      if (op == NODE_MATH_ABSOLUTE) {
        res = std::fabs(*a);
      }
      else {
        if (inputs.size() < 2) {
          return std::nullopt;
        }
        const std::optional<float> b = shadow_ray_constant_float(inputs[1], inferencer, depth + 1);
        if (!b.has_value()) {
          return std::nullopt;
        }
        switch (op) {
          case NODE_MATH_ADD:
            res = *a + *b;
            break;
          case NODE_MATH_SUBTRACT:
            res = *a - *b;
            break;
          case NODE_MATH_MULTIPLY:
            res = *a * *b;
            break;
          case NODE_MATH_DIVIDE:
            res = (*b != 0.0f) ? (*a / *b) : 0.0f;
            break;
          case NODE_MATH_MINIMUM:
            res = std::min(*a, *b);
            break;
          case NODE_MATH_MAXIMUM:
            res = std::max(*a, *b);
            break;
          case NODE_MATH_LESS_THAN:
            res = (*a < *b) ? 1.0f : 0.0f;
            break;
          case NODE_MATH_GREATER_THAN:
            res = (*a > *b) ? 1.0f : 0.0f;
            break;
          case NODE_MATH_POWER:
            res = std::pow(*a, *b);
            break;
          case NODE_MATH_MODULO:
            res = (*b != 0.0f) ? std::fmod(*a, *b) : 0.0f;
            break;
          case NODE_MATH_COMPARE: {
            if (inputs.size() < 3) {
              return std::nullopt;
            }
            const std::optional<float> c = shadow_ray_constant_float(
                inputs[2], inferencer, depth + 1);
            if (!c.has_value()) {
              return std::nullopt;
            }
            res = ((*a == *b) || (std::fabs(*a - *b) <= std::max(*c, 1e-5f))) ? 1.0f : 0.0f;
            break;
          }
          case NODE_MATH_MULTIPLY_ADD: {
            if (inputs.size() < 3) {
              return std::nullopt;
            }
            const std::optional<float> c = shadow_ray_constant_float(
                inputs[2], inferencer, depth + 1);
            if (!c.has_value()) {
              return std::nullopt;
            }
            res = (*a) * (*b) + (*c);
            break;
          }
          default:
            return inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float>();
        }
      }
      if (!std::isfinite(res)) {
        return std::nullopt;
      }
      if ((node.custom2 & SHD_MATH_CLAMP) != 0) {
        res = math::clamp(res, 0.0f, 1.0f);
      }
      return res;
    }
    case SH_NODE_CLAMP: {
      const std::optional<float> val = shadow_ray_constant_float(
          node.input_by_identifier("Value"_ustr), inferencer, depth + 1);
      const std::optional<float> lo = shadow_ray_constant_float(
          node.input_by_identifier("Min"_ustr), inferencer, depth + 1);
      const std::optional<float> hi = shadow_ray_constant_float(
          node.input_by_identifier("Max"_ustr), inferencer, depth + 1);
      if (!val.has_value() || !lo.has_value() || !hi.has_value()) {
        return std::nullopt;
      }
      if (node.custom1 == NODE_CLAMP_RANGE && *lo > *hi) {
        return math::clamp(*val, *hi, *lo);
      }
      /* Min Max applies both bounds in order, even when they are reversed. */
      return std::min(std::max(*val, *lo), *hi);
    }
    case SH_NODE_MAP_RANGE: {
      const auto *storage = static_cast<const NodeMapRange *>(node.storage);
      if (!storage || eCustomDataType(storage->data_type) != CD_PROP_FLOAT ||
          storage->interpolation_type != NODE_MAP_RANGE_LINEAR)
      {
        return inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float>();
      }
      const std::optional<float> to_min = shadow_ray_constant_float(
          node.input_by_identifier("To Min"_ustr), inferencer, depth + 1);
      const std::optional<float> to_max = shadow_ray_constant_float(
          node.input_by_identifier("To Max"_ustr), inferencer, depth + 1);
      if (!to_min.has_value() || !to_max.has_value()) {
        return std::nullopt;
      }
      if (storage->clamp && *to_min == *to_max) {
        return *to_min;
      }
      const std::optional<float> from_min = shadow_ray_constant_float(
          node.input_by_identifier("From Min"_ustr), inferencer, depth + 1);
      const std::optional<float> from_max = shadow_ray_constant_float(
          node.input_by_identifier("From Max"_ustr), inferencer, depth + 1);
      if (!from_min.has_value() || !from_max.has_value()) {
        return std::nullopt;
      }
      /* map_range_linear returns zero for an empty input interval before output clamping. */
      float res = 0.0f;
      if (*from_min != *from_max) {
        if (*to_min == *to_max) {
          return *to_min;
        }
        const std::optional<float> val = shadow_ray_constant_float(
            node.input_by_identifier("Value"_ustr), inferencer, depth + 1);
        if (!val.has_value()) {
          return std::nullopt;
        }
        const float t = (*val - *from_min) / (*from_max - *from_min);
        res = *to_min + t * (*to_max - *to_min);
      }
      if (storage->clamp) {
        res = math::clamp(res, std::min(*to_min, *to_max), std::max(*to_min, *to_max));
      }
      return std::isfinite(res) ? std::optional<float>(res) : std::nullopt;
    }
    case SH_NODE_MIX: {
      const auto *storage = static_cast<const NodeShaderMix *>(node.storage);
      if (!storage || storage->data_type != SOCK_FLOAT) {
        return inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float>();
      }
      std::optional<float> fac = shadow_ray_constant_float(
          node.input_by_identifier("Factor_Float"_ustr), inferencer, depth + 1);
      if (!fac.has_value()) {
        return std::nullopt;
      }
      if (storage->clamp_factor) {
        *fac = math::clamp(*fac, 0.0f, 1.0f);
      }
      /* An unclamped Mix extrapolates outside [0, 1] and still needs both inputs. */
      if (*fac == 0.0f) {
        return shadow_ray_constant_float(
            node.input_by_identifier("A_Float"_ustr), inferencer, depth + 1);
      }
      if (*fac == 1.0f) {
        return shadow_ray_constant_float(
            node.input_by_identifier("B_Float"_ustr), inferencer, depth + 1);
      }
      const std::optional<float> a = shadow_ray_constant_float(
          node.input_by_identifier("A_Float"_ustr), inferencer, depth + 1);
      const std::optional<float> b = shadow_ray_constant_float(
          node.input_by_identifier("B_Float"_ustr), inferencer, depth + 1);
      if (!a.has_value() || !b.has_value()) {
        return std::nullopt;
      }
      const float res = math::interpolate(*a, *b, *fac);
      return std::isfinite(res) ? std::optional<float>(res) : std::nullopt;
    }
    default:
      return inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float>();
  }
}

static bool shadow_ray_is_known_opaque_node(const bNode &node,
                                            nodes::SocketValueInferencer &inferencer)
{
  if (ELEM(node.type_legacy,
           SH_NODE_EMISSION,
           SH_NODE_BSDF_DIFFUSE,
           SH_NODE_BSDF_GLOSSY,
           SH_NODE_BSDF_SHEEN,
           SH_NODE_BSDF_TOON,
           SH_NODE_BSDF_METALLIC))
  {
    return true;
  }
  if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
    const std::optional<float> alpha = shadow_ray_constant_float(
        node.input_by_identifier("Alpha"_ustr), inferencer);
    const std::optional<float> transmission = shadow_ray_constant_float(
        node.input_by_identifier("Transmission Weight"_ustr), inferencer);
    return alpha.has_value() && *alpha >= 1.0f - 1.0e-4f && transmission.has_value() &&
           *transmission <= 1.0e-4f;
  }
  return false;
}

static bool shadow_ray_is_white_transparent_no_shadow(const bNodeLink *link,
                                                      nodes::SocketValueInferencer &inferencer,
                                                      const int depth = 0)
{
  if (link == nullptr || !link->is_used() || depth > 8 || (link->fromnode->flag & NODE_MUTED) != 0)
  {
    return false;
  }
  const bNode &node = *link->fromnode;
  if (node.type_legacy == SH_NODE_BSDF_TRANSPARENT) {
    const std::optional<float3> color = static_socket_color_value(
        node.input_by_identifier("Color"_ustr), inferencer);
    return color.has_value() && color->x >= 1.0f - 1.0e-4f && color->y >= 1.0f - 1.0e-4f &&
           color->z >= 1.0f - 1.0e-4f;
  }
  if (node.type_legacy == SH_NODE_ADD_SHADER) {
    const auto inputs = node.input_sockets();
    if (inputs.size() < 2) {
      return false;
    }
    const bNodeLink *l0 = shadow_alpha_input_link(inputs[0]);
    const bNodeLink *l1 = shadow_alpha_input_link(inputs[1]);
    auto is_passive = [&](const bNodeLink *l) {
      if (l == nullptr || !l->is_used()) {
        return true;
      }
      if ((l->fromnode->flag & NODE_MUTED) != 0) {
        return false;
      }
      return l->fromnode->type_legacy == SH_NODE_EMISSION ||
             shadow_ray_is_white_transparent_no_shadow(l, inferencer, depth + 1);
    };
    return (shadow_ray_is_white_transparent_no_shadow(l0, inferencer, depth + 1) &&
            is_passive(l1)) ||
           (shadow_ray_is_white_transparent_no_shadow(l1, inferencer, depth + 1) &&
            is_passive(l0));
  }
  return false;
}

static HardwareMaterialProxy material_hardware_proxy(const blender::Material *blender_mat,
                                                     const bool allow_linear_shadow_alpha = false)
{
  HardwareMaterialProxy proxy;
  if (blender_mat == nullptr || blender_mat->nodetree == nullptr) {
    return proxy;
  }

  blender_mat->nodetree->ensure_topology_cache();
  blender_mat->nodetree->ensure_interface_cache();
  ResourceScope scope;
  bke::ComputeContextCache compute_context_cache;
  nodes::SocketValueInferencer inferencer{
      *blender_mat->nodetree, scope, compute_context_cache};
  const bool alpha_enabled = (blender_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW) != 0;
  /* Fold Light Path and scalar expressions under RAY_TYPE_SHADOW to prune camera-only
   * branches and detect pure-white no-shadow or strictly opaque shadow leaves. */
  const bNodeSocket *surface_sock = material_shadow_output_surface_socket(blender_mat);
  const bNodeLink *surface = shadow_alpha_input_link(surface_sock);
  const bNodeLink *branch = surface;
  for (int depth = 0; depth < 16 && branch &&
                      branch->fromnode->type_legacy == SH_NODE_MIX_SHADER &&
                      !(branch->fromnode->flag & NODE_MUTED);
       depth++)
  {
    const auto inputs = branch->fromnode->input_sockets();
    if (inputs.size() < 3) {
      break;
    }
    const std::optional<float> fac = shadow_ray_constant_float(inputs[0], inferencer);
    if (!fac.has_value()) {
      break;
    }
    if (*fac <= 0.0f) {
      branch = shadow_alpha_input_link(inputs[1]);
    }
    else if (*fac >= 1.0f) {
      branch = shadow_alpha_input_link(inputs[2]);
    }
    else {
      break;
    }
  }
  if (branch && !(branch->fromnode->flag & NODE_MUTED)) {
    const bNode &node = *branch->fromnode;
    if (alpha_enabled && shadow_ray_is_white_transparent_no_shadow(branch, inferencer)) {
      proxy.flags |= GPU_HARDWARE_RAYTRACE_NO_SHADOW;
      proxy.alpha = 0.0f;
      return proxy;
    }
    if (branch != surface && shadow_ray_is_known_opaque_node(node, inferencer)) {
      return proxy;
    }
    /* Detect MixShader(Fac = Geometry.Backfacing, s1, s2) where one side folds to pure white
     * Transparent BSDF under RAY_TYPE_SHADOW (e.g. 5.3 Spikes Hedgehog 452k-tri fur). */
    if (alpha_enabled && node.type_legacy == SH_NODE_MIX_SHADER &&
        node.input_sockets().size() >= 3)
    {
      const auto inputs = node.input_sockets();
      const bNodeLink *fac_link = shadow_alpha_input_link(inputs[0]);
      if (fac_link && fac_link->fromnode->type_legacy == SH_NODE_NEW_GEOMETRY &&
          !(fac_link->fromnode->flag & NODE_MUTED) && fac_link->fromsock != nullptr &&
          StringRef(fac_link->fromsock->identifier) == "Backfacing")
      {
        auto folds_to_white_transparent = [&](const bNodeSocket *s_sock) -> bool {
          const bNodeLink *sl = shadow_alpha_input_link(s_sock);
          for (int d = 0; d < 8 && sl && sl->fromnode->type_legacy == SH_NODE_MIX_SHADER &&
                          !(sl->fromnode->flag & NODE_MUTED);
               d++)
          {
            const auto mi = sl->fromnode->input_sockets();
            if (mi.size() < 3) {
              break;
            }
            const std::optional<float> mf = shadow_ray_constant_float(mi[0], inferencer);
            if (!mf.has_value()) {
              break;
            }
            if (*mf <= 0.0f) {
              sl = shadow_alpha_input_link(mi[1]);
            }
            else if (*mf >= 1.0f) {
              sl = shadow_alpha_input_link(mi[2]);
            }
            else {
              break;
            }
          }
          if (!sl || (sl->fromnode->flag & NODE_MUTED) ||
              sl->fromnode->type_legacy != SH_NODE_BSDF_TRANSPARENT)
          {
            return false;
          }
          const std::optional<float3> col = static_socket_color_value(
              sl->fromnode->input_by_identifier("Color"_ustr), inferencer);
          return col.has_value() && col->x >= 1.0f - 1.0e-4f && col->y >= 1.0f - 1.0e-4f &&
                 col->z >= 1.0f - 1.0e-4f;
        };
        if (folds_to_white_transparent(inputs[2])) {
          proxy.flags |= GPU_HARDWARE_RAYTRACE_SHADOW_BACKFACE_SKIP;
        }
        else if (folds_to_white_transparent(inputs[1])) {
          proxy.flags |= GPU_HARDWARE_RAYTRACE_SHADOW_FRONTFACE_SKIP;
        }
      }
    }
  }
  Vector<const bNode *> nodes;
  if (branch != surface && branch != nullptr && branch->fromnode != nullptr) {
    if (ELEM(branch->fromnode->type_legacy, SH_NODE_MIX_SHADER, SH_NODE_ADD_SHADER)) {
      const auto &inputs = branch->fromnode->input_sockets();
      if (branch->fromnode->type_legacy == SH_NODE_MIX_SHADER && inputs.size() >= 3) {
        const float fac = math::clamp(
            inferred_socket_float_value(inputs[0], inferencer), 0.0f, 1.0f);
        if (fac < 1.0f - 1.0e-3f) {
          nodes.extend(linked_shader_nodes_from_socket(inputs[1], inferencer));
        }
        if (fac > 1.0e-3f) {
          nodes.extend(linked_shader_nodes_from_socket(inputs[2], inferencer));
        }
      }
      else {
        for (const bNodeSocket *in_sock : inputs) {
          nodes.extend(linked_shader_nodes_from_socket(in_sock, inferencer));
        }
      }
    }
    if (nodes.is_empty()) {
      nodes.append(branch->fromnode);
    }
  }
  else {
    nodes = linked_shader_nodes_from_socket(surface_sock, inferencer);
  }
  if (blender_mat->thickness_mode == MA_THICKNESS_SLAB) {
    proxy.flags |= GPU_HARDWARE_RAYTRACE_THIN_WALLED;
  }

  /* Camera cutouts retain raster coverage. Non-constant mixes are evaluated at the
   * intersection. */
  for (const bNode *node : nodes) {
    const bool principled = ELEM(node->type_legacy, SH_NODE_BSDF_PRINCIPLED, SH_NODE_PRINCIPLED_NPR);
    if (!principled || !alpha_enabled) {
      continue;
    }
    const bNodeSocket *alpha = bke::node_find_socket(*node, SOCK_IN, "Alpha"_ustr);
    const bool direct = surface && surface->fromnode == node && !(node->flag & NODE_MUTED);
    if (direct && inferred_socket_float_is_dynamic(alpha, inferencer)) {
      proxy.shadow_alpha = shadow_alpha_texture(alpha);
      if (!allow_linear_shadow_alpha && !proxy.shadow_alpha.nearest) {
        proxy.shadow_alpha = {};
      }
    }
    else if (direct && alpha) {
      proxy.alpha = math::clamp(inferred_socket_float_value(alpha, inferencer), 0.0f, 1.0f);
    }
    break;
  }
  return proxy;
}

static uint64_t gpu_material_runtime_hash(GPUMaterial *gpu_material)
{
  if (gpu_material == nullptr) {
    return 0;
  }

  uint64_t hash = get_default_hash(
      GPU_material_uuid_get(gpu_material),
      GPU_material_graph_key_get(gpu_material),
      GPU_material_compilation_timestamp(gpu_material),
      uint64_t(GPU_material_flag(gpu_material)));
  for (const GPUMaterialTexture &texture : GPU_material_textures(gpu_material)) {
    hash = get_default_hash(hash,
                            texture.ima,
                            texture.iuser_available ? texture.iuser.framenr : 0,
                            texture.iuser_available ? texture.iuser.tile : 0,
                            texture.iuser_available ? texture.iuser.layer : 0);
    hash = get_default_hash(hash,
                            texture.iuser_available ? texture.iuser.pass : 0,
                            texture.iuser_available ? texture.iuser.multi_index : 0,
                            texture.iuser_available ? texture.iuser.view : 0);
  }
  return hash;
}

void SyncModule::begin_sync()
{
  tessellation_passes_.clear();
  raycast_batch_ids_.clear();
  raycast_batch_passes_.clear();
  object_attribute_requests_.clear();
  object_attribute_request_hits_ = 0;
  mesh_attribute_requests_ = 0;
  hardware_raytrace_sync_generation_++;
  hardware_raytrace_scene_entries_.clear();
  pending_shadow_materials_.clear();
  pending_shadow_shells_ = false;
  hwrt_capture_skip_evaluated_ = false;
  skip_hwrt_capture_this_sync_ = false;
  hardware_raytrace_scene_signature_ = 0;
  untraced_shadow_caster_ = nullptr;
}

bool SyncModule::should_skip_hwrt_capture()
{
  if (!hwrt_capture_skip_evaluated_) {
    hwrt_capture_skip_evaluated_ = true;
    const uint64_t deg_update = inst_.depsgraph ? DEG_get_update_count(inst_.depsgraph) : 0;
    const uint64_t gpu_pass_count = GPU_pass_global_compilation_count();
    const int eevee_flag = inst_.scene ? inst_.scene->eevee.flag : 0;
    skip_hwrt_capture_this_sync_ =
        prev_hwrt_scene_unused_ && inst_.is_viewport() && inst_.path_tracing.enabled() &&
        !inst_.is_baking() && !inst_.raytracing.has_material_shadow_shaders() &&
        !inst_.raytracing.use_hardware_raycast() && deg_update != 0 &&
        deg_update == prev_hwrt_deg_update_ && gpu_pass_count == prev_hwrt_gpu_pass_count_ &&
        inst_.materials.material_override == prev_hwrt_mat_override_ &&
        eevee_flag == prev_hwrt_eevee_flag_ && inst_.view_layer == prev_hwrt_view_layer_ &&
        inst_.is_viewport() == prev_hwrt_is_viewport_;
  }
  return skip_hwrt_capture_this_sync_;
}

GPUMaterial *MaterialModule::shadow_shader_get(blender::Material *material,
                                               const eMaterialPipeline pipeline,
                                               const bool outline_shell)
{
  /* Re-sync attaches the hit shaders once background compilation finishes. */
  const bool deferred = !inst_.is_viewport_image_render;
  ShaderModule::MaterialShaderRequest request;
  request.pipeline_type = pipeline;
  request.geometry_type = MAT_GEOM_MESH;
  request.probe_capture = MAT_PROBE_NONE;
  request.deferred_compilation = deferred;
  request.use_outline = false;
  request.outline_shell = outline_shell;
  GPUMaterial *shader = inst_.shaders.material_shader_get(material, material->nodetree, request);
  const GPUMaterialStatus status = shader ? GPU_material_status(shader) : GPU_MAT_FAILED;
  inst_.telemetry.material_sync_add(
      status == GPU_MAT_QUEUED, false, false, status == GPU_MAT_FAILED, material->id.name + 2);
  if (status == GPU_MAT_QUEUED) {
    queued_shaders_count++;
    inst_.pipelines.require_native_shadows("shadow material replay is still compiling",
                                          material->id.name + 2);
    return nullptr;
  }
  if (status != GPU_MAT_SUCCESS) {
    if (shader && std::getenv("BLENDER_EEVEE_HWRT_CACHE_LOG")) {
      std::fprintf(stderr, "EEVEE HWRT shadow shader %s: %s\n",
                   material->id.name + 2, std::string(GPU_material_error_message(shader)).c_str());
    }
    const char *reason = outline_shell ? "unable to evaluate the outline shell caster" :
                                         "unable to compile the shadow material";
    inst_.pipelines.require_native_shadows(reason, material->id.name + 2);
    return nullptr;
  }
  if (deferred && GPU_material_compilation_timestamp(shader) > gpu_pass_last_update_) {
    inst_.sampling.reset();
  }
  inst_.manager->register_material_resources(shader);
  return shader;
}

void SyncModule::capture_shadow_shell(const ObjectHandle &ob_handle, uint32_t blocker_set,
                                      const Material &material, gpu::Batch *batch, int material_slot)
{
  blender::Material *blender_mat = GPU_material_get_material(material.outline_shell_shadow.gpumat);
  GPUMaterial *geometry = inst_.materials.shadow_shader_get(
      blender_mat, MAT_PIPE_HARDWARE_SHELL_GEOMETRY, true);
  if (!geometry) {
    return;
  }
  float shell_alpha = 1.0f;
  bool no_shadow = false;
  if (material.has_outline_shell_transparent_shadows && blender_mat && blender_mat->nodetree) {
    const bNodeTree &tree = *blender_mat->nodetree;
    tree.ensure_topology_cache();
    tree.ensure_interface_cache();
    ResourceScope scope;
    bke::ComputeContextCache compute_context_cache;
    nodes::SocketValueInferencer inferencer{tree, scope, compute_context_cache};
    for (const bNode *node : tree.nodes_by_type("ShaderNodeOutputOutlineShell"_ustr)) {
      if (node->is_muted()) {
        continue;
      }
      if (const bNodeSocket *alpha_sock = bke::node_find_socket(*node, SOCK_IN, "Alpha"_ustr)) {
        shell_alpha = math::clamp(inferred_socket_float_value(alpha_sock, inferencer), 0.0f, 1.0f);
      }
      break;
    }
    no_shadow = (shell_alpha <= 1.0e-4f);
  }
  if (no_shadow) {
    return;
  }
  for (const int instance : IndexRange(ob_handle.instances_count())) {
    ResourceHandle handle = ob_handle.res_handle.sub_handle(instance);
    HardwareRaytraceSceneEntry entry{ObjectKey(ob_handle, instance)};
    entry.batch = batch;
    entry.shell_geometry_material = geometry;
    entry.resource_handle = handle;
    entry.object_to_world = ob_handle.object_to_world(instance);
    entry.material_slot = material_slot;
    entry.recalc = ID_RECALC_GEOMETRY;
    entry.shadow_blocker_set = blocker_set;
    entry.casts_shadow = true;
    entry.visible_raycast = false;
    entry.shadow_material.alpha = shell_alpha;
    entry.shadow_material.flags = 0u;
    hardware_raytrace_scene_entries_.append(std::move(entry));
    pending_shadow_shells_ = true;
  }
}

bool SyncModule::prepare_shadow_shell_batches()
{
  if (!pending_shadow_shells_) {
    return false;
  }
  pending_shadow_shells_ = false;
  GPUVertFormat position_format = {};
  GPU_vertformat_attr_add(&position_format, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  bool have_draws = false;
  for (HardwareRaytraceSceneEntry &entry : hardware_raytrace_scene_entries_) {
    if (!entry.shell_geometry_material) {
      continue;
    }
    gpu::Batch *source = entry.batch;
    uint vertices = 0;
    Vector<gpu::VertBuf *> attributes;
    for (gpu::VertBuf *buffer : source->verts) {
      if (!buffer) {
        continue;
      }
      const GPUVertFormat *format = GPU_vertbuf_get_format(buffer);
      if (!vertices && GPU_vertformat_attr_id_get(format, "pos") >= 0) {
        vertices = GPU_vertbuf_get_vertex_len(buffer);
        if (format->attr_len == 1) {
          continue;
        }
      }
      attributes.append(buffer);
    }
    if (!vertices || attributes.size() >= GPU_BATCH_VBO_MAX_LEN) {
      const std::string reason = std::string("outline caster vertex layout is unsupported (") +
          GPU_material_get_name(entry.shell_geometry_material) + ")";
      inst_.raytracing.report_hardware_shadow_error(reason.c_str());
      return false;
    }
    gpu::VertBuf *positions = GPU_vertbuf_create_on_device(position_format, vertices);
    gpu::Batch *shell = GPU_batch_create_ex(GPU_PRIM_TRIS, positions, source->elem, GPU_BATCH_OWNS_VBO);
    for (gpu::VertBuf *attribute : attributes) {
      GPU_batch_vertbuf_add(shell, attribute, false);
    }
    inst_.raytracing.add_shadow_shell_geometry(entry.shell_geometry_material, source, positions,
                                               entry.resource_handle.sub_handle(0));
    entry.shell_batch = std::shared_ptr<gpu::Batch>(shell, GPU_batch_discard);
    entry.batch = shell;
    hardware_raytrace_scene_signature_ = get_default_hash(hardware_raytrace_scene_signature_, shell);
    have_draws = true;
  }
  return have_draws;
}

void SyncModule::capture_hardware_raytrace_scene_entry(const ObjectHandle &ob_handle,
                                                       uint32_t shadow_blocker_set,
                                                       const Material &material,
                                                       gpu::Batch *geom,
                                                       int material_slot,
                                                       bool is_sculpt)
{
  if (geom == nullptr || !GPU_viewport_hardware_raytracing_support() || inst_.is_baking() ||
      should_skip_hwrt_capture())
  {
    return;
  }
  if (inst_.raytracing.use_hardware_shadows() && material.outline_shell_shadow.sub_pass &&
      ob_handle.object->type == OB_MESH) {
    capture_shadow_shell(ob_handle, shadow_blocker_set, material, geom, material_slot);
  }
  const bool casts_shadow = material.shadow.casts_shadow;
  const bool hardware_shadow_caster = inst_.raytracing.use_hardware_shadows() && casts_shadow;
  if (hardware_shadow_caster && material.tessellation_level > 0) {
    untraced_shadow_caster_ = ob_handle.object;
  }
  GPUMaterial *gpumat = material.shading.gpumat;
  blender::Material *blender_mat = gpumat ? GPU_material_get_material(gpumat) : nullptr;
  const bool visible_raycast = material.has_surface &&
                               !(ob_handle.object->visibility_flag & OB_HIDE_RAYCAST) &&
                               (!blender_mat ||
                                blender_mat->surface_render_method != MA_SURFACE_METHOD_FORWARD);
  if (!hardware_shadow_caster && !visible_raycast) {
    return;
  }
  if (hardware_shadow_caster && blender_mat && ob_handle.instances_count() > 0) {
    pending_shadow_materials_.append(
        {gpumat, IndexRange(hardware_raytrace_scene_entries_.size(), ob_handle.instances_count())});
  }

  const blender::Material *raycast_alpha_material =
      visible_raycast && !is_sculpt && gpumat &&
              GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) ?
          blender_mat :
          nullptr;

  auto mat_reads_hwrt_shadow = [](GPUMaterial *mat) -> bool {
    if (mat == nullptr) {
      return false;
    }
    const eGPUMaterialNPRFeature npr_shadows = GPU_MAT_NPR_SHADOW_STABLE |
                                               GPU_MAT_NPR_SHADOW_TEMPORAL |
                                               GPU_MAT_NPR_SHADOW_SOFT;
    if (GPU_material_flag_get(mat,
                              GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_GLSL_LIGHT_ACCESS |
                                  GPU_MATFLAG_GLSL_SHADOW_ACCESS | GPU_MATFLAG_SHADER_TO_RGBA |
                                  GPU_MATFLAG_NPR_FOREACH_LIGHT) ||
        GPU_material_principled_npr_v2_has(mat) ||
        (GPU_material_npr_features_get(mat) & npr_shadows) != 0)
    {
      return true;
    }
    gpu::Shader *shader = GPU_material_get_shader(mat);
    return shader != nullptr &&
           GPU_shader_get_sampler_binding(shader, "shader_info_hardware_visibility_tx") >= 0;
  };
  const bool hardware_shadow_receiver =
      (blender_mat && blender_mat->surface_render_method == MA_SURFACE_METHOD_FORWARD) ||
      mat_reads_hwrt_shadow(gpumat) || mat_reads_hwrt_shadow(material.npr.gpumat);

  for (const int instance : IndexRange(ob_handle.instances_count())) {
    hardware_raytrace_scene_entries_.append(
        {ObjectKey(ob_handle, instance),
         geom,
         int(ob_handle.recalc),
         ob_handle.res_handle.sub_handle(instance),
         ob_handle.object_to_world(instance),
         1,
         material_slot,
         is_sculpt,
         {},
         0,
         ob_handle.object->shadow_terminator_geometry_offset,
         shadow_blocker_set,
         casts_shadow,
         visible_raycast,
         false,
         hardware_shadow_receiver,
         true,
         {},
         raycast_alpha_material});
  }
}

void SyncModule::resolve_shadow_materials()
{
  if (pending_shadow_materials_.is_empty() || !inst_.raytracing.use_hardware_shadows()) {
    return;
  }
  const bool pt_enabled = inst_.path_tracing.enabled();
  struct ResolvedShadowMaterial {
    HardwareMaterialProxy proxy;
    uint64_t hash;
  };
  Map<GPUMaterial *, ResolvedShadowMaterial> resolved;
  for (const PendingShadowMaterial &pending : pending_shadow_materials_) {
    GPUMaterial *gpu_material = pending.material;
    const ResolvedShadowMaterial &result = resolved.lookup_or_add_cb(gpu_material, [&]() {
      blender::Material *material = GPU_material_get_material(gpu_material);
      HardwareMaterialProxy proxy = material_hardware_proxy(material, pt_enabled);
      return ResolvedShadowMaterial{proxy, gpu_material_runtime_hash(gpu_material)};
    });
    for (const int index : pending.instances) {
      HardwareRaytraceSceneEntry &entry = hardware_raytrace_scene_entries_[index];
      entry.shadow_material = result.proxy;
      entry.shadow_alpha = result.proxy.shadow_alpha;
      entry.material_runtime_hash = result.hash;
      if (result.proxy.shadow_alpha.image) {
        entry.raycast_alpha_material = nullptr;
      }
    }
  }
}

void SyncModule::finalize_hardware_raytrace_scene_entries()
{
  if (!inst_.raytracing.use_hardware_scene()) {
    prev_hwrt_scene_unused_ = inst_.is_viewport() && inst_.path_tracing.enabled() &&
                              !inst_.is_baking() &&
                              !inst_.raytracing.has_material_shadow_shaders() &&
                              !inst_.raytracing.use_hardware_raycast() &&
                              inst_.materials.queued_shaders_count == 0;
    if (prev_hwrt_scene_unused_) {
      prev_hwrt_deg_update_ = inst_.depsgraph ? DEG_get_update_count(inst_.depsgraph) : 0;
      prev_hwrt_gpu_pass_count_ = GPU_pass_global_compilation_count();
      prev_hwrt_mat_override_ = inst_.materials.material_override;
      prev_hwrt_eevee_flag_ = inst_.scene ? inst_.scene->eevee.flag : 0;
      prev_hwrt_view_layer_ = inst_.view_layer;
      prev_hwrt_is_viewport_ = inst_.is_viewport();
    }
    hardware_raytrace_scene_entries_.clear();
    return;
  }
  prev_hwrt_scene_unused_ = false;
  if (skip_hwrt_capture_this_sync_) {
    /* Defensive recovery if HWRT demand unexpectedly appeared after skipping per-object capture. */
    if (inst_.is_viewport()) {
      inst_.sampling.reset();
      DRW_viewport_request_redraw();
    }
  }
  const bool shadows = inst_.raytracing.use_hardware_shadows();
  const bool raycast = inst_.raytracing.use_hardware_raycast();
  hardware_raytrace_scene_entries_.remove_if([&](const HardwareRaytraceSceneEntry &entry) {
    return !(shadows && entry.casts_shadow) && !(raycast && entry.visible_raycast);
  });

  Map<const blender::Material *, GPUHardwareRaytraceShadowAlpha> raycast_alpha;
  for (HardwareRaytraceSceneEntry &entry : hardware_raytrace_scene_entries_) {
    if (raycast && entry.raycast_alpha_material && entry.raycast_alpha_material->nodetree) {
      entry.shadow_alpha = raycast_alpha.lookup_or_add_cb(entry.raycast_alpha_material, [&]() {
        const bNodeTree &tree = *entry.raycast_alpha_material->nodetree;
        tree.ensure_topology_cache();
        tree.ensure_interface_cache();
        ResourceScope scope;
        bke::ComputeContextCache compute_context_cache;
        nodes::SocketValueInferencer inferencer{tree, scope, compute_context_cache};
        for (const bNode *node : linked_shader_nodes_from_surface(entry.raycast_alpha_material,
                                                                inferencer))
        {
          if (node->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
            return shadow_alpha_texture(bke::node_find_socket(*node, SOCK_IN, "Alpha"_ustr));
          }
        }
        return GPUHardwareRaytraceShadowAlpha{};
      });
      entry.raycast_only_alpha = entry.shadow_alpha.image != nullptr;
    }
    entry.raycast_alpha_material = nullptr;
    const bool needs_terminator = entry.shadow_terminator_geometry_offset > 0.0f &&
                                  (!inst_.path_tracing.enabled() || entry.hardware_shadow_receiver);
    entry.needs_surface_normals = raycast || needs_terminator;
    entry.raycast_batch_id = raycast && entry.visible_raycast && !entry.is_sculpt ?
                                 raycast_batch_ids_.lookup_default(entry.batch, 0) :
                                 0;
    hardware_raytrace_scene_signature_ = get_default_hash(
        hardware_raytrace_scene_signature_,
        entry.object_key.hash(),
        entry.batch,
        entry.material_slot,
        entry.is_sculpt,
        get_default_hash(get_default_hash(entry.material_runtime_hash, entry.shadow_material.flags),
                         entry.casts_shadow,
                         entry.visible_raycast,
                         entry.needs_surface_normals,
                         entry.shadow_blocker_set,
                         entry.raycast_batch_id));
  }
}


}  // namespace blender::eevee
