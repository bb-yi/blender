/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#pragma once

#include "eevee_filter_material.hh"
#include "eevee_renderbuffers_shared.hh"

namespace blender::eevee {

bool filter_material_is_valid(blender::Material *material);
blender::Material *filter_graph_node_material(const bNode &node);
int filter_material_output_count(const blender::Material *material);
int filter_material_output_index_from_socket(const blender::Material *material,
                                             const bNodeSocket &socket);
int filter_graph_aov_index_get(const RenderBuffersInfoData &render_pass,
                               const StringRef name,
                               const bool is_value);
bool filter_mask_object_supported(const Object *object);
Vector<Object *> filter_mask_collection_objects(Collection *collection);
bool filter_graph_stage_dependency_order_get(const bNodeTree &filter_graph,
                                             const SceneEEVEEFilterExecutionStage stage,
                                             Vector<const bNode *> &r_order);

}  // namespace blender::eevee
