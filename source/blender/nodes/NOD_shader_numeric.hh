/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BKE_node_runtime.hh"
#include "GPU_material.hh"
#include "RNA_types.hh"

namespace blender::nodes::shader_numeric {

/* Serialized NodeShaderNumeric input and target types. */
enum Type : int {
  Float = 0,
  Vec2,
  Vec3,
  Vec4,
  Int,
  IVec2,
  IVec3,
  IVec4,
  UInt,
  UVec2,
  UVec3,
  UVec4,
  Bool,
  BVec2,
  BVec3,
  BVec4,
  Color,
};

enum Mode : int { Numeric = 0, Bitcast = 1 };

inline Type scalar(const int type)
{
  return type == Color ? Float : Type(type - type % 4);
}

inline int width(const int type)
{
  return type == Color ? 4 : type % 4 + 1;
}

inline Type vector_type(const int type, const int size)
{
  BLI_assert(size >= 1 && size <= 4);
  return Type(scalar(type) + size - 1);
}

inline bool is_operation(const bNode &node)
{
  return node.is_type("ShaderNodeSwizzle"_ustr) || node.is_type("ShaderNodeAppend"_ustr) ||
         node.is_type("ShaderNodeCast"_ustr);
}

inline int component_index(const char c)
{
  switch (c) {
    case 'x':
    case 'r':
      return 0;
    case 'y':
    case 'g':
      return 1;
    case 'z':
    case 'b':
      return 2;
    case 'w':
    case 'a':
      return 3;
    default:
      return -1;
  }
}

std::optional<Type> socket_type(const bke::bNodeSocketType &socket);
uint32_t cast_lane(const NodeShaderNumeric &data, uint32_t bits);
void update_types(bNodeTree &tree);
const char *validation_error(const bNode &node);
Type result_type(const bNode &node);
uint4 evaluate(const bNode &node, const uint4 &a, const uint4 &b);

/** Boolean vectors use signed 0/1 lanes. Their logical type stays on the socket. */
inline GPUType gpu_type(const eNodeSocketDatatype type,
                        const PropertySubType subtype,
                        const int dimensions)
{
  switch (type) {
    case SOCK_FLOAT:
      return GPU_FLOAT;
    case SOCK_BOOLEAN:
      return GPU_BOOL;
    case SOCK_INT:
      return subtype == PROP_UNSIGNED ? GPU_UINT : GPU_INT;
    case SOCK_INT_VECTOR:
      return subtype == PROP_UNSIGNED ? gpu_uint_type_from_element_count(dimensions) :
                                        gpu_int_type_from_element_count(dimensions);
    case SOCK_VECTOR:
      return gpu_float_type_from_element_count(dimensions);
    case SOCK_RGBA:
      return GPU_VEC4;
    case SOCK_MATRIX:
      return GPU_MAT4;
    default:
      return GPU_NONE;
  }
}

inline const char *glsl_name(const GPUType type)
{
  switch (type) {
    case GPU_BOOL: return "bool";
    case GPU_FLOAT: return "float";
    case GPU_VEC2: return "vec2";
    case GPU_VEC3: return "vec3";
    case GPU_VEC4: return "vec4";
    case GPU_INT: return "int";
    case GPU_INT2: return "ivec2";
    case GPU_INT3: return "ivec3";
    case GPU_INT4: return "ivec4";
    case GPU_UINT: return "uint";
    case GPU_UINT2: return "uvec2";
    case GPU_UINT3: return "uvec3";
    case GPU_UINT4: return "uvec4";
    case GPU_MAT4: return "mat4";
    default:
      BLI_assert_unreachable();
      return nullptr;
  }
}

}  // namespace blender::nodes::shader_numeric
