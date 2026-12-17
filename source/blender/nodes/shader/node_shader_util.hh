/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup nodes
 */

#pragma once

#include <cfloat>
#include <optional>

#include "BLI_listbase.hh"        // IWYU pragma: export
#include "BLI_math_constants.hh"  // IWYU pragma: export

#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"  // IWYU pragma: export

#include "DNA_node_types.h"

#include "GPU_material.hh"

#include "NOD_socket_declarations.hh"  // IWYU pragma: export

#include "node_shader_register.hh"  // IWYU pragma: export

#ifdef WITH_MATERIALX
#  include "materialx/node_parser.h"  // IWYU pragma: export
#else
#  define NODE_SHADER_MATERIALX_BEGIN bke::NodeMaterialXFunction node_shader_materialx = nullptr;
#  define NODE_SHADER_MATERIALX_END
#endif

struct PointerRNA;

namespace blender {

struct bContext;
struct bNodeExecContext;
struct bNodeStack;
struct bNodeTreeExec;
struct GPUNodeLink;
struct GPUNodeStack;
struct GPUMaterial;

namespace nodes {
struct NodeExtraInfoParams;
}
void node_shader_experimental_info(nodes::NodeExtraInfoParams &params);

namespace ui {
struct Layout;
}

/** Bind the original image resource, including 3D LUT and cube interpretation. */
bool node_shader_image_to_closure_bind(GPUMaterial *mat,
                                       const bNode &source,
                                       GPUNodeStack &stack,
                                       std::string &r_error);

bool sh_node_poll_default(const bke::bNodeType *ntype,
                          const bNodeTree *ntree,
                          const char **r_disabled_hint);
void sh_node_type_base(bke::bNodeType *ntype,
                       UString idname,
                       std::optional<int16_t> legacy_type = std::nullopt);
void sh_geo_node_type_base(bke::bNodeType *ntype,
                           UString idname,
                           std::optional<int16_t> legacy_type = std::nullopt);
void common_node_type_base(bke::bNodeType *ntype,
                           UString idname,
                           std::optional<int16_t> legacy_type = std::nullopt);
bool line_style_shader_nodes_poll(const bContext *C);
bool world_shader_nodes_poll(const bContext *C);
bool object_shader_nodes_poll(const bContext *C);
bool object_cycles_shader_nodes_poll(const bContext *C);
bool eevee_shader_nodes_poll(const bContext *C);
bool object_eevee_shader_nodes_poll(const bContext *C);
bool light_eevee_shader_nodes_poll(const bContext *C);
bool object_or_npr_eevee_shader_nodes_poll(const bContext *C);
bool object_filter_or_npr_eevee_shader_nodes_poll(const bContext *C);
bool filter_eevee_shader_nodes_poll(const bContext *C);
bool npr_shader_nodes_poll(const bContext *C);
bool filter_or_npr_eevee_shader_nodes_poll(const bContext *C);
void draw_aov_name_search(ui::Layout &layout, bContext *C, PointerRNA *ptr);
void node_shader_declare_hybrid_volume_inputs(nodes::NodeDeclarationBuilder &builder);
void node_shader_tag_volume_phase(GPUMaterial *mat, const bNode &node, GPUNodeStack *inputs);

/* ********* exec data struct, remains internal *********** */

struct XYZ_to_RGB /* Transposed #imbuf_xyz_to_rgb, passed as 3x vec3. */
{
  float r[3], g[3], b[3];
};

void node_gpu_stack_from_data(GPUNodeStack *gs, bNodeSocket *socket, bNodeStack *ns);
void node_data_from_gpu_stack(bNodeStack *ns, GPUNodeStack *gs);
void node_shader_gpu_bump_tex_coord(GPUMaterial *mat, bNode *node, GPUNodeLink **link);
void node_shader_gpu_default_tex_coord(GPUMaterial *mat, bNode *node, GPUNodeLink **link);
void *node_shader_gpu_image_user_storage(GPUMaterial *mat, const bNode &node);
void node_shader_gpu_tex_mapping(GPUMaterial *mat,
                                 bNode *node,
                                 GPUNodeStack *in,
                                 GPUNodeStack *out);
const bNodeSocket *node_shader_portal_out_source_socket(const bNode &portal_out);
void node_shader_gpu_stack_from_portal_out(const bNode &portal_out,
                                           bNodeStack *stack,
                                           GPUNodeStack *out);

bNodeTreeExec *ntreeShaderBeginExecTree_internal(bNodeExecContext *context,
                                                 bNodeTree *ntree,
                                                 bNodeInstanceKey parent_key);
void ntreeShaderEndExecTree_internal(bNodeTreeExec *exec);

/* If depth_level is not null, only nodes where `node->runtime->tmp_flag == depth_level` will be
 * executed. This allows finer control over node execution order without modifying the tree
 * topology. */
void ntreeExecGPUNodes(bNodeTreeExec *exec,
                       GPUMaterial *mat,
                       bNode *output_node,
                       const int *depth_level = nullptr);

void get_XYZ_to_RGB_for_gpu(XYZ_to_RGB *data);

/* Link search callback that ignores the "Weight" socket in shader nodes.
 * These sockets are never available and must be ignored to avoid invalid link operations. */
void search_link_ops_for_shader_bsdf_node(nodes::GatherLinkSearchOpParams &params);

/* Link search callback that ignores the "LightIndex", "ShaderZoneIO", and "Weight" socket in
 * shader nodes. These sockets are never available and must be ignored to avoid invalid link
 * operations. */
void search_link_ops_for_shader_material_lighting_node(nodes::GatherLinkSearchOpParams &params);

}  // namespace blender
