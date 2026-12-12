/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DNA_node_types.h"
#include "GPU_material.hh"
#include "RNA_types.hh"

namespace blender::nodes::shader_numeric {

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
