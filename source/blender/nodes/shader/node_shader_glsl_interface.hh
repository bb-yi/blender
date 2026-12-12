/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BLI_ustring.hh"
#include "BLI_vector.hh"
#include "DNA_node_types.h"

namespace blender::nodes {

struct GLSLVectorPort {
  eNodeSocketInOut direction;
  UString identifier;
  UString w_identifier;
};

bool glsl_interface_layout(bNode &node,
                           int target_mode,
                           Vector<GLSLVectorPort> &ports,
                           std::string &error);

}  // namespace blender::nodes
