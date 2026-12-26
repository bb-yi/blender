/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* Shared between TLAS construction and Slang transport queries. */
#define PT_RAY_DIFFUSE (1u << 3u)
#define PT_RAY_GLOSSY (1u << 4u)
#define PT_RAY_TRANSMISSION (1u << 5u)
#define PT_RAY_MATTE_SHADOW (1u << 6u)
#define PT_RAY_RAYCAST (1u << 7u)
#define PT_INST_FLAG_SHADOW_CATCHER (1u << 8u)
#define PT_INST_FLAG_HOLDOUT (1u << 9u)
#define PT_INST_FLAG_SHADOW_SHELL (1u << 10u)
#define PT_SURFACE_COLOR (1u << 0u)
#define PT_SURFACE_EMISSION (1u << 1u)
#define PT_SURFACE_ROUGHNESS (1u << 2u)
#define PT_SURFACE_METALLIC (1u << 3u)
#define PT_SURFACE_TRANSMISSION (1u << 4u)
#define PT_SURFACE_ALPHA (1u << 5u)
#define PT_MAT_FLAG_APPEARANCE_ONLY (1u << 19u)
#define PT_MAT_FLAG_UNLIT (1u << 20u)
#define PT_MAT_FLAG_SHADOW_REPLAY_TINT (1u << 21u)
#define PT_MAT_FLAG_SHADOW_MATERIAL_ALPHA (1u << 22u)
#define PT_MAT_FLAG_SHADOW_RAYCAST_ONLY_ALPHA (1u << 23u)
#define PT_SURFACE_TWO_SIDED (1u << 6u)
#define PT_SURFACE_VIEW_DEPENDENT (1u << 7u)
