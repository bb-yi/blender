/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "infos/eevee_geom_infos.hh"

#include "eevee_geom_decal.bsl.hh"
#include "eevee_geom_types_lib.bsl.hh"
#include "eevee_mesh_fetch_lib.glsl"
#include "eevee_uniform.bsl.hh"

namespace eevee {

struct OrthoDecalMesh {
  [[legacy_info]] ShaderCreateInfo eevee_geom_mesh_fetch_data;
};

[[vertex]] void geom_ortho_decal([[resource_table]] const OrthoDecalMesh & /*mesh*/,
                                 [[resource_table]] const OrthoDecalProjection &projection,
                                 [[resource_table]] const Uniform &uni,
                                 [[resource_table]] const MeshDecalInstances &instances,
                                 [[resource_table]] const draw::View &views,
                                 [[resource_table]] const draw::Model &models,
                                 [[resource_table]] const draw::Resource &resources,
                                 [[instance_index]] const int inst_index,
                                 [[vertex_id]] const int vertex_id,
                                 [[out]] OrthoDecalInterp &interp,
                                 [[position]] float4 &out_position)
{
  draw::ID id = resources.get(instances.decal_first_resource + inst_index);
  interp.resource_id_raw = id.raw_id;
  interp.indices = mesh_triangle_indices(uint(vertex_id / 6));
  interp.p0 = mesh_position_load(interp.indices.x);
  interp.p1 = mesh_position_load(interp.indices.y);
  interp.p2 = mesh_position_load(interp.indices.z);

  /* Only this conservative raster bound depends on the camera. Both ends are measured
   * from each original corner, including for a non-planar strip. */
  const ObjectMatrices object = models.get(id.resource_id<1>());
  const ViewMatrices view = views.get(0);
  float3 axis = projection.direction();
  DecalBounds bounds{float2(1e20f), float2(-1e20f), 0};
  for (int i = 0; i < 3; i++) [[unroll]] {
    float3 p = i == 0 ? interp.p0 : (i == 1 ? interp.p1 : interp.p2);
    float3 front = object.point_object_to_world(p + axis * projection.decal_limits.x);
    float3 back = object.point_object_to_world(p - axis * projection.decal_limits.y);
    bounds.add(view.point_world_to_homogenous(front));
    bounds.add(view.point_world_to_homogenous(back));
  }
  /* At a cap, rasterization can round a shared edge to the opposite side of the
   * reconstructed receiver. Give both candidates half a pixel of guard space in NDC.
   * The fragment's half-open edge test still selects exactly one triangle. */
  float2 half_pixel = 1.0f / float2(uni.uniform_buf.film.render_extent);
  bounds.lo -= half_pixel;
  bounds.hi += half_pixel;
  bounds.finish(6);
  out_position = bounds.vertex(vertex_id);
}

}  // namespace eevee
