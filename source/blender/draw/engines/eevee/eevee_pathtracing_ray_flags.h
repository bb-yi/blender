/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* Shared between TLAS construction and Slang transport queries. */
#define PT_RAY_DIFFUSE (1u << 3u)
#define PT_RAY_GLOSSY (1u << 4u)
#define PT_RAY_TRANSMISSION (1u << 5u)
#define PT_MAT_FLAG_APPEARANCE_ONLY (1u << 19u)
#define PT_SURFACE_TWO_SIDED (1u << 6u)
#define PT_SURFACE_VIEW_DEPENDENT (1u << 7u)
