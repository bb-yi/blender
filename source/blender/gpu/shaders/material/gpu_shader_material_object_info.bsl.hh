/* SPDX-FileCopyrightText: 2019-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"

[[node]]
void node_object_matrices([[resource_table]] KernelGlobals &kg,
                          ShadingData &sd,
                          float4x4 &object_to_world,
                          float4x4 &world_to_object)
{
  const ObjectMatrices object = kg.object_matrices_get(sd);
  object_to_world = object.model;
  world_to_object = object.model_inverse;
}

[[node]]
void node_object_info(float mat_index,
                      [[resource_table]] KernelGlobals &kg,
                      ShadingData &sd,
                      float3 &location,
                      float4 &color,
                      float &alpha,
                      float &object_index,
                      float &material_index,
                      float &random)
{
  location = kg.object_matrices_get(sd).model[3].xyz;
  ObjectInfos info = kg.object_infos_get(sd);
  color = info.ob_color;
  alpha = info.ob_color.a;
  object_index = info.index;
  /* TODO(fclem): Put that inside the Material UBO. */
  material_index = mat_index;
  random = info.random;
}
