/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup nodes
 */

#include <algorithm>
#include <optional>

#include "BLI_listbase.hh"

#include "DNA_node_types.h"
#include "DNA_scene_types.h"
#include "DNA_space_types.h"

#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_string.hh"

#include "BKE_context.hh"
#include "BKE_node_runtime.hh"

#include "CLG_log.h"

#include "IMB_colormanagement.hh"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "node_shader_util.hh"

#include "NOD_node_extra_info.hh"
#include "NOD_shader_light_nodes.hh"
#include "NOD_socket_search_link.hh"

#include "RE_engine.h"

#include "node_exec.hh"

namespace blender {

void node_shader_experimental_info(nodes::NodeExtraInfoParams &params)
{
  nodes::NodeExtraInfoRow row;
  row.text = RPT_("Experimental");
  row.tooltip = TIP_("This node is experimental and may change in future versions");
  row.icon = ICON_EXPERIMENTAL;
  params.rows.append(std::move(row));
}

static bool line_field_node(const bke::bNodeType *type, const bNodeTree *tree)
{
  return tree->type == NTREE_NPR_LINE &&
         ELEM(type->type_legacy, SH_NODE_VALUE, SH_NODE_RGB, SH_NODE_MATH,
              SH_NODE_VECTOR_MATH, SH_NODE_MAP_RANGE, SH_NODE_VALTORGB,
              SH_NODE_MIX, SH_NODE_COMBXYZ, SH_NODE_SEPXYZ, SH_NODE_TEX_IMAGE,
              SH_NODE_CURVE_FLOAT, SH_NODE_TEX_WHITE_NOISE);
}

static bool filter_graph_node(const bke::bNodeType *type, const bNodeTree *tree)
{
  if (tree->type != NTREE_EEVEE_FILTER_GRAPH) {
    return false;
  }
  switch (type->type_legacy) {
    case SH_NODE_VALUE:
    case SH_NODE_RGB:
    case SH_NODE_MATH:
    case SH_NODE_VECTOR_MATH:
    case SH_NODE_COMBXYZ:
    case SH_NODE_SEPXYZ:
    case SH_NODE_MAP_RANGE:
    case FN_NODE_INPUT_INT:
    case FN_NODE_INPUT_BOOL:
    case FN_NODE_INPUT_VECTOR:
    case FN_NODE_INTEGER_MATH:
    case FN_NODE_BOOLEAN_MATH:
    case GEO_NODE_INPUT_SCENE_TIME:
    case GEO_NODE_SWITCH:
    case SH_NODE_FILTER_OBJECT_MASK:
    case GEO_NODE_REPEAT_INPUT:
    case GEO_NODE_REPEAT_OUTPUT:
      return true;
    default:
      return false;
  }
}

bool sh_node_poll_default(const bke::bNodeType *ntype,
                          const bNodeTree *ntree,
                          const char **r_disabled_hint)
{
  if (line_field_node(ntype, ntree) || filter_graph_node(ntype, ntree)) {
    return true;
  }
  if (!STREQ(ntree->idname, "ShaderNodeTree")) {
    *r_disabled_hint = RPT_("Not a shader node tree");
    return false;
  }
  return true;
}

static bool sh_geo_poll_default(const bke::bNodeType *ntype,
                                const bNodeTree *ntree,
                                const char **r_disabled_hint)
{
  if (line_field_node(ntype, ntree) || filter_graph_node(ntype, ntree)) {
    return true;
  }
  if (!STR_ELEM(ntree->idname, "ShaderNodeTree", "GeometryNodeTree")) {
    *r_disabled_hint = RPT_("Not a shader or geometry node tree");
    return false;
  }
  return true;
}

static bool common_poll_default(const bke::bNodeType *ntype,
                                const bNodeTree *ntree,
                                const char **r_disabled_hint)
{
  if (line_field_node(ntype, ntree) || filter_graph_node(ntype, ntree)) {
    return true;
  }
  if (!STR_ELEM(ntree->idname, "ShaderNodeTree", "GeometryNodeTree", "CompositorNodeTree")) {
    *r_disabled_hint = RPT_("Not a shader, geometry, or compositor node tree");
    return false;
  }
  return true;
}

void sh_node_type_base(bke::bNodeType *ntype,
                       UString idname,
                       const std::optional<int16_t> legacy_type)
{
  bke::node_type_base(*ntype, idname, legacy_type);

  ntype->poll = sh_node_poll_default;
  ntype->insert_link = node_insert_link_default;
  ntype->gather_link_search_ops = nodes::search_link_ops_for_basic_node;
}

void sh_geo_node_type_base(bke::bNodeType *ntype,
                           UString idname,
                           const std::optional<int16_t> legacy_type)
{
  bke::node_type_base(*ntype, idname, legacy_type);

  ntype->poll = sh_geo_poll_default;
  ntype->insert_link = node_insert_link_default;
  ntype->gather_link_search_ops = nodes::search_link_ops_for_basic_node;
}

void common_node_type_base(bke::bNodeType *ntype,
                           UString idname,
                           const std::optional<int16_t> legacy_type)
{
  sh_node_type_base(ntype, idname, legacy_type);
  ntype->poll = common_poll_default;
  ntype->gather_link_search_ops = nodes::search_link_ops_for_basic_node;
}

bool line_style_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  return snode->shaderfrom == SNODE_SHADER_LINESTYLE;
}

