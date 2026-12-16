/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BLI_vector.hh"

namespace blender {
struct bNode;
struct bNodeSocket;
struct bNodeTree;

namespace nodes::npr_graph {

/** Storage of the image array produced by an NPR Output node (bNode.custom1). */
enum class ImageFormat : int16_t { Color = 0, Value = 1, Vector2D = 2 };
ImageFormat image_format(const bNodeTree &tree);

/** Reachable images in dependency order. Index zero is the original visible surface. */
struct Dependencies {
  struct Image {
    int producer = -1;
    int output = 0;
  };
  struct Step {
    const bNode *node = nullptr;
    Vector<Image> inputs;
    Vector<const bNodeSocket *> sockets;
    uint32_t outputs = 0;
    int radius = 0;
  };
  Vector<Step> steps;
  Image result;
  int geometry = -1;
  bool valid = true;

  explicit Dependencies(bNodeTree &graph);
};

}  // namespace nodes::npr_graph
}  // namespace blender
