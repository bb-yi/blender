/* SPDX-FileCopyrightText: 2019-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"

[[node]]
void camera([[resource_table]] KernelGlobals &kg,
            const ShadingData &sd,
            float3 &outview,
            float &outdepth,
            float &outdist,
            float3 &view_direction,
            float2 &screen_uv,
            float3 &camera_position,
            bool &is_orthographic,
            float4x4 &camera_matrix,
            float4x4 &projection_matrix,
            float4x4 &view_projection,
            float4x4 &inverse_camera_matrix,
            float4x4 &inverse_projection_matrix,
            float4x4 &inverse_view_projection)
{
  const ViewMatrices view = kg.camera_matrices_get(sd);
  float3 vP = (view.viewmat * float4(sd.P, 1.0f)).xyz;
  vP.z = -vP.z;
  outdepth = abs(vP.z);
  outdist = length(vP);
  outview = normalize(vP);

  const Coordinates coords = coordinate_impl(kg, sd, sd.P, sd.N);
  view_direction = -coords.incoming;
  screen_uv = coords.screen.xy;
  camera_position = view.viewinv[3].xyz;
  is_orthographic = view.winmat[3][3] != 0.0f;
  camera_matrix = view.viewmat;
  projection_matrix = view.winmat;
  view_projection = view.winmat * view.viewmat;
  inverse_camera_matrix = view.viewinv;
  inverse_projection_matrix = view.wininv;
  inverse_view_projection = view.viewinv * view.wininv;
}

[[node]]
void node_model_view_matrices(float4x4 model,
                              [[resource_table]] KernelGlobals &kg,
                              const ShadingData &sd,
                              float4x4 &model_view,
                              float4x4 &model_view_projection)
{
  const ViewMatrices view = kg.camera_matrices_get(sd);
  model_view = view.viewmat * model;
  model_view_projection = view.winmat * model_view;
}