bool world_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  return snode->shaderfrom == SNODE_SHADER_WORLD;
}

bool object_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  return snode->shaderfrom == SNODE_SHADER_OBJECT;
}

bool object_cycles_shader_nodes_poll(const bContext *C)
{
  if (!object_shader_nodes_poll(C)) {
    return false;
  }
  const RenderEngineType *engine_type = CTX_data_engine_type(C);
  return STREQ(engine_type->idname, "CYCLES");
}

bool eevee_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  if (!ELEM(
          snode->shaderfrom, SNODE_SHADER_OBJECT, SNODE_SHADER_WORLD, SNODE_SHADER_FILTER, SNODE_SHADER_NPR))
  {
    return false;
  }
  const RenderEngineType *engine_type = CTX_data_engine_type(C);
  return STREQ(engine_type->idname, "BLENDER_EEVEE");
}

bool object_eevee_shader_nodes_poll(const bContext *C)
{
  if (!object_shader_nodes_poll(C)) {
    return false;
  }
  const RenderEngineType *engine_type = CTX_data_engine_type(C);
  return STREQ(engine_type->idname, "BLENDER_EEVEE");
}

bool light_eevee_shader_nodes_poll(const bContext *C)
{
  return nodes::light_eevee_shader_nodes_poll(C);
}

bool object_or_npr_eevee_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  if (!ELEM(snode->shaderfrom, SNODE_SHADER_OBJECT, SNODE_SHADER_NPR)) {
    return false;
  }
  const RenderEngineType *engine_type = CTX_data_engine_type(C);
  return STREQ(engine_type->idname, "BLENDER_EEVEE");
}

bool object_filter_or_npr_eevee_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  if (!ELEM(snode->shaderfrom, SNODE_SHADER_OBJECT, SNODE_SHADER_FILTER, SNODE_SHADER_NPR)) {
    return false;
  }
  const RenderEngineType *engine_type = CTX_data_engine_type(C);
  return STREQ(engine_type->idname, "BLENDER_EEVEE");
}

bool filter_eevee_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  if (snode->shaderfrom != SNODE_SHADER_FILTER) {
    return false;
  }
  const RenderEngineType *engine_type = CTX_data_engine_type(C);
  return STREQ(engine_type->idname, "BLENDER_EEVEE");
}

bool npr_shader_nodes_poll(const bContext *C)
{
  const SpaceNode *snode = CTX_wm_space_node(C);
  return snode->shaderfrom == SNODE_SHADER_NPR;
}

bool filter_or_npr_eevee_shader_nodes_poll(const bContext *C)
{
  return filter_eevee_shader_nodes_poll(C) || npr_shader_nodes_poll(C);
}

static BIFIconID aov_icon(const ViewLayer &view_layer, PointerRNA &ptr)
{
  const std::string aov_name = RNA_string_get(&ptr, "aov_name");
  if (aov_name.empty()) {
    return ICON_RECORD_OFF;
  }

  const ViewLayerAOV *aov = static_cast<const ViewLayerAOV *>(
      BLI_findstring(&view_layer.aovs, aov_name.c_str(), offsetof(ViewLayerAOV, name)));
  if (aov == nullptr) {
    return ICON_RECORD_OFF;
  }

  switch (aov->type) {
    case AOV_TYPE_COLOR:
      return ICON_NODE_SOCKET_RGBA;
    case AOV_TYPE_VALUE:
      return ICON_NODE_SOCKET_FLOAT;
  }
  return ICON_RECORD_OFF;
}

