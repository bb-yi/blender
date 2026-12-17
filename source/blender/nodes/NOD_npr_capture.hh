/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <string>
#include "BLI_vector.hh"

namespace blender {
struct bNodeTree;

namespace nodes::npr {

enum class ImageFormat : int16_t { Color = 0, Value = 1, Vector2D = 2 };

/** Index zero represents the original visible surface. Each step owns one immutable image. */
struct Plan {
  struct Step {
    std::string name;
    Vector<int> inputs;
    ImageFormat format = ImageFormat::Color;
    float scale = 1.0f;
    /** Nonnegative only for an Image Extend view. Zero keeps the original region. */
    int radius = -1;
    int reference = -1;
    int padding = 0;
  };
  Vector<Step> steps;
  int geometry = -1;
  bool geometry_writes = false;
  std::string error;
};

bool has_capture(const bNodeTree &tree);
Plan compile(const bNodeTree &tree);
/** Select a single stage on a private, already inlined shader tree. Zero selects geometry. */
void lower(bNodeTree &tree, int stage);

}  // namespace nodes::npr
}  // namespace blender
