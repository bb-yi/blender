/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* Shared by host scene preparation and Slang transport queries. */
#define PT_ENV_ALIAS_SUBDIV 4u
#define PT_SKY_GUIDE_TILE 8u
#define PT_SKY_GUIDE_PHASE_SHIFT 20u
/* The nonzero values select one of three disjoint banks. Zero disables guiding. */
#define PT_SKY_GUIDE_PHASE_MASK (3u << PT_SKY_GUIDE_PHASE_SHIFT)
/* Two-bit material field in the NRD normal/roughness texture. */
#define PT_NRD_MATERIAL_STRAND 2
#define PT_DATA_FLAG2_FILTER_SCATTER_SUN (1u << 13u)
#define PT_DATA_FLAG2_SPLIT_LOCAL_DIFFUSE (1u << 14u)
#define PT_RAY_CAMERA (1u << 2u)
#define PT_RAY_DIFFUSE (1u << 3u)
#define PT_RAY_GLOSSY (1u << 4u)
#define PT_RAY_TRANSMISSION (1u << 5u)
#define PT_RAY_MATTE_SHADOW (1u << 6u)
#define PT_RAY_RAYCAST (1u << 7u)
#define PT_INST_FLAG_SHADOW_CATCHER (1u << 8u)
#define PT_INST_FLAG_HOLDOUT (1u << 9u)
#define PT_INST_FLAG_SHADOW_SHELL (1u << 10u)
#define PT_INST_FLAG_CURVES (1u << 11u)
#define PT_INST_FLAG_CURVES_2PLANE (1u << 12u)
#define PT_SURFACE_COLOR (1u << 0u)
#define PT_SURFACE_EMISSION (1u << 1u)
#define PT_SURFACE_ROUGHNESS (1u << 2u)
#define PT_SURFACE_METALLIC (1u << 3u)
#define PT_SURFACE_TRANSMISSION (1u << 4u)
#define PT_SURFACE_ALPHA (1u << 5u)
#define PT_MAT_FLAG_UNLIT (1u << 20u)
#define PT_MAT_FLAG_APPEARANCE_ONLY (1u << 21u)
#define PT_MAT_FLAG_FORWARD (1u << 22u)
#define PT_MAT_FLAG_SHADOW_RAYCAST_ONLY_ALPHA (1u << 23u)
#define PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP (1u << 24u)
#define PT_MAT_FLAG_SHADOW_BACKFACE_SKIP (1u << 25u)
#define PT_MAT_FLAG_SHADOW_FRONTFACE_SKIP (1u << 26u)
#define PT_MAT_FLAG_TRANSPARENT_DIFFUSE (1u << 27u)
#define PT_MAT_FLAG_TRANSPARENT_GLOSSY (1u << 28u)
#define PT_MAT_FLAG_TRANSPARENT_TRANSMISSION (1u << 29u)
#define PT_SURFACE_TWO_SIDED (1u << 6u)
#define PT_SURFACE_VIEW_DEPENDENT (1u << 7u)
#define PT_SURFACE_PER_OBJECT (1u << 8u)

#ifndef __cplusplus
/* BLAS primitive IDs identify triangles. The curve buffer stores one record per segment. */
uint pt_curve_segment_index(uint mask, uint triangle_id)
{
  return triangle_id >> ((mask & PT_INST_FLAG_CURVES_2PLANE) != 0u ? 2u : 1u);
}

/* Advance to the next representable distance without skipping nearby layers. */
float shadow_ray_after_hit(float dist)
{
  return asfloat(max(asuint(abs(dist)) + 1u, 0x00800000u));
}
#endif
