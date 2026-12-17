/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

namespace blender {

enum eDecalMode : int {
  DECAL_PROJECT = 0,
  DECAL_MESH = 1,
};

enum eDecalSpace : char {
  DECAL_SPACE_OBJECT = 0,
  DECAL_SPACE_WORLD = 1,
};

enum eDecalMeshProjection : char {
  DECAL_MESH_SCREEN = 0,
  DECAL_MESH_ORTHOGRAPHIC = 1,
};

enum eDecalChannel : int {
  DECAL_COLOR = 1 << 0,
  DECAL_ROUGHNESS = 1 << 1,
  DECAL_REFLECTION = 1 << 2,
  DECAL_NORMAL = 1 << 3,
  DECAL_EMISSION = 1 << 4,
  DECAL_ALL = (1 << 5) - 1,
};

struct DecalSettings {
  int channels = DECAL_ALL;
  float diffuse = 1.0f;
  float roughness = 1.0f;
  float reflection = 1.0f;
  float normal = 1.0f;
  float emission = 1.0f;
  char use_channels = false;
  char combine_normal = false;
  char add_emission = false;
  char _pad[5] = {};
};

}  // namespace blender
