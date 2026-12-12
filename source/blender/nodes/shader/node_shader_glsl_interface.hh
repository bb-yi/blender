/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BLI_ustring.hh"
#include "BLI_vector.hh"
#include "DNA_node_types.h"
#include "NOD_geometry_nodes_closure_signature.hh"

namespace blender::nodes {

struct GLSLVectorPort {
  eNodeSocketInOut direction;
  UString identifier;
  UString w_identifier;
  bNode *owner;
  /* Closure item identifiers are allocated during synchronization. */
  int target_index = -1;
};

struct GLSLClosureLayout {
  bNode *entry;
  bNode *exit;
  ClosureSignature signature;
};

bool glsl_interface_layout(bNodeTree &tree,
                           bNode &node,
                           int target_mode,
                           Vector<GLSLVectorPort> &ports,
                           Vector<GLSLClosureLayout> &zones,
                           std::string &error);

}  // namespace blender::nodes