void draw_aov_name_search(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  Scene *scene = CTX_data_scene(C);
  if (scene == nullptr) {
    layout.prop(ptr, "aov_name", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
    return;
  }

  ViewLayer *view_layer = CTX_data_view_layer(C);
  if (view_layer == nullptr) {
    layout.prop(ptr, "aov_name", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
    return;
  }

  PointerRNA view_layer_rna_ptr = RNA_pointer_create_id_subdata(
      scene->id, RNA_ViewLayer, view_layer);
  layout.prop_search(ptr, "aov_name", &view_layer_rna_ptr, "aovs", "", aov_icon(*view_layer, *ptr));
}

/* ****** */

const bNodeSocket *node_shader_portal_out_source_socket(const bNode &portal_out)
{
  if (portal_out.type_legacy != SH_NODE_PORTAL_OUT) {
    return nullptr;
  }
  const bNodeTree *tree = portal_out.runtime->owner_tree;
  if (tree == nullptr) {
    return nullptr;
  }
  tree->ensure_topology_cache();
  return bke::node_tree_runtime::find_shader_portal_source_socket(*tree, portal_out);
}

static void nodestack_get_vec(float *in, short type_in, const bNodeStack *ns)
{
  const float scalar = ns->sockettype == SOCK_INT ? float(ns->integer) : ns->vec[0];
  const float *from = ns->vec;

  switch (type_in) {
    case SOCK_FLOAT:
    case SOCK_INT: {
      switch (ns->sockettype) {
        case SOCK_FLOAT:
        case SOCK_INT:
        case SOCK_BOOLEAN:
          *in = scalar;
          break;
        case SOCK_RGBA:
          *in = IMB_colormanagement_get_luminance(from);
          break;
        case SOCK_VECTOR:
          *in = (from[0] + from[1] + from[2]) / 3.0f;
          break;
        case SOCK_ROTATION:
          *in = (from[0] + from[1] + from[2] + from[3]) / 4.0f;
          break;
        case SOCK_SHADER:
        case SOCK_STRING:
        case SOCK_MENU:
        case SOCK_BUNDLE:
        case SOCK_IMAGE:
        case SOCK_CLOSURE:
          break;
        default:
          BLI_assert_unreachable();
          break;
      }
      break;
    }
    case SOCK_BOOLEAN: {
      switch (ns->sockettype) {
        case SOCK_FLOAT:
        case SOCK_INT:
        case SOCK_BOOLEAN:
          *in = scalar;
          break;
        case SOCK_RGBA:
          *in = IMB_colormanagement_get_luminance(from);
          break;
        case SOCK_VECTOR:
          *in = !is_zero_v3(from);
          break;
        case SOCK_ROTATION:
          *in = !is_zero_v4(from);
          break;
        case SOCK_SHADER:
        case SOCK_STRING:
        case SOCK_MENU:
        case SOCK_BUNDLE:
        case SOCK_IMAGE:
        case SOCK_CLOSURE:
          break;
        default:
          BLI_assert_unreachable();
          break;
      }
      break;
    }
    case SOCK_VECTOR: {
      switch (ns->sockettype) {
        case SOCK_FLOAT:
        case SOCK_INT:
        case SOCK_BOOLEAN:
          copy_v4_fl(in, scalar);
          break;
        case SOCK_VECTOR:
        case SOCK_RGBA:
        case SOCK_ROTATION:
          copy_v4_v4(in, from);
          break;
        case SOCK_SHADER:
        case SOCK_STRING:
        case SOCK_MENU:
        case SOCK_BUNDLE:
        case SOCK_IMAGE:
        case SOCK_CLOSURE:
          break;
        default:
          BLI_assert_unreachable();
          break;
      }
      break;
    }
    case SOCK_RGBA: {
      switch (ns->sockettype) {
        case SOCK_FLOAT:
        case SOCK_INT:
        case SOCK_BOOLEAN:
          copy_v3_fl(in, scalar);
          in[3] = 1.0f;
          break;
        case SOCK_VECTOR:
          copy_v3_v3(in, from);
          in[3] = 1.0f;
          break;
        case SOCK_RGBA:
        case SOCK_ROTATION:
          copy_v4_v4(in, from);
          break;
        case SOCK_SHADER:
        case SOCK_STRING:
        case SOCK_MENU:
        case SOCK_BUNDLE:
        case SOCK_IMAGE:
        case SOCK_CLOSURE:
          break;
        default:
          BLI_assert_unreachable();
          break;
      }
      break;
    }
    case SOCK_ROTATION: {
      switch (ns->sockettype) {
        case SOCK_FLOAT:
        case SOCK_INT:
        case SOCK_BOOLEAN: {
          const float eul[3] = {scalar, scalar, scalar};
          eul_to_quat(in, eul);
          break;
        }
        case SOCK_VECTOR:
          eul_to_quat(in, from);
          break;
        case SOCK_RGBA:
        case SOCK_ROTATION:
          copy_v4_v4(in, from);
          break;
        case SOCK_SHADER:
        case SOCK_STRING:
        case SOCK_MENU:
        case SOCK_BUNDLE:
        case SOCK_IMAGE:
        case SOCK_CLOSURE:
          break;
        default:
          BLI_assert_unreachable();
          break;
      }
      break;
    }
    case SOCK_SHADER:
    case SOCK_STRING:
    case SOCK_MENU:
    case SOCK_BUNDLE:
    case SOCK_IMAGE:
    case SOCK_CLOSURE:
      break;
    default:
      BLI_assert_unreachable();
      break;
  }
}

void node_gpu_stack_from_data(GPUNodeStack *gs, bNodeSocket *socket, bNodeStack *ns)
{
  *gs = GPUNodeStack{};

  if (ns == nullptr) {
    /* node_get_stack() will generate nullptr bNodeStack pointers
     * for unknown/unsupported types of sockets. */
    gs->value = std::monostate{};
    gs->link = nullptr;
    gs->type = GPU_NONE;
    gs->hasinput = false;
    gs->hasoutput = false;
    gs->sockettype = socket->type;
  }
  else {
    gs->link = static_cast<GPUNodeLink *>(ns->data);

    /* Keep same-type integer values separate from the floating-point conversions. */
    float4 vec(0.0f);
    if (gs->link == nullptr && !ELEM(socket->type, SOCK_MATRIX, SOCK_INT_VECTOR) &&
        !(socket->type == SOCK_INT && ns->sockettype == SOCK_INT))
    {
      nodestack_get_vec(vec, socket->type, ns);
    }

    switch (socket->type) {
      case SOCK_FLOAT:
        gs->type = GPU_FLOAT;
        gs->value = vec.x;
        break;
      case SOCK_INT:
        gs->type = GPU_INT;
        if (socket->typeinfo && socket->typeinfo->subtype == PROP_UNSIGNED) {
          gs->type = GPU_UINT;
          gs->value = ns->sockettype == SOCK_INT ? uint32_t(ns->integer) : uint32_t(vec.x);
        }
        else {
          gs->value = ns->sockettype == SOCK_INT ? ns->integer : int(vec.x);
        }
        break;
      case SOCK_INT_VECTOR: {
        const int dimensions = socket->default_value_typed<bNodeSocketValueIntVector>()->dimensions;
        const int subtype = socket->typeinfo ? socket->typeinfo->subtype : PROP_NONE;
        if (subtype == PROP_UNSIGNED) {
          switch (dimensions) {
            case 2:
              gs->type = GPU_UINT2;
              gs->value = uint2(int2(ns->integer_vector));
              break;
            case 3:
              gs->type = GPU_UINT3;
              gs->value = uint3(int3(ns->integer_vector));
              break;
            case 4:
              gs->type = GPU_UINT4;
              gs->value = uint4(int4(ns->integer_vector));
              break;
            default:
              BLI_assert_unreachable();
              break;
          }
        }
        else {
          switch (dimensions) {
            case 2:
              gs->type = GPU_INT2;
              gs->value = int2(ns->integer_vector);
              break;
            case 3:
              gs->type = GPU_INT3;
              gs->value = int3(ns->integer_vector);
              break;
            case 4:
              gs->type = GPU_INT4;
              gs->value = int4(ns->integer_vector);
              break;
            default:
              BLI_assert_unreachable();
              break;
          }
        }
        break;
      }
      case SOCK_BOOLEAN:
        gs->type = GPU_BOOL;
        gs->value = vec.x > 0.0f;
        break;
      case SOCK_VECTOR:
        switch (socket->default_value_typed<bNodeSocketValueVector>()->dimensions) {
          case 2:
            gs->type = GPU_VEC2;
            gs->value = float2(vec);
            break;
          case 3:
            gs->type = GPU_VEC3;
            gs->value = float3(vec);
            break;
          case 4:
            gs->type = GPU_VEC4;
            gs->value = vec;
            break;
          default:
            BLI_assert_unreachable();
            break;
        }
        break;
      case SOCK_RGBA:
      case SOCK_ROTATION:
        gs->type = GPU_VEC4;
        gs->value = vec;
        break;
      case SOCK_MATRIX:
        gs->type = GPU_MAT4;
        /* Matrix sockets have no stored default. Use the identity like Geometry Nodes. */
        gs->value = float4x4::identity();
        break;
      case SOCK_IMAGE:
        gs->type = GPU_TEX_HANDLE;
        gs->value = std::monostate{};
        break;
      case SOCK_SHADER:
        gs->type = GPU_CLOSURE;
        gs->value = std::monostate{};
        break;
      default:
        gs->type = GPU_NONE;
        gs->value = std::monostate{};
        break;
    }

    gs->hasinput = ns->hasinput && ns->data;
    /* XXX Commented out the ns->data check here, as it seems it's not always set,
     *     even though there *is* a valid connection/output... But that might need
     *     further investigation.
     */
    gs->hasoutput = ns->hasoutput /*&& ns->data*/;
    gs->sockettype = ns->sockettype;
  }
}

void node_data_from_gpu_stack(bNodeStack *ns, GPUNodeStack *gs)
{
  float4 vec(0.0f);
  switch (gs->type) {
    case GPU_FLOAT:
      vec.x = std::get<float>(gs->value);
      break;
    case GPU_INT:
      ns->integer = std::get<int>(gs->value);
      break;
    case GPU_UINT:
      ns->integer = int(std::get<uint32_t>(gs->value));
      break;
    case GPU_INT2: {
      const int2 value = std::get<int2>(gs->value);
      std::copy_n(&value.x, 2, ns->integer_vector);
      break;
    }
    case GPU_INT3: {
      const int3 value = std::get<int3>(gs->value);
      std::copy_n(&value.x, 3, ns->integer_vector);
      break;
    }
    case GPU_INT4: {
      const int4 value = std::get<int4>(gs->value);
      std::copy_n(&value.x, 4, ns->integer_vector);
      break;
    }
    case GPU_UINT2: {
      const uint2 value = std::get<uint2>(gs->value);
      std::copy_n(&value.x, 2, ns->integer_vector);
      break;
    }
    case GPU_UINT3: {
      const uint3 value = std::get<uint3>(gs->value);
      std::copy_n(&value.x, 3, ns->integer_vector);
      break;
    }
    case GPU_UINT4: {
      const uint4 value = std::get<uint4>(gs->value);
      std::copy_n(&value.x, 4, ns->integer_vector);
      break;
    }
    case GPU_BOOL:
      vec.x = float(std::get<bool>(gs->value));
      break;
    case GPU_VEC2:
      vec = float4(std::get<float2>(gs->value), 0.0f, 0.0f);
      break;
    case GPU_VEC3:
      vec = float4(std::get<float3>(gs->value), 0.0f);
      break;
    case GPU_VEC4:
      vec = std::get<float4>(gs->value);
      break;
    default:
      break;
  }
  copy_v4_v4(ns->vec, vec);
  if (!ELEM(gs->type, GPU_INT, GPU_UINT)) {
    ns->integer = 0;
  }
  ns->data = gs->link;
  ns->sockettype = gs->sockettype;
}

void node_shader_gpu_stack_from_portal_out(const bNode &portal_out,
                                           bNodeStack *stack,
                                           GPUNodeStack *out)
{
  int output_index = 0;
  const bNodeSocket *available_output = nullptr;
  for (const bNodeSocket &socket : portal_out.outputs) {
    node_gpu_stack_from_data(&out[output_index], const_cast<bNodeSocket *>(&socket), nullptr);
    if (socket.is_available() && available_output == nullptr) {
      available_output = &socket;
    }
    output_index++;
  }
  out[output_index].end = true;

  if (available_output == nullptr) {
    return;
  }

  const bNodeSocket *source_socket = node_shader_portal_out_source_socket(portal_out);
  if (source_socket == nullptr) {
    return;
  }

  const bNodeStack *source_stack = node_get_socket_stack(stack, const_cast<bNodeSocket *>(source_socket));
  if (source_stack == nullptr) {
    return;
  }

  const int available_index = available_output->index();
  node_gpu_stack_from_data(
      &out[available_index], const_cast<bNodeSocket *>(available_output), const_cast<bNodeStack *>(source_stack));
}

static void gpu_stack_from_data_list(GPUNodeStack *gs,
                                     ListBaseT<bNodeSocket> *sockets,
                                     bNodeStack **ns)
{
  int i = 0;
  for (bNodeSocket &socket : *sockets) {
    node_gpu_stack_from_data(&gs[i], &socket, ns[i]);
    i++;
  }

  gs[i].end = true;
}

static void data_from_gpu_stack_list(ListBaseT<bNodeSocket> *sockets,
                                     bNodeStack **ns,
                                     GPUNodeStack *gs)
{
  for (const int i : IndexRange(BLI_listbase_count(sockets))) {
    if (ns[i] != nullptr) {
      node_data_from_gpu_stack(ns[i], &gs[i]);
    }
  }
}

bool bke::node_supports_active_flag(const bNode &node, int sub_activity)
{
  BLI_assert(ELEM(sub_activity, NODE_ACTIVE_TEXTURE, NODE_ACTIVE_PAINT_CANVAS));
  switch (sub_activity) {
    case NODE_ACTIVE_TEXTURE:
      return node.typeinfo->nclass == NODE_CLASS_TEXTURE;
    case NODE_ACTIVE_PAINT_CANVAS:
      return ELEM(node.type_legacy, SH_NODE_TEX_IMAGE, SH_NODE_ATTRIBUTE);
  }
  return false;
}

static bNode *node_get_active(bNodeTree *ntree, int sub_activity)
{
  BLI_assert(ELEM(sub_activity, NODE_ACTIVE_TEXTURE, NODE_ACTIVE_PAINT_CANVAS));
  /* this is the node we texture paint and draw in textured draw */
  bNode *inactivenode = nullptr, *activetexnode = nullptr, *activegroup = nullptr;
  bool hasgroup = false;

  if (!ntree) {
    return nullptr;
  }

  for (bNode *node : ntree->all_nodes()) {
    if (node->flag & sub_activity) {
      activetexnode = node;
      /* if active we can return immediately */
      if (node->flag & NODE_ACTIVE) {
        return node;
      }
    }
    else if (!inactivenode && bke::node_supports_active_flag(*node, sub_activity)) {
      inactivenode = node;
    }
    else if (node->type_legacy == NODE_GROUP) {
      if (node->flag & NODE_ACTIVE) {
        activegroup = node;
      }
      else {
        hasgroup = true;
      }
    }
  }

  /* first, check active group for textures */
  if (activegroup) {
    bNode *tnode = node_get_active(id_cast<bNodeTree *>(activegroup->id), sub_activity);
    /* active node takes priority, so ignore any other possible nodes here */
    if (tnode) {
      return tnode;
    }
  }

  if (activetexnode) {
    return activetexnode;
  }

  if (hasgroup) {
    /* node active texture node in this tree, look inside groups */
    for (bNode *node : ntree->all_nodes()) {
      if (node->type_legacy == NODE_GROUP) {
        bNode *tnode = node_get_active(id_cast<bNodeTree *>(node->id), sub_activity);
        if (tnode && ((tnode->flag & sub_activity) || !inactivenode)) {
          return tnode;
        }
      }
    }
  }

  return inactivenode;
}

namespace bke {

bNode *node_get_active_texture(bNodeTree &ntree)
{
  return node_get_active(&ntree, NODE_ACTIVE_TEXTURE);
}

bNode *node_get_active_paint_canvas(bNodeTree &ntree)
{
  return node_get_active(&ntree, NODE_ACTIVE_PAINT_CANVAS);
}
}  // namespace bke

void ntreeExecGPUNodes(bNodeTreeExec *exec,
                       GPUMaterial *mat,
                       bNode *output_node,
                       const int *depth_level)
{
  bNodeExec *nodeexec;
  bNode *node;
  int n;
  bNodeStack *stack;
  bNodeStack *nsin[MAX_SOCKET];  /* arbitrary... watch this */
  bNodeStack *nsout[MAX_SOCKET]; /* arbitrary... watch this */
  GPUNodeStack gpuin[MAX_SOCKET + 1], gpuout[MAX_SOCKET + 1];
  bool do_it;

  stack = exec->stack;

  for (n = 0, nodeexec = exec->nodeexec; n < exec->totnodes; n++, nodeexec++) {
    node = nodeexec->node;

    if (depth_level && node->runtime->tmp_flag != *depth_level) {
      continue;
    }

    do_it = false;
    /* for groups, only execute outputs for edited group */
    if (node->typeinfo->nclass == NODE_CLASS_OUTPUT) {
      if ((output_node != nullptr) && (node == output_node)) {
        do_it = true;
      }
    }
    else {
      do_it = node->runtime->need_exec;
      node->runtime->need_exec = 0;
    }

    if (do_it) {
      BLI_assert(!depth_level || node->runtime->tmp_flag >= 0);
      if (node->typeinfo->gpu_fn) {
        node_get_stack(node, stack, nsin, nsout);
        /* A closure itself has no execution stack. Forward the adapter's image handle
         * after inlining, so each group instance uses the image it was passed. */
        if (node->type_legacy == SH_NODE_GLSL_FUNCTION) {
          for (bNodeSocket *socket : node->input_sockets()) {
            const bNodeLink *link = socket->link;
            if (socket->type == SOCK_CLOSURE && link && link->is_used() &&
                link->fromnode->type_legacy == SH_NODE_IMAGE_TO_CLOSURE)
            {
              bNodeSocket *image = link->fromnode->inputs.first();
              if (image && image->link && image->link->is_used()) {
                nsin[socket->index()] = node_get_socket_stack(stack, image);
              }
            }
          }
        }
        gpu_stack_from_data_list(gpuin, &node->inputs, nsin);
        gpu_stack_from_data_list(gpuout, &node->outputs, nsout);
        if (node->type_legacy == SH_NODE_PORTAL_OUT) {
          nodeexec->data.data = stack;
        }
        if (node->typeinfo->gpu_fn(mat, node, &nodeexec->data, gpuin, gpuout)) {
          data_from_gpu_stack_list(&node->outputs, nsout, gpuout);
        }
      }
    }
  }
}

void node_shader_tag_volume_phase(GPUMaterial *mat, const bNode &node, GPUNodeStack *inputs)
{
  if (GPU_material_flag_get(mat, GPU_MATFLAG_VOLUME_SCATTER) ||
      GPU_node_get_input(node, inputs, "Anisotropy").link ||
      GPU_node_get_input(node, inputs, "Secondary Anisotropy").link ||
      GPU_node_get_input(node, inputs, "Phase Blend").link)
  {
    GPU_material_flag_set(mat, GPU_MATFLAG_VOLUME_NEEDS_REFINEMENT);
  }
}

void node_shader_declare_hybrid_volume_inputs(nodes::NodeDeclarationBuilder &builder)
{
  nodes::PanelDeclarationBuilder &panel = builder.add_panel("EEVEE Hybrid"_ustr).default_closed(true);
  panel.add_input<nodes::decl::Float>("Multiple Scattering"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(4.0f)
      .description("Multiply the scene's multiple scattering strength for this material. "
                   "Set to zero to disable additional scattering");
  panel.add_input<nodes::decl::Float>("Secondary Anisotropy"_ustr)
      .default_value(-0.25f)
      .min(-1.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Direction of the second scattering lobe when Phase Blend is above zero. "
                   "Positive values scatter forward and negative values scatter backward");
  panel.add_input<nodes::decl::Float>("Phase Blend"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Blend between Anisotropy (0) and Secondary Anisotropy (1)");
}

void node_shader_gpu_bump_tex_coord(GPUMaterial *mat, bNode * /*node*/, GPUNodeLink **link)
{
  GPU_link(mat, "differentiate_texco", *link, link);
}

void node_shader_gpu_default_tex_coord(GPUMaterial *mat, bNode *node, GPUNodeLink **link)
{
  if (!*link) {
    *link = GPU_attribute(mat, CD_ORCO, "");
    node_shader_gpu_bump_tex_coord(mat, node, link);
  }
}

void *node_shader_gpu_image_user_storage(GPUMaterial *mat, const bNode &node)
{
  const bNode &original = node.runtime->original ? *node.runtime->original : node;
  if (node.storage && original.storage) {
    return original.storage;
  }

  static CLG_LogRef texture_log = {"node.shader.texture"};
  CLOG_WARN(&texture_log,
            "Missing %s storage in GPU shader '%s', node '%s' (%s, id %d), compiled node '%s'. "
            "%s",
            node.storage ? "original node" : "compiled node",
            GPU_material_get_name(mat),
            original.name,
            node.idname,
            original.identifier,
            node.name,
            node.storage ? "Using the compiled node's ImageUser." : "Using an empty texture.");
  return node.storage;
}

void node_shader_gpu_tex_mapping(GPUMaterial *mat,
                                 bNode *node,
                                 GPUNodeStack *in,
                                 GPUNodeStack * /*out*/)
{
  NodeTexBase *base = static_cast<NodeTexBase *>(node->storage);
  TexMapping *texmap = &base->tex_mapping;
  float domin = (texmap->flag & TEXMAP_CLIP_MIN) != 0;
  float domax = (texmap->flag & TEXMAP_CLIP_MAX) != 0;

  if (domin || domax || !(texmap->flag & TEXMAP_UNIT_MATRIX)) {
    static float max[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
    static float min[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    GPUNodeLink *tmin, *tmax, *tmat0, *tmat1, *tmat2, *tmat3;

    tmin = GPU_uniform((domin) ? texmap->min : min);
    tmax = GPU_uniform((domax) ? texmap->max : max);
    tmat0 = GPU_uniform(static_cast<float *>(texmap->mat[0]));
    tmat1 = GPU_uniform(static_cast<float *>(texmap->mat[1]));
    tmat2 = GPU_uniform(static_cast<float *>(texmap->mat[2]));
    tmat3 = GPU_uniform(static_cast<float *>(texmap->mat[3]));

    GPU_link(mat, "mapping_mat4", in[0].link, tmat0, tmat1, tmat2, tmat3, tmin, tmax, &in[0].link);

    if (texmap->type == TEXMAP_TYPE_NORMAL) {
      GPU_link(mat, "vector_normalize", in[0].link, &in[0].link);
    }
  }
}

void get_XYZ_to_RGB_for_gpu(XYZ_to_RGB *data)
{
  float3x3 xyz_to_rgb = IMB_colormanagement_get_xyz_to_scene_linear();
  data->r[0] = xyz_to_rgb[0][0];
  data->r[1] = xyz_to_rgb[1][0];
  data->r[2] = xyz_to_rgb[2][0];
  data->g[0] = xyz_to_rgb[0][1];
  data->g[1] = xyz_to_rgb[1][1];
  data->g[2] = xyz_to_rgb[2][1];
  data->b[0] = xyz_to_rgb[0][2];
  data->b[1] = xyz_to_rgb[1][2];
  data->b[2] = xyz_to_rgb[2][2];
}

void search_link_ops_for_shader_bsdf_node(nodes::GatherLinkSearchOpParams &params)
{
  static Set<UString> skip_socket_identifiers = {"Weight"_ustr};
  nodes::search_filtered_link_ops_for_basic_node(params, skip_socket_identifiers);
}

void search_link_ops_for_shader_material_lighting_node(nodes::GatherLinkSearchOpParams &params)
{
  static Set<UString> skip_socket_identifiers = {
      "LightIndex"_ustr, "ShaderZoneIO"_ustr, "Weight"_ustr};
  nodes::search_filtered_link_ops_for_basic_node(params, skip_socket_identifiers);
}

}  // namespace blender
