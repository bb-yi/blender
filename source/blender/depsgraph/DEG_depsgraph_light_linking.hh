/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup depsgraph
 */

#pragma once

#include <cstdint>

#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"

namespace blender {

struct Depsgraph;
struct Object;
namespace deg::light_linking {

/* Set runtime light linking data on evaluated object. */
void eval_runtime_data(const Depsgraph *depsgraph, Object &object_eval);

}  // namespace deg::light_linking

namespace deg::decal_linking {

/** Zero is reserved for unlisted receivers. Single receivers need no table row. */
struct Rule {
  uint32_t single_receiver = 0;
  bool exclude = false;
  bool mixed = false;
  int64_t row = -1;
};

struct Table {
  uint64_t revision = 0;
  int64_t rows = 0;
  int64_t stride = 0;
};

Rule rule(const ::blender::Depsgraph *graph, const Object &decal);
/** Primary receiver and optional prototype, resolved per decal in the shader. */
uint2 receiver_ids(const ::blender::Depsgraph *graph, const Object &object, const Object *instancer);
Table table(const ::blender::Depsgraph *graph);
void fill_table(const ::blender::Depsgraph *graph, MutableSpan<uint32_t> words);

}  // namespace deg::decal_linking

}  // namespace blender
