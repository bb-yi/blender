/* SPDX-FileCopyrightText: 2026 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_scene.hh"
#include "BKE_type_conversions.hh"
#include "BLI_color_types.hh"
#include "BLI_resource_scope.hh"
#include "NOD_multi_function.hh"
#include <bit>

namespace blender::eevee {

/** One evaluation per stage. Values have Blender's native socket types until GPU upload. */
class FilterValues {
  ResourceScope scope_;
  Map<const bNodeSocket *, const void *> results_;

 public:
  void set(const bNodeSocket &output, const void *value)
  {
    results_.add_overwrite(&output, value);
  }

  void set_iteration(const bNodeSocket &output, const int iteration)
  {
    set(output, &scope_.construct<int>(iteration));
  }

  const void *read(const bNodeSocket &socket)
  {
    for (const bNodeLink *link : socket.directly_linked_links()) {
      if (socket.in_out == SOCK_IN && link->is_used()) {
        const void *value = results_.lookup_default(link->fromsock, nullptr);
        if (!value || socket.type == link->fromsock->type) {
          return value;
        }
        const CPPType &from = *link->fromsock->typeinfo->base_cpp_type;
        const CPPType &to = *socket.typeinfo->base_cpp_type;
        const auto &conversions = bke::get_implicit_type_conversions();
        if (!conversions.is_convertible(from, to)) {
          return nullptr;
        }
        void *converted = scope_.allocate_owned(to);
        conversions.convert_to_uninitialized(from, to, value, converted);
        return converted;
      }
    }
    if (!socket.default_value || !socket.typeinfo->get_base_cpp_value) {
      return nullptr;
    }
    void *value = scope_.allocate_owned(*socket.typeinfo->base_cpp_type);
    socket.typeinfo->get_base_cpp_value(socket.default_value, value);
    return value;
  }

  bool forward(const bNodeSocket &output, const bNodeSocket &input)
  {
    if (const void *value = read(input)) {
      results_.add_overwrite(&output, value);
      return true;
    }
    return false;
  }

  void dimensions(const bNode &node, const int2 extent)
  {
    results_.add_overwrite(&node.output_socket(0), &scope_.construct<int>(extent.x));
    results_.add_overwrite(&node.output_socket(1), &scope_.construct<int>(extent.y));
    const float3 size = extent.x > 0 && extent.y > 0 ?
                            float3(1.0f / extent.x, 1.0f / extent.y, 0) :
                            float3(0);
    results_.add_overwrite(&node.output_socket(2), &scope_.construct<float3>(size));
  }

  bool evaluate(const bNode &node, const Scene &scene)
  {
    if (node.type_legacy == FN_NODE_INPUT_VECTOR) {
      /* The generic input function writes float2/3/4. Filter Graph vector sockets
       * store XYZ, so normalize dimensions before passing a value to other functions. */
      const auto &input = *static_cast<const NodeInputVector *>(node.storage);
      const float3 xyz(
          input.vector[0], input.vector[1], input.dimensions > 2 ? input.vector[2] : 0.0f);
      set(node.output_socket(0), &scope_.construct<float3>(xyz));
      return true;
    }
    if (node.type_legacy == SH_NODE_RGB) {
      return forward(node.output_socket(0), node.output_socket(0));
    }
    if (node.type_legacy == GEO_NODE_INPUT_SCENE_TIME) {
      const float *scale = static_cast<const float *>(read(node.input_socket(0)));
      if (!scale) {
        return false;
      }
      const float frame = BKE_scene_frame_get(&scene);
      const float range = float(scene.r.efra - scene.r.sfra);
      const float values[] = {frame,
                              frame * scene.r.frs_sec_base / std::max(1, int(scene.r.frs_sec)),
                              range == 0 ? 0 :
                                           std::clamp((frame - scene.r.sfra) / range, 0.0f, 1.0f),
                              std::abs(*scale) > 1e-8f ? frame / *scale : frame};
      for (const int i : node.output_sockets().index_range()) {
        results_.add_overwrite(&node.output_socket(i), &scope_.construct<float>(values[i]));
      }
      return true;
    }
    if (!node.typeinfo->build_multi_function) {
      return false;
    }
    nodes::NodeMultiFunctionBuilder builder(node, node.owner_tree());
    node.typeinfo->build_multi_function(builder);
    const mf::MultiFunction &fn = builder.function();
    const IndexMask mask(1);
    mf::ParamsBuilder params(fn, &mask);
    for (const bNodeSocket *socket : node.input_sockets()) {
      if (!socket->is_available()) {
        continue;
      }
      const void *value = read(*socket);
      if (!value) {
        return false;
      }
      params.add_readonly_single_input(GPointer(socket->typeinfo->base_cpp_type, value));
    }
    for (const bNodeSocket *socket : node.output_sockets()) {
      if (socket->is_available()) {
        const CPPType &type = *socket->typeinfo->base_cpp_type;
        void *value = scope_.allocate_owned(type);
        params.add_uninitialized_single_output(GMutableSpan(type, value, 1));
        results_.add_overwrite(socket, value);
      }
    }
    mf::ContextBuilder context;
    fn.call(mask, params, context);
    return true;
  }

  bool parameter(const bNodeSocket &socket, float4 &result)
  {
    const void *value = read(socket);
    if (!value) {
      return false;
    }
    switch (socket.type) {
      case SOCK_FLOAT:
        result = float4(*static_cast<const float *>(value));
        break;
      case SOCK_INT:
        result = float4(std::bit_cast<float>(*static_cast<const int *>(value)));
        break;
      case SOCK_BOOLEAN:
        result = float4(*static_cast<const bool *>(value) ? 1 : 0);
        break;
      case SOCK_VECTOR:
        result = float4(*static_cast<const float3 *>(value), 0);
        break;
      case SOCK_RGBA: {
        const ColorGeometry4f &color = *static_cast<const ColorGeometry4f *>(value);
        result = float4(color.r, color.g, color.b, color.a);
        break;
      }
      default:
        return false;
    }
    return true;
  }
};

}  // namespace blender::eevee
