/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared code between host and client code-bases.
 */

#pragma once

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

/**
 * Defines the specific rendering pass or shading strategy for a material.
 * This determines which shader variants are generated.
 */
enum eMaterialPipeline {
  /* G-Buffer pass, lighting is calculated in a separate pass. */
  MAT_PIPE_DEFERRED = 0,
  MAT_PIPE_DEFERRED_NPR,
  /* Main shading pass where lighting is calculated per-pixel during geometry submission. */
  MAT_PIPE_FORWARD,

  /**
   * Pre-pass shaders: These are used to populate the Depth buffer and Motion Vectors before
   * the main shading pass.
   */

  /* Standard depth-only pass for the deferred pipeline. */
  MAT_PIPE_PREPASS_DEFERRED,
  MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
  /* Standard depth-only pass for the forward pipeline (opaque only). */
  MAT_PIPE_PREPASS_FORWARD,
  MAT_PIPE_PREPASS_FORWARD_VELOCITY,
  /* Per object prepass to handle the transparency overlap option. */
  MAT_PIPE_PREPASS_OVERLAP,
  /* Depth pre-pass specifically for planar reflection probes. */
  MAT_PIPE_PREPASS_PLANAR,

  /* Pipeline for baking meshes volume occupancy to the froxel grid. */
  MAT_PIPE_VOLUME_OCCUPANCY,
  /* Pipeline for baking volume material properties to the froxel grid. */
  MAT_PIPE_VOLUME_MATERIAL,

  /* Pipeline for shadow map rendering. */
  MAT_PIPE_SHADOW,

  /* Pipeline for surfel capture. */
  MAT_PIPE_CAPTURE,
  MAT_PIPE_FILTER,
  MAT_PIPE_BAKE_COLOR,
  /* Marked mesh edges, using the material's vertex displacement. */
  MAT_PIPE_OUTLINE_FREESTYLE,
  /* Undithered body coverage for the optional outline shell self-occlusion test. */
  MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH,
  MAT_PIPE_HIT_EVAL,
  MAT_PIPE_SHADOW_TINT,
  MAT_PIPE_HARDWARE_SHELL_GEOMETRY,
  /* The zero-depth portion of a World G-buffer output. */
  MAT_PIPE_WORLD_SURFACE_SKY,
  MAT_PIPE_DECAL,
  MAT_PIPE_MESH_DECAL,
  MAT_PIPE_ORTHO_DECAL,
  /* Uses the same replay shader with the Ray Surface closure graph as its root. */
  MAT_PIPE_RAY_SHADOW_TINT,
  MAT_PIPE_PT_SURFACE,
};

/**
 * Defines the geometric primitive type the shader is intended to run on.
 * This affects attribute fetching and attribute interpolation.
 */
enum eMaterialGeometry {
  /* These map directly to object types. */
  MAT_GEOM_MESH = 0,
  MAT_GEOM_POINTCLOUD,
  MAT_GEOM_CURVES,
  /* Mesh with material tessellation. Each triangle is subdivided inside the vertex shader using
   * primitive expansion. The mesh data is read from storage buffers. */
  MAT_GEOM_MESH_TESS,

  /* GSplats are a type of point-clouds . */
  MAT_GEOM_GSPLAT,

  /* In this position to account for `geometry_type_has_surface`. */
  MAT_GEOM_VOLUME,

  /* Special case: The world background / HDRI environment shader. */
  MAT_GEOM_WORLD,
  /* A finite main-camera surface supplied by the World G-buffer output. */
  MAT_GEOM_WORLD_SURFACE,
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
