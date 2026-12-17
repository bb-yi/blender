/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <string>
#include "BLI_vector.hh"

namespace blender {
struct bNodeTree;

namespace nodes::npr {

enum class ImageFormat : int16_t { Color = 0, Value = 1, Vector2D = 2, Vector3D = 3 };

/** Index zero represents the original visible surface. Each step owns one immutable image. */
struct Plan {
  struct Step {
    /* Deterministic identifiers assigned by the inliner, scoped to this plan. */
    int node_id = 0;
    std::string name;
    Vector<int> region_queries;
    Vector<int> inputs;
    ImageFormat format = ImageFormat::Color;
    float scale = 1.0f;
    /** Nonnegative only for an Image Extend view. Zero keeps the original region. */
    int radius = -1;
    int padding = 0;
  };
  Vector<Step> steps;
  int output_id = 0;
  int geometry = -1;
  bool geometry_writes = false;
  std::string error;
};

Plan compile(const bNodeTree &tree);
/** Select a single stage on a private, already inlined shader tree. Zero selects geometry. */
void lower(bNodeTree &tree, const Plan &plan, int stage);

}  // namespace nodes::npr
}  // namespace blender
