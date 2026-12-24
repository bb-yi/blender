/* SPDX-FileCopyrightText: 2007 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup nodes
 */

#include <cstring>

#include "DNA_light_types.h"
#include "DNA_linestyle_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"
#include "DNA_space_types.h"
#include "DNA_world_types.h"

#include "BLI_array.hh"
#include "BLI_linklist.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"
#include "BLI_stack.hh"
#include "BLI_threads.hh"
#include "BLI_utildefines.hh"
#include "BLI_vector.hh"

#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_linestyle.h"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_scene.hh"

#include "RNA_prototypes.hh"

#include "UI_resources.hh"

#include "NOD_npr_capture.hh"
#include "NOD_shader.h"
#include "NOD_shader_numeric.hh"
#include "NOD_shader_nodes_inline.hh"

#include "node_common.h"
#include "node_exec.hh"
#include "node_shader_util.hh"
#include "node_util.hh"

namespace blender {

static bool shader_tree_poll(const bContext *C, bke::bNodeTreeType * /*treetype*/)
{
  Scene *scene = CTX_data_scene(C);
  const char *engine_id = scene->r.engine;

  /* Allow empty engine string too,
   * this is from older versions that didn't have registerable engines yet. */
  return (engine_id[0] == '\0' || STREQ(engine_id, RE_engine_id_CYCLES) ||
          !BKE_scene_use_shading_nodes_custom(scene));
}

static void shader_get_from_context(const bContext *C,
                                    bke::bNodeTreeType * /*treetype*/,
                                    bNodeTree **r_ntree,
                                    ID **r_id,
                                    ID **r_from)
{
  SpaceNode *snode = CTX_wm_space_node(C);
  const Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  Object *ob = BKE_view_layer_active_object_get(view_layer);

  if (ELEM(snode->shaderfrom, SNODE_SHADER_OBJECT, SNODE_SHADER_NPR)) {
    bNodeTree *world_nprtree = (scene->world != nullptr) ? npr_tree_get(scene->world->nodetree) :
                                                           nullptr;
    if (snode->shaderfrom == SNODE_SHADER_NPR && world_nprtree != nullptr) {
      const bool is_world_npr_context = snode->from == &scene->world->id ||
                                        ELEM(snode->id, &scene->world->id, &world_nprtree->id) ||
                                        snode->nodetree == scene->world->nodetree;
      if (is_world_npr_context) {
        *r_from = &scene->world->id;
        *r_id = &world_nprtree->id;
        *r_ntree = world_nprtree;
        return;
      }
    }
    if (ob) {
      *r_from = &ob->id;
      if (ob->type == OB_LAMP) {
        *r_id = ob->data;
        *r_ntree = (id_cast<Light *>(ob->data))->nodetree;
      }
      else {
        Material *ma = ob->is_decal() ? ob->decal_material : BKE_object_material_get(ob, ob->actcol);
        if (ma) {
          *r_id = &ma->id;
          *r_ntree = ma->nodetree;
          if (snode->shaderfrom == SNODE_SHADER_NPR) {
            bNodeTree *nprtree = npr_tree_get_from_mat(ma);
            *r_id = (nprtree != nullptr) ? &nprtree->id : nullptr;
            *r_ntree = nprtree;
          }
        }
      }
    }
  }
#ifdef WITH_FREESTYLE
  else if (snode->shaderfrom == SNODE_SHADER_LINESTYLE) {
    FreestyleLineStyle *linestyle = BKE_linestyle_active_from_view_layer(view_layer);
    if (linestyle) {
      *r_from = nullptr;
      *r_id = &linestyle->id;
      *r_ntree = linestyle->nodetree;
    }
  }
#endif
  else if (snode->shaderfrom == SNODE_SHADER_WORLD) {
    if (scene->world) {
      *r_from = nullptr;
      *r_id = &scene->world->id;
      *r_ntree = scene->world->nodetree;
    }
  }
  else if (snode->shaderfrom == SNODE_SHADER_FILTER) {
    if (snode->id != nullptr && GS(snode->id->name) == ID_MA) {
      Material *ma = reinterpret_cast<Material *>(snode->id);
      if (ma->eevee_domain == MA_EEVEE_DOMAIN_FILTER) {
        *r_from = nullptr;
        *r_id = &ma->id;
        *r_ntree = ma->nodetree;
        return;
      }
    }
  }
}

static void foreach_nodeclass(void *calldata, bke::bNodeClassCallback func)
{
  func(calldata, NODE_CLASS_INPUT, N_("Input"));
  func(calldata, NODE_CLASS_OUTPUT, N_("Output"));
  func(calldata, NODE_CLASS_SHADER, N_("Shader"));
  func(calldata, NODE_CLASS_TEXTURE, N_("Texture"));
  func(calldata, NODE_CLASS_OP_COLOR, N_("Color"));
  func(calldata, NODE_CLASS_OP_VECTOR, N_("Vector"));
  func(calldata, NODE_CLASS_CONVERTER, N_("Converter"));
  func(calldata, NODE_CLASS_SCRIPT, N_("Script"));
  func(calldata, NODE_CLASS_GROUP, N_("Group"));
  func(calldata, NODE_CLASS_INTERFACE, N_("Interface"));
  func(calldata, NODE_CLASS_LAYOUT, N_("Layout"));
}

static void localize(bNodeTree *localtree, bNodeTree * /*ntree*/)
{
  /* replace muted nodes and reroute nodes by internal links */
  for (bNode &node : localtree->nodes.items_mutable()) {
    if (node.is_muted() || node.is_reroute()) {
      if (node.is_group() && node.id) {
        /* Free the group like in #ntree_shader_groups_flatten. */
        bNodeTree *group = reinterpret_cast<bNodeTree *>(node.id);
        bke::node_tree_free_tree(*group);
        MEM_delete(group);
        node.id = nullptr;
      }

      bke::node_internal_relink(*localtree, node);
      bke::node_tree_free_local_node(*localtree, node);
    }
  }
}

static void update(bNodeTree *ntree)
{
  bke::node_tree_set_output(*ntree);

  nodes::shader_numeric::update_types(*ntree);
  ntree_update_reroute_nodes(ntree);
}

static bool shader_validate_link(eNodeSocketDatatype from, eNodeSocketDatatype to)
{
  if (ELEM(from, SOCK_MATRIX, SOCK_ROTATION) || ELEM(to, SOCK_MATRIX, SOCK_ROTATION)) {
    return from == to || (from == SOCK_MATRIX && to == SOCK_ROTATION) ||
           (from == SOCK_ROTATION && ELEM(to, SOCK_VECTOR, SOCK_MATRIX, SOCK_RGBA, SOCK_SHADER)) ||
           (ELEM(from, SOCK_FLOAT, SOCK_VECTOR) && to == SOCK_ROTATION);
  }
  /* Can't connect shader into other socket types, other way around is fine
   * since it will be interpreted as emission. */
  if (from == SOCK_SHADER) {
    return to == SOCK_SHADER;
  }
  if (ELEM(to, SOCK_BUNDLE, SOCK_CLOSURE, SOCK_MENU, SOCK_STRING) ||
      ELEM(from, SOCK_BUNDLE, SOCK_CLOSURE, SOCK_MENU, SOCK_STRING))
  {
    return from == to;
  }
  return true;
}

static bool shader_node_tree_socket_type_valid(bke::bNodeTreeType * /*ntreetype*/,
                                               bke::bNodeSocketType *socket_type)
{
  return bke::node_is_static_socket_type(*socket_type) && ELEM(socket_type->type,
                                                               SOCK_FLOAT,
                                                               SOCK_INT,
                                                               SOCK_INT_VECTOR,
                                                               SOCK_BOOLEAN,
                                                               SOCK_VECTOR,
                                                               SOCK_RGBA,
                                                               SOCK_ROTATION,
                                                               SOCK_MATRIX,
                                                               SOCK_SHADER,
                                                               SOCK_BUNDLE,
                                                               SOCK_CLOSURE,
                                                               SOCK_MENU,
                                                               SOCK_IMAGE,
                                                               SOCK_STRING);
}

bke::bNodeTreeType *ntreeType_Shader;

void register_node_tree_type_sh()
{
  bke::bNodeTreeType *tt = ntreeType_Shader = MEM_new<bke::bNodeTreeType>(__func__);

  tt->type = NTREE_SHADER;
  tt->idname = "ShaderNodeTree"_ustr;
  tt->group_idname = "ShaderNodeGroup"_ustr;
  tt->ui_name = N_("Shader Editor");
  tt->ui_icon = ICON_NODE_MATERIAL;
  tt->ui_description = N_("Edit materials, lights, and world shading using nodes");
  tt->asset_catalog_path_prefix = "Shading";

  tt->foreach_nodeclass = foreach_nodeclass;
  tt->localize = localize;
  tt->update = update;
  tt->poll = shader_tree_poll;
  tt->get_from_context = shader_get_from_context;
  tt->validate_link = shader_validate_link;
  tt->valid_socket_type = shader_node_tree_socket_type_valid;

  tt->rna_ext.srna = RNA_ShaderNodeTree;

  bke::node_tree_type_add(*tt);
}

/* GPU material from shader nodes */

bNode *ntreeShaderOutputNode(bNodeTree *ntree, int target)
{
  /* Make sure we only have single node tagged as output. */
  bke::node_tree_set_output(*ntree);

  /* Find output node that matches type and target. If there are
   * multiple, we prefer exact target match and active nodes. */
  bNode *output_node = nullptr;

  for (bNode &node : ntree->nodes) {
    if (!ELEM(
            node.type_legacy, SH_NODE_OUTPUT_MATERIAL, SH_NODE_OUTPUT_WORLD, SH_NODE_OUTPUT_LIGHT))
    {
      continue;
    }

    if (node.custom1 == SHD_OUTPUT_ALL) {
      if (output_node == nullptr) {
        output_node = &node;
      }
      else if (output_node->custom1 == SHD_OUTPUT_ALL) {
        if ((node.flag & NODE_DO_OUTPUT) && !(output_node->flag & NODE_DO_OUTPUT)) {
          output_node = &node;
        }
      }
    }
    else if (node.custom1 == target) {
      if (output_node == nullptr) {
        output_node = &node;
      }
      else if (output_node->custom1 == SHD_OUTPUT_ALL) {
        output_node = &node;
      }
      else if ((node.flag & NODE_DO_OUTPUT) && !(output_node->flag & NODE_DO_OUTPUT)) {
        output_node = &node;
      }
    }
  }

  return output_node;
}

/* Find socket with a specified identifier. */
static bNodeSocket *ntree_shader_node_find_socket(ListBaseT<bNodeSocket> *sockets,
                                                  const char *identifier)
{
  for (bNodeSocket &sock : *sockets) {
    if (STREQ(sock.identifier, identifier)) {
      return &sock;
    }
  }
  return nullptr;
}

/* Find input socket with a specified identifier. */
static bNodeSocket *ntree_shader_node_find_input(bNode *node, const char *identifier)
{
  return ntree_shader_node_find_socket(&node->inputs, identifier);
}

/* Find output socket with a specified identifier. */
static bNodeSocket *ntree_shader_node_find_output(bNode *node, const char *identifier)
{
  return ntree_shader_node_find_socket(&node->outputs, identifier);
}

/* Find input socket at a specific position. */
static bNodeSocket *ntree_shader_node_input_get(bNode *node, int n)
{
  return reinterpret_cast<bNodeSocket *>(BLI_findlink(&node->inputs, n));
}

/* Find output socket at a specific position. */
static bNodeSocket *ntree_shader_node_output_get(bNode *node, int n)
{
  return reinterpret_cast<bNodeSocket *>(BLI_findlink(&node->outputs, n));
}

/* TODO: should be migrated to shader_nodes_inline.c See !153704. */
static void ntree_shader_unlink_script_nodes(bNodeTree *ntree)
{
  /* To avoid more trouble in the node tree processing (especially inside
   * `ntree_shader_weight_tree_invert()`) we disconnect the script node since they are not
   * supported in EEVEE (see #101702). */
  for (bNodeLink &link : ntree->links.items_mutable()) {
    if ((link.tonode->type_legacy == SH_NODE_SCRIPT) ||
        (link.fromnode->type_legacy == SH_NODE_SCRIPT))
    {
      bke::node_remove_link(ntree, link);
    }
  }
}

struct branchIterData {
  bNode *start_node;
  bool (*node_filter)(const bNode *node);
  int node_count;
};

static bool ntree_branch_count_and_tag_nodes(bNode *fromnode, bNode *tonode, void *userdata)
{
  branchIterData *iter = static_cast<branchIterData *>(userdata);
  if (fromnode != iter->start_node && fromnode->runtime->tmp_flag == -1 &&
      (iter->node_filter == nullptr || iter->node_filter(fromnode)))
  {
    fromnode->runtime->tmp_flag = iter->node_count;
    iter->node_count++;
  }
  if (tonode != iter->start_node && tonode->runtime->tmp_flag == -1 &&
      (iter->node_filter == nullptr || iter->node_filter(tonode)))
  {
    tonode->runtime->tmp_flag = iter->node_count;
    iter->node_count++;
  }
  return true;
}

/* Create a copy of a branch starting from a given node. */
static void ntree_shader_copy_branch(bNodeTree *ntree,
                                     bNode *start_node,
                                     bool (*node_filter)(const bNode *node))
{
  auto gather_branch_nodes = [](bNode *fromnode, bNode * /*tonode*/, void *userdata) {
    Set<bNode *> *set = static_cast<Set<bNode *> *>(userdata);
    set->add(fromnode);
    return true;
  };
  Set<bNode *> branch_nodes = {start_node};
  bke::node_chain_iterator_backwards(ntree, start_node, gather_branch_nodes, &branch_nodes, 0);

  /* Initialize `runtime->tmp_flag`. */
  for (bNode &node : ntree->nodes) {
    node.runtime->tmp_flag = -1;
  }
  /* Count and tag all nodes inside the displacement branch of the tree. */
  branchIterData iter_data;
  iter_data.start_node = start_node;
  iter_data.node_filter = node_filter;
  iter_data.node_count = 0;
  bke::node_chain_iterator_backwards(
      ntree, start_node, ntree_branch_count_and_tag_nodes, &iter_data, 1);
  /* Copies of the non-filtered nodes on the branch. */
  Array<bNode *> nodes_copy(iter_data.node_count);

  for (bNode &node : ntree->nodes) {
    if (node.runtime->tmp_flag >= 0) {
      int id = node.runtime->tmp_flag;
      /* Avoid creating unique names in the new tree, since it is very slow.
       * The names on the new nodes will be invalid. */
      Map<const bNodeSocket *, bNodeSocket *> socket_map;
      nodes_copy[id] = bke::node_copy_with_mapping(ntree,
                                                   node,
                                                   LIB_ID_CREATE_NO_USER_REFCOUNT |
                                                       LIB_ID_CREATE_NO_MAIN,
                                                   std::nullopt,
                                                   std::nullopt,
                                                   socket_map,
                                                   true);

      bNode *copy = nodes_copy[id];
      copy->runtime->tmp_flag = -2; /* Copy */
      copy->runtime->original = node.runtime->original;
      /* Make sure to clear all sockets links as they are invalid. */
      for (bNodeSocket &sock : copy->inputs) {
        sock.link = nullptr;
      }
      for (bNodeSocket &sock : copy->outputs) {
        sock.link = nullptr;
      }
    }
  }

  /* Unlink the original nodes from this branch and link the copies. */
  for (bNodeLink &link : ntree->links.items_mutable()) {
    bool from_copy = link.fromnode->runtime->tmp_flag >= 0;
    bool to_copy = link.tonode->runtime->tmp_flag >= 0;
    if (from_copy && to_copy) {
      bNode *from_node = nodes_copy[link.fromnode->runtime->tmp_flag];
      bNode *to_node = nodes_copy[link.tonode->runtime->tmp_flag];
      bke::node_add_link(*ntree,
                         *from_node,
                         *ntree_shader_node_find_output(from_node, link.fromsock->identifier),
                         *to_node,
                         *ntree_shader_node_find_input(to_node, link.tosock->identifier));
    }
    else if (to_copy) {
      bNode *to_node = nodes_copy[link.tonode->runtime->tmp_flag];
      bke::node_add_link(*ntree,
                         *link.fromnode,
                         *link.fromsock,
                         *to_node,
                         *ntree_shader_node_find_input(to_node, link.tosock->identifier));
    }
    else if (from_copy && branch_nodes.contains(link.tonode)) {
      bNode *from_node = nodes_copy[link.fromnode->runtime->tmp_flag];
      bke::node_add_link(*ntree,
                         *from_node,
                         *ntree_shader_node_find_output(from_node, link.fromsock->identifier),
                         *link.tonode,
                         *link.tosock);
      bke::node_remove_link(ntree, link);
    }
  }
}

/* Generate emission node to convert regular data to closure sockets.
 * Returns validity of the tree.
 */
static bool ntree_shader_implicit_closure_cast(bNodeTree *ntree)
{
  bool modified = false;
  for (bNodeLink &link : ntree->links.items_mutable()) {
    if ((link.fromsock->type != SOCK_SHADER) && (link.tosock->type == SOCK_SHADER)) {
      bNode *emission_node = bke::node_add_static_node(nullptr, *ntree, SH_NODE_EMISSION);
      /* Identify implicit color inputs even through Mix/Add. The GPU scope decides whether
       * this is pre-shaded diffusion input or ordinary emission; authored nodes are unchanged. */
      emission_node->custom1 = 1;
      bNodeSocket *in_sock = ntree_shader_node_find_input(emission_node, "Color");
      bNodeSocket *out_sock = ntree_shader_node_find_output(emission_node, "Emission");
      bke::node_add_link(*ntree, *link.fromnode, *link.fromsock, *emission_node, *in_sock);
      bke::node_add_link(*ntree, *emission_node, *out_sock, *link.tonode, *link.tosock);
      bke::node_remove_link(ntree, link);
      modified = true;
    }
    else if ((link.fromsock->type == SOCK_SHADER) && (link.tosock->type != SOCK_SHADER)) {
      bke::node_remove_link(ntree, link);
      BKE_ntree_update_without_main(*ntree);
      modified = true;
    }
  }
  if (modified) {
    BKE_ntree_update_without_main(*ntree);
  }
  return true;
}

/* Socket already has a link to it. Add weights together. */
static void ntree_weight_tree_merge_weight(bNodeTree *ntree,
                                           bNode * /*fromnode*/,
                                           bNodeSocket *fromsock,
                                           bNode **tonode,
                                           bNodeSocket **tosock)
{
  bNode *addnode = bke::node_add_static_node(nullptr, *ntree, SH_NODE_MATH);
  addnode->custom1 = NODE_MATH_ADD;
  addnode->runtime->tmp_flag = -2; /* Copy */
  bNodeSocket *addsock_out = ntree_shader_node_output_get(addnode, 0);
  bNodeSocket *addsock_in0 = ntree_shader_node_input_get(addnode, 0);
  bNodeSocket *addsock_in1 = ntree_shader_node_input_get(addnode, 1);
  bNodeLink *oldlink = fromsock->link;
  bke::node_add_link(*ntree, *oldlink->fromnode, *oldlink->fromsock, *addnode, *addsock_in0);
  bke::node_add_link(*ntree, **tonode, **tosock, *addnode, *addsock_in1);
  bke::node_remove_link(ntree, *oldlink);
  *tonode = addnode;
  *tosock = addsock_out;
}

static bool ntree_weight_tree_tag_nodes(bNode *fromnode, bNode *tonode, void *userdata)
{
  int *node_count = static_cast<int *>(userdata);
  if (tonode->type_legacy == SH_NODE_NPR_SURFACE_DIFFUSION &&
      tonode->runtime->tmp_flag != 0)
  {
    /* Stop before tagging its upstream Mix/Add. That branch already has local unit weights. */
    return false;
  }
  bool to_node_from_weight_tree = ELEM(tonode->type_legacy,
                                       SH_NODE_ADD_SHADER,
                                       SH_NODE_MIX_SHADER,
                                       SH_NODE_OUTPUT_WORLD,
                                       SH_NODE_OUTPUT_MATERIAL,
                                       SH_NODE_OUTPUT_RAY_SURFACE,
                                       SH_NODE_SHADERTORGB);
  to_node_from_weight_tree |= tonode->type_legacy == SH_NODE_NPR_SURFACE_DIFFUSION &&
                             tonode->runtime->tmp_flag == 0;
  if (tonode->runtime->tmp_flag == -1 && to_node_from_weight_tree) {
    tonode->runtime->tmp_flag = *node_count;
    *node_count += (tonode->type_legacy == SH_NODE_MIX_SHADER) ? 4 : 1;
  }
  if (fromnode->runtime->tmp_flag == -1 &&
      ELEM(fromnode->type_legacy, SH_NODE_ADD_SHADER, SH_NODE_MIX_SHADER))
  {
    fromnode->runtime->tmp_flag = *node_count;
    *node_count += (fromnode->type_legacy == SH_NODE_MIX_SHADER) ? 4 : 1;
  }
  /* Note: We do not continue recursing after a shader-to-rgb node as they get processed
   * independently/ */
  return to_node_from_weight_tree && fromnode->type_legacy != SH_NODE_SHADERTORGB;
}

/* Invert evaluation order of the weight tree (add & mix closure nodes) to feed the closure nodes
 * with their respective weights. */
static void ntree_shader_weight_tree_invert(bNodeTree *ntree, bNode *output_node)
{
  struct DetachedOutputLink {
    bNodeSocket *socket;
    bNodeLink *link;
  };
  Vector<DetachedOutputLink> detached_output_links;
  for (bNodeSocket &socket : output_node->inputs) {
    if (socket.link && socket.type != SOCK_SHADER) {
      detached_output_links.append({&socket, socket.link});
      socket.link = nullptr;
    }
  }
  /* Init tmp flag. */
  for (bNode &node : ntree->nodes) {
    node.runtime->tmp_flag = -1;
  }
  /* Tag nodes from the weight tree. Only tag output node and mix/add shader nodes. */
  output_node->runtime->tmp_flag = 0;
  int node_count = 1;
  bke::node_chain_iterator_backwards(
      ntree, output_node, ntree_weight_tree_tag_nodes, &node_count, 0);
  /* Make a mirror copy of the weight tree. */
  Array<bNode *> nodes_copy(node_count);
  for (bNode &node : ntree->nodes) {
    if (node.runtime->tmp_flag >= 0) {
      int id = node.runtime->tmp_flag;

      switch (node.type_legacy) {
        case SH_NODE_SHADERTORGB:
        case SH_NODE_NPR_SURFACE_DIFFUSION:
        case SH_NODE_OUTPUT_LIGHT:
        case SH_NODE_OUTPUT_WORLD:
        case SH_NODE_OUTPUT_MATERIAL:
        case SH_NODE_OUTPUT_RAY_SURFACE: {
          /* Start the tree with full weight. */
          nodes_copy[id] = bke::node_add_static_node(nullptr, *ntree, SH_NODE_VALUE);
          nodes_copy[id]->runtime->tmp_flag = -2; /* Copy */
          ((bNodeSocketValueFloat *)ntree_shader_node_output_get(nodes_copy[id], 0)->default_value)
              ->value = 1.0f;
          break;
        }
        case SH_NODE_ADD_SHADER: {
          /* Simple passthrough node. Each original inputs will get the same weight. */
          /* TODO(fclem): Better use some kind of reroute node? */
          nodes_copy[id] = bke::node_add_static_node(nullptr, *ntree, SH_NODE_MATH);
          nodes_copy[id]->custom1 = NODE_MATH_ADD;
          nodes_copy[id]->runtime->tmp_flag = -2; /* Copy */
          ((bNodeSocketValueFloat *)ntree_shader_node_input_get(nodes_copy[id], 0)->default_value)
              ->value = 0.0f;
          break;
        }
        case SH_NODE_MIX_SHADER: {
          /* We need multiple nodes to emulate the mix node in reverse. */
          bNode *fromnode, *tonode;
          bNodeSocket *fromsock, *tosock;
          int id_start = id;
          /* output = (factor * input_weight) */
          nodes_copy[id] = bke::node_add_static_node(nullptr, *ntree, SH_NODE_MATH);
          nodes_copy[id]->custom1 = NODE_MATH_MULTIPLY;
          nodes_copy[id]->runtime->tmp_flag = -2; /* Copy */
          id++;
          /* output = ((1.0 - factor) * input_weight) <=> (input_weight - factor * input_weight) */
          nodes_copy[id] = bke::node_add_static_node(nullptr, *ntree, SH_NODE_MATH);
          nodes_copy[id]->custom1 = NODE_MATH_SUBTRACT;
          nodes_copy[id]->runtime->tmp_flag = -2; /* Copy */
          id++;
          /* Node sanitizes the input mix factor by clamping it. */
          nodes_copy[id] = bke::node_add_static_node(nullptr, *ntree, SH_NODE_MATH);
          nodes_copy[id]->custom1 = NODE_MATH_ADD;
          nodes_copy[id]->custom2 = SHD_MATH_CLAMP;
          nodes_copy[id]->runtime->tmp_flag = -2; /* Copy */
          ((bNodeSocketValueFloat *)ntree_shader_node_input_get(nodes_copy[id], 0)->default_value)
              ->value = 0.0f;
          /* Copy default value if no link present. */
          bNodeSocket *fac_sock = ntree_shader_node_find_input(&node, "Fac");
          if (!fac_sock->link) {
            float default_value = ((bNodeSocketValueFloat *)fac_sock->default_value)->value;
            bNodeSocket *dst_sock = ntree_shader_node_input_get(nodes_copy[id], 1);
            ((bNodeSocketValueFloat *)dst_sock->default_value)->value = default_value;
          }
          id++;
          /* Reroute the weight input to the 3 processing nodes. Simplify linking later-on. */
          /* TODO(fclem): Better use some kind of reroute node? */
          nodes_copy[id] = bke::node_add_static_node(nullptr, *ntree, SH_NODE_MATH);
          nodes_copy[id]->custom1 = NODE_MATH_ADD;
          nodes_copy[id]->runtime->tmp_flag = -2; /* Copy */
          ((bNodeSocketValueFloat *)ntree_shader_node_input_get(nodes_copy[id], 0)->default_value)
              ->value = 0.0f;
          id++;
          /* Link between nodes for the subtraction. */
          fromnode = nodes_copy[id_start];
          tonode = nodes_copy[id_start + 1];
          fromsock = ntree_shader_node_output_get(fromnode, 0);
          tosock = ntree_shader_node_input_get(tonode, 1);
          bke::node_add_link(*ntree, *fromnode, *fromsock, *tonode, *tosock);
          /* Link mix input to first node. */
          fromnode = nodes_copy[id_start + 2];
          tonode = nodes_copy[id_start];
          fromsock = ntree_shader_node_output_get(fromnode, 0);
          tosock = ntree_shader_node_input_get(tonode, 1);
          bke::node_add_link(*ntree, *fromnode, *fromsock, *tonode, *tosock);
          /* Link weight input to both multiply nodes. */
          fromnode = nodes_copy[id_start + 3];
          fromsock = ntree_shader_node_output_get(fromnode, 0);
          tonode = nodes_copy[id_start];
          tosock = ntree_shader_node_input_get(tonode, 0);
          bke::node_add_link(*ntree, *fromnode, *fromsock, *tonode, *tosock);
          tonode = nodes_copy[id_start + 1];
          tosock = ntree_shader_node_input_get(tonode, 0);
          bke::node_add_link(*ntree, *fromnode, *fromsock, *tonode, *tosock);
          break;
        }
        default:
          BLI_assert(0);
          break;
      }
    }
  }
  /* Recreate links between copied nodes. */
  for (bNode &node : ntree->nodes) {
    if (node.runtime->tmp_flag >= 0) {
      /* Naming can be confusing here. We use original node-link name for from/to prefix.
       * The final link is in reversed order. */

      for (const auto [socket_index, sock] : node.inputs.enumerate()) {
        bNodeSocket *tosock;
        bNode *tonode;

        switch (node.type_legacy) {
          case SH_NODE_SHADERTORGB:
          case SH_NODE_NPR_SURFACE_DIFFUSION:
          case SH_NODE_OUTPUT_LIGHT:
          case SH_NODE_OUTPUT_WORLD:
          case SH_NODE_OUTPUT_MATERIAL:
          case SH_NODE_OUTPUT_RAY_SURFACE:
          case SH_NODE_ADD_SHADER: {
            tonode = nodes_copy[node.runtime->tmp_flag];
            tosock = ntree_shader_node_output_get(tonode, 0);
            break;
          }
          case SH_NODE_MIX_SHADER: {
            if (socket_index == 0) {
              /* Mix Factor. */
              tonode = nodes_copy[node.runtime->tmp_flag + 2];
              tosock = ntree_shader_node_input_get(tonode, 1);
            }
            else if (socket_index == 1) {
              /* Shader 1. */
              tonode = nodes_copy[node.runtime->tmp_flag + 1];
              tosock = ntree_shader_node_output_get(tonode, 0);
            }
            else {
              /* Shader 2. */
              tonode = nodes_copy[node.runtime->tmp_flag];
              tosock = ntree_shader_node_output_get(tonode, 0);
            }
            break;
          }
          default:
            BLI_assert(0);
            break;
        }

        if (sock.link) {
          if (ELEM(node.type_legacy,
                   SH_NODE_SHADERTORGB,
                   SH_NODE_NPR_SURFACE_DIFFUSION,
                   SH_NODE_OUTPUT_LIGHT,
                   SH_NODE_OUTPUT_WORLD,
                   SH_NODE_OUTPUT_MATERIAL,
                   SH_NODE_OUTPUT_RAY_SURFACE) &&
              sock.type != SOCK_SHADER)
          {
            continue;
          }

          bNodeSocket *fromsock;
          bNode *fromnode = sock.link->fromnode;

          switch (fromnode->type_legacy) {
            case SH_NODE_ADD_SHADER: {
              fromnode = nodes_copy[fromnode->runtime->tmp_flag];
              fromsock = ntree_shader_node_input_get(fromnode, 1);
              if (fromsock->link) {
                ntree_weight_tree_merge_weight(ntree, fromnode, fromsock, &tonode, &tosock);
              }
              break;
            }
            case SH_NODE_MIX_SHADER: {
              fromnode = nodes_copy[fromnode->runtime->tmp_flag + 3];
              fromsock = ntree_shader_node_input_get(fromnode, 1);
              if (fromsock->link) {
                ntree_weight_tree_merge_weight(ntree, fromnode, fromsock, &tonode, &tosock);
              }
              break;
            }
            case SH_NODE_BACKGROUND:
            case SH_NODE_BSDF_METALLIC:
            case SH_NODE_BSDF_DIFFUSE:
            case SH_NODE_BSDF_GLASS:
            case SH_NODE_BSDF_GLOSSY:
            case SH_NODE_BSDF_HAIR_PRINCIPLED:
            case SH_NODE_BSDF_HAIR:
            case SH_NODE_BSDF_PRINCIPLED:
            case SH_NODE_BSDF_RAY_PORTAL:
            case SH_NODE_BSDF_REFRACTION:
            case SH_NODE_BSDF_TOON:
            case SH_NODE_BSDF_TRANSLUCENT:
            case SH_NODE_BSDF_TRANSPARENT:
            case SH_NODE_BSDF_SHEEN:
            case SH_NODE_EEVEE_SPECULAR:
            case SH_NODE_EMISSION:
            case SH_NODE_HOLDOUT:
            case SH_NODE_PRINCIPLED_NPR:
            case SH_NODE_CUSTOM_NPR_SURFACE:
            case SH_NODE_NPR_SURFACE_DIFFUSION:
            case SH_NODE_LIGHT_ACCUMULATION:
            case SH_NODE_SUBSURFACE_SCATTERING:
            case SH_NODE_VOLUME_ABSORPTION:
            case SH_NODE_VOLUME_PRINCIPLED:
            case SH_NODE_VOLUME_SCATTER:
            case SH_NODE_VOLUME_COEFFICIENTS:
              fromsock = ntree_shader_node_find_input(fromnode, "Weight");
              if (fromsock != nullptr && fromsock->link) {
                ntree_weight_tree_merge_weight(ntree, fromnode, fromsock, &tonode, &tosock);
              }
              break;
            default:
              fromsock = sock.link->fromsock;
              break;
          }

          /* Manually add the link to the socket to avoid calling:
           * `BKE_ntree_update(G.main, oop)`. */
          fromsock->link = &bke::node_add_link(*ntree, *fromnode, *fromsock, *tonode, *tosock);
        }
      }
    }
  }
  for (DetachedOutputLink detached : detached_output_links) {
    bke::node_add_link(*ntree,
                       *detached.link->fromnode,
                       *detached.link->fromsock,
                       *output_node,
                       *detached.socket);
  }
  BKE_ntree_update_without_main(*ntree);
}

static bool closure_node_filter(const bNode *node)
{
  switch (node->type_legacy) {
    case SH_NODE_ADD_SHADER:
    case SH_NODE_MIX_SHADER:
    case SH_NODE_BACKGROUND:
    case SH_NODE_BSDF_METALLIC:
    case SH_NODE_BSDF_DIFFUSE:
    case SH_NODE_BSDF_GLASS:
    case SH_NODE_BSDF_GLOSSY:
    case SH_NODE_BSDF_HAIR_PRINCIPLED:
    case SH_NODE_BSDF_HAIR:
    case SH_NODE_BSDF_PRINCIPLED:
    case SH_NODE_BSDF_RAY_PORTAL:
    case SH_NODE_BSDF_REFRACTION:
    case SH_NODE_BSDF_TOON:
    case SH_NODE_BSDF_TRANSLUCENT:
    case SH_NODE_BSDF_TRANSPARENT:
    case SH_NODE_BSDF_SHEEN:
    case SH_NODE_EEVEE_SPECULAR:
    case SH_NODE_EMISSION:
    case SH_NODE_HOLDOUT:
    case SH_NODE_PRINCIPLED_NPR:
            case SH_NODE_CUSTOM_NPR_SURFACE:
    case SH_NODE_NPR_SURFACE_DIFFUSION:
    case SH_NODE_SUBSURFACE_SCATTERING:
    case SH_NODE_VOLUME_ABSORPTION:
    case SH_NODE_VOLUME_PRINCIPLED:
    case SH_NODE_VOLUME_SCATTER:
    case SH_NODE_VOLUME_COEFFICIENTS:
      return true;
    default:
      return false;
  }
}

/* Shader to rgba needs their associated closure duplicated and the weight tree generated for. */
static void ntree_shader_shader_to_rgba_branches(bNodeTree *ntree)
{
  Vector<bNode *> shader_to_rgba_nodes;
  for (bNode &node : ntree->nodes) {
    if (ELEM(node.type_legacy, SH_NODE_SHADERTORGB, SH_NODE_NPR_SURFACE_DIFFUSION)) {
      shader_to_rgba_nodes.append(&node);
    }
  }

  for (bNode *shader_to_rgba : shader_to_rgba_nodes) {
    bNodeSocket *closure_input = ntree_shader_node_input_get(shader_to_rgba, 0);
    if (closure_input->link == nullptr) {
      continue;
    }
    ntree_shader_copy_branch(ntree, shader_to_rgba, closure_node_filter);
    BKE_ntree_update_without_main(*ntree);

    ntree_shader_weight_tree_invert(ntree, shader_to_rgba);
  }
}

static bool npr_diffusion_input_has_shader_to_rgba(bNodeTree *ntree, bNode *diffusion)
{
  Set<bNode *> visited;
  Stack<bNode *> stack;
  Stack<bNode *> zone_stack;
  stack.push(diffusion);
  visited.add(diffusion);

  while (!stack.is_empty() || !zone_stack.is_empty()) {
    bNode *node = !stack.is_empty() ? stack.pop() : zone_stack.pop();

    if (node != diffusion && node->type_legacy == SH_NODE_SHADERTORGB) {
      return true;
    }

    for (bNodeSocket &sock : node->inputs) {
      bNodeLink *link = sock.link;
      if (link == nullptr) {
        continue;
      }
      if ((link->flag & NODE_LINK_VALID) == 0) {
        continue;
      }
      if (visited.add(link->fromnode)) {
        stack.push(link->fromnode);
      }
    }

    if (const bke::bNodeZoneType *zone_type = bke::zone_type_by_node_type(node->type_legacy)) {
      if (zone_type->output_type == node->type_legacy) {
        if (bNode *zone_input_node = zone_type->get_corresponding_input(*ntree, *node)) {
          if (visited.add(zone_input_node)) {
            zone_stack.push(zone_input_node);
          }
        }
      }
    }
  }
  return false;
}

static void iter_shader_to_rgba_depth_count(bNodeTree *ntree,
                                            bNode *node_start,
                                            int16_t &max_depth)
{
  struct StackNode {
    bNode *node;
    int16_t depth;
  };

  Stack<StackNode> stack;
  Stack<StackNode> zone_stack;
  stack.push({node_start, 0});

  while (!stack.is_empty() || !zone_stack.is_empty()) {
    StackNode s_node = !stack.is_empty() ? stack.pop() : zone_stack.pop();

    bNode *node = s_node.node;
    int16_t depth_level = s_node.depth;

    if (node->runtime->tmp_flag >= depth_level) {
      /* We already iterated this branch at this or a greater depth. */
      continue;
    }

    if (node->type_legacy == SH_NODE_SHADERTORGB) {
      depth_level += 2;
      max_depth = std::max(max_depth, depth_level);
    }
    else if (node->type_legacy == SH_NODE_NPR_SURFACE_DIFFUSION &&
             npr_diffusion_input_has_shader_to_rgba(ntree, node))
    {
      depth_level += 1;
      max_depth = std::max(max_depth, depth_level);
    }

    node->runtime->tmp_flag = std::max(node->runtime->tmp_flag, depth_level);

    for (bNodeSocket &sock : node->inputs) {
      bNodeLink *link = sock.link;
      if (link == nullptr) {
        continue;
      }
      if ((link->flag & NODE_LINK_VALID) == 0) {
        /* Skip links marked as cyclic. */
        continue;
      }
      stack.push({link->fromnode, depth_level});
    }

    /* Zone input nodes are linked to their corresponding zone output nodes, even if there is no
     * bNodeLink between them. */
    if (const bke::bNodeZoneType *zone_type = bke::zone_type_by_node_type(node->type_legacy)) {
      if (zone_type->output_type == node->type_legacy) {
        if (bNode *zone_input_node = zone_type->get_corresponding_input(*ntree, *node)) {
          zone_stack.push({zone_input_node, depth_level});
        }
      }
    }
  }
}

static void shader_node_disconnect_input(bNodeTree *ntree, bNode *node, int index)
{
  bNodeLink *link = ntree_shader_node_input_get(node, index)->link;
  if (link) {
    bke::node_remove_link(ntree, *link);
  }
}

static void shader_node_disconnect_inactive_mix_branch(bNodeTree *ntree,
                                                       bNode *node,
                                                       int factor_socket_index,
                                                       int a_socket_index,
                                                       int b_socket_index,
                                                       bool clamp_factor)
{
  bNodeSocket *factor_socket = ntree_shader_node_input_get(node, factor_socket_index);
  if (factor_socket->link == nullptr) {
    float factor = 0.5;

    if (factor_socket->type == SOCK_FLOAT) {
      factor = factor_socket->default_value_typed<bNodeSocketValueFloat>()->value;
      if (clamp_factor) {
        factor = clamp_f(factor, 0.0f, 1.0f);
      }
    }
    else if (factor_socket->type == SOCK_VECTOR) {
      const float *vfactor = factor_socket->default_value_typed<bNodeSocketValueVector>()->value;
      float vfactor_copy[3];
      for (int i = 0; i < 3; i++) {
        if (clamp_factor) {
          vfactor_copy[i] = clamp_f(vfactor[i], 0.0f, 1.0f);
        }
        else {
          vfactor_copy[i] = vfactor[i];
        }
      }
      if (vfactor_copy[0] == vfactor_copy[1] && vfactor_copy[0] == vfactor_copy[2]) {
        factor = vfactor_copy[0];
      }
    }

    if (factor == 1.0f && a_socket_index >= 0) {
      shader_node_disconnect_input(ntree, node, a_socket_index);
    }
    else if (factor == 0.0f && b_socket_index >= 0) {
      shader_node_disconnect_input(ntree, node, b_socket_index);
    }
  }
}

static void ntree_shader_disconnect_inactive_mix_branches(bNodeTree *ntree)
{
  for (bNode &node : ntree->nodes) {
    if (node.typeinfo->type_legacy == SH_NODE_MIX_SHADER) {
      shader_node_disconnect_inactive_mix_branch(ntree, &node, 0, 1, 2, true);
    }
    else if (node.typeinfo->type_legacy == SH_NODE_MIX) {
      const NodeShaderMix *storage = static_cast<NodeShaderMix *>(node.storage);
      if (storage->data_type == SOCK_FLOAT) {
        shader_node_disconnect_inactive_mix_branch(ntree, &node, 0, 2, 3, storage->clamp_factor);
        /* Disconnect links from data_type-specific sockets that are not currently in use */
        for (int i : {1, 4, 5, 6, 7}) {
          shader_node_disconnect_input(ntree, &node, i);
        }
      }
      else if (storage->data_type == SOCK_VECTOR) {
        int factor_socket = storage->factor_mode == NODE_MIX_MODE_UNIFORM ? 0 : 1;
        shader_node_disconnect_inactive_mix_branch(
            ntree, &node, factor_socket, 4, 5, storage->clamp_factor);
        /* Disconnect links from data_type-specific sockets that are not currently in use */
        int unused_factor_socket = factor_socket == 0 ? 1 : 0;
        for (int i : {unused_factor_socket, 2, 3, 6, 7}) {
          shader_node_disconnect_input(ntree, &node, i);
        }
      }
      else if (storage->data_type == SOCK_RGBA) {
        /* Branch A can't be optimized-out, since its alpha is always used regardless of factor */
        shader_node_disconnect_inactive_mix_branch(ntree, &node, 0, -1, 7, storage->clamp_factor);
        /* Disconnect links from data_type-specific sockets that are not currently in use */
        for (int i : {1, 2, 3, 4, 5}) {
          shader_node_disconnect_input(ntree, &node, i);
        }
      }
    }
  }
}

static bool ntree_branch_node_tag(bNode *fromnode, bNode *tonode, void * /*userdata*/)
{
  fromnode->runtime->tmp_flag = 1;
  tonode->runtime->tmp_flag = 1;
  return true;
}

/* Avoid adding more node execution when multiple outputs are present. */
/* NOTE(@fclem): This is also a workaround for the old EEVEE SSS implementation where only the
 * first executed SSS node gets a SSS profile. */
static void ntree_shader_pruned_unused(bNodeTree *ntree,
                                       bNode *output_node,
                                       bool keep_outline_control = true)
{
  ntree_shader_disconnect_inactive_mix_branches(ntree);

  bool changed = false;

  for (bNode &node : ntree->nodes) {
    node.runtime->tmp_flag = 0;
  }

  /* Avoid deleting the output node if it is the only node in the tree. */
  if (output_node) {
    output_node->runtime->tmp_flag = 1;
    bke::node_chain_iterator_backwards(ntree, output_node, ntree_branch_node_tag, nullptr, 0);
  }

  for (bNode &node : ntree->nodes) {
    if (node.type_legacy == SH_NODE_OUTPUT_AOV ||
        (keep_outline_control &&
         ELEM(node.type_legacy, SH_NODE_OUTLINE_CONTROL, SH_NODE_OUTPUT_GBUFFER)))
    {
      node.runtime->tmp_flag = 1;
      bke::node_chain_iterator_backwards(ntree, &node, ntree_branch_node_tag, nullptr, 0);
    }
  }

  for (bNode &node : ntree->nodes.items_mutable()) {
    if (node.runtime->tmp_flag == 0) {
      bke::node_unlink_node(*ntree, node);
      bke::node_free_node(ntree, node);
      changed = true;
    }
  }

  if (changed) {
    BKE_ntree_update_without_main(*ntree);
  }
}

bNodeTree *npr_tree_get(bNodeTree *ntree)
{
  if (ntree == nullptr) {
    return nullptr;
  }
  bNode *output = ntreeShaderOutputNode(ntree, SHD_OUTPUT_EEVEE);
  if (output == nullptr || output->id == nullptr || GS(output->id->name) != ID_NT) {
    return nullptr;
  }
  return reinterpret_cast<bNodeTree *>(output->id);
}

const bNode *ntreeShaderGBufferOutputNode(const bNodeTree *ntree)
{
  if (ntree == nullptr) {
    return nullptr;
  }
  const bNode *first = nullptr;
  for (const bNode &node : ntree->nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_GBUFFER) {
      continue;
    }
    if (node.flag & NODE_DO_OUTPUT) {
      return node.is_muted() ? nullptr : &node;
    }
    if (first == nullptr) {
      first = &node;
    }
  }
  return first && !first->is_muted() ? first : nullptr;
}

bool ntreeShaderGBufferInputHasSource(const bNodeSocket &input)
{
  /* A pass-through group can lead back to its own instance after popping its context. */
  if (input.owner_tree().has_available_link_cycle()) {
    return false;
  }
  const bNodeSocket *socket = &input;
  Vector<const bNode *> groups;
  while (socket && socket->is_available()) {
    const Span<const bNodeSocket *> origins = socket->logically_linked_sockets();
    if (origins.is_empty()) {
      /* A group default provides a value, unless its socket is optional. */
      return socket != &input && !(socket->flag & SOCK_HIDE_VALUE);
    }
    const bNodeSocket &origin = *origins.first();
    const bNode &node = origin.owner_node();
    if (node.is_group()) {
      const bNodeTree *group = reinterpret_cast<const bNodeTree *>(node.id);
      if (!group || ID_MISSING(&group->id) || groups.contains(&node)) {
        return false;
      }
      group->ensure_topology_cache();
      const bNode *output = group->group_output_node();
      if (!output || group->has_available_link_cycle()) {
        return false;
      }
      groups.append(&node);
      socket = output->input_by_identifier(UString(origin.identifier));
    }
    else if (node.is_group_input() && !groups.is_empty()) {
      socket = groups.pop_last()->input_by_identifier(UString(origin.identifier));
    }
    else {
      return !node.is_undefined();
    }
  }
  return false;
}

bool ntreeShaderGBufferOutputHasInputs(const bNode &node)
{
  if (node.custom1 != SHD_GBUFFER_MATERIAL || node.custom2 != SHD_GBUFFER_EXTERNAL_DISABLED) {
    return true;
  }
  node.owner_tree().ensure_topology_cache();
  for (const bNodeSocket *socket : node.input_sockets()) {
    if (!socket->is_available()) {
      continue;
    }
    if (ntreeShaderGBufferInputHasSource(*socket) ||
        (socket->identifier == "Coverage"_ustr &&
         socket->default_value_typed<bNodeSocketValueFloat>()->value < 0.5f))
    {
      return true;
    }
  }
  return false;
}

bNodeTree *npr_tree_get_from_mat(Material *material)
{
  if (material == nullptr) {
    return nullptr;
  }
  return npr_tree_get(material->nodetree);
}

static bNode *ntreeShaderNPROutputNode(bNodeTree *localtree)
{
  for (bNode &node : localtree->nodes) {
    if (node.type_legacy == SH_NODE_NPR_OUTPUT) {
      return &node;
    }
  }
  return nullptr;
}

static bNode *ntreeShaderFilterOutputNode(bNodeTree *localtree)
{
  bNode *output = nullptr;
  for (bNode &node : localtree->nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_FILTER) {
      continue;
    }
    if (output == nullptr) {
      output = &node;
    }
    else if ((node.flag & NODE_DO_OUTPUT) && !(output->flag & NODE_DO_OUTPUT)) {
      output = &node;
    }
  }
  return output;
}

static bNode *ntreeShaderOutlineShellOutputNode(bNodeTree *localtree)
{
  bNode *output = nullptr;
  for (bNode &node : localtree->nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_OUTLINE_SHELL || node.is_muted()) {
      continue;
    }
    if (output == nullptr) {
      output = &node;
    }
    else if ((node.flag & NODE_DO_OUTPUT) && !(output->flag & NODE_DO_OUTPUT)) {
      output = &node;
    }
  }
  return output;
}

const bNode *ntreeShaderRaySurfaceOutputNode(const bNodeTree *ntree)
{
  if (ntree == nullptr) {
    return nullptr;
  }
  const bNode *first = nullptr;
  for (const bNode &node : ntree->nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_RAY_SURFACE) {
      continue;
    }
    if (node.flag & NODE_DO_OUTPUT) {
      return node.is_muted() ? nullptr : &node;
    }
    if (first == nullptr && !node.is_muted()) {
      first = &node;
    }
  }
  return first;
}

static bNode *ntreeShaderEeveeLightShaderOutputNode(bNodeTree *localtree)
{
  bNode *output = nullptr;
  for (bNode &node : localtree->nodes) {
    if (node.type_legacy != SH_NODE_EEVEE_LIGHT_SHADER_OUTPUT) {
      continue;
    }
    if (output == nullptr) {
      output = &node;
    }
    else if ((node.flag & NODE_DO_OUTPUT) && !(output->flag & NODE_DO_OUTPUT)) {
      output = &node;
    }
  }
  return output;
}

static bool gpu_material_uses_filter_domain(GPUMaterial *mat)
{
  const Material *material = GPU_material_get_material(mat);
  return GPU_material_npr_capture_stage(mat) ||
         (material != nullptr && material->eevee_domain == MA_EEVEE_DOMAIN_FILTER);
}

static void ntree_exec_gpu_nodes_of_type(bNodeTreeExec *exec,
                                         GPUMaterial *mat,
                                         bNodeTree *tree,
                                         const short node_type,
                                         const int *depth = nullptr)
{
  for (bNode &node : tree->nodes) {
    if (node.type_legacy == node_type) {
      ntreeExecGPUNodes(exec, mat, &node, depth);
    }
  }
}

static void ntree_shader_to_rgba_depth_count_of_type(bNodeTree *tree,
                                                     const short node_type,
                                                     int16_t &max_depth)
{
  for (bNode &node : tree->nodes) {
    if (node.type_legacy == node_type) {
      iter_shader_to_rgba_depth_count(tree, &node, max_depth);
    }
  }
}

bNodeTree *ntreeGPUNPRNodes(bNodeTree *material_tree, GPUMaterial *mat,
                              nodes::InlineShaderNodeTreeParams &inline_params,
                              const nodes::npr::Plan *capture_plan)
{
  bNodeTree *npr_tree = npr_tree_get(material_tree);
  if (npr_tree == nullptr) {
    return nullptr;
  }

  bNodeTree *localtree = bke::node_tree_add_tree(nullptr, "NPRShaderTree Inlined", npr_tree->idname);
  inline_params.allow_preserving_repeat_zones = true;
  nodes::inline_shader_node_tree(*npr_tree, *localtree, inline_params);
  if (capture_plan && !capture_plan->steps.is_empty()) {
    nodes::npr::lower(*localtree, *capture_plan, 0);
    ntree_shader_pruned_unused(localtree, ntreeShaderNPROutputNode(localtree));
  }

  bNodeTreeExec *exec = ntreeShaderBeginExecTree(localtree);

  if (bNode *npr_output = ntreeShaderNPROutputNode(localtree)) {
    ntreeExecGPUNodes(exec, mat, npr_output);
  }
  ntree_exec_gpu_nodes_of_type(exec, mat, localtree, SH_NODE_OUTPUT_AOV);
  ntree_exec_gpu_nodes_of_type(exec, mat, localtree, SH_NODE_OUTLINE_CONTROL);

  ntreeShaderEndExecTree(exec);
  return localtree;
}

void ntreeGPULightShaderNodes(bNodeTree *localtree, GPUMaterial *mat)
{
  ntree_shader_unlink_script_nodes(localtree);
  bke::node_tree_runtime::materialize_shader_portals(*localtree);
  bNode *output = ntreeShaderEeveeLightShaderOutputNode(localtree);

  ntree_shader_pruned_unused(localtree, output);

  bNodeTreeExec *exec = ntreeShaderBeginExecTree(localtree);
  if (output != nullptr) {
    ntreeExecGPUNodes(exec, mat, output);
  }
  ntreeShaderEndExecTree(exec);
}

static void ntree_shader_setup_custom_lighting_zone(bNodeTree *ntree)
{
  /* Safeguard to not emit a LIGHT_ITER_INTERNAL_INPUT without a LIGHT_ITER_INTERNAL_OUTPUT raising
   * an assert in the shader dead code optimization. */
  bool has_light_accumulation = false;
  for (bNode &node : ntree->nodes) {
    if (node.type_legacy == SH_NODE_LIGHT_ACCUMULATION) {
      has_light_accumulation = true;
      break;
    }
  }

  if (!has_light_accumulation) {
    return;
  }

  bNode *zone_input = nullptr;
  bNode *zone_output = nullptr;

  auto ensure_nodes = [&]() {
    if (!zone_input) {
      zone_input = bke::node_add_static_node(nullptr, *ntree, SH_NODE_LIGHT_ITER_INTERNAL_INPUT);
      zone_output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_LIGHT_ITER_INTERNAL_OUTPUT);
      zone_input->custom3 = *reinterpret_cast<float *>(&zone_output->identifier);
    }
  };

  Map<bNodeSocket *, bNodeSocket *> accumulation_out_to_zone_out;

  for (bNode &node : ntree->nodes) {
    if (ELEM(node.type_legacy,
             SH_NODE_LIGHT_ACCUMULATION,
             SH_NODE_LIGHT_INFO,
             SH_NODE_LIGHT_EVALUATION,
             SH_NODE_SHADOW_RAYCAST) ||
        (node.type_legacy == SH_NODE_ATTRIBUTE &&
         static_cast<NodeShaderAttribute *>(node.storage)->type == SHD_ATTRIBUTE_LIGHT) ||
        (node.type_legacy == SH_NODE_VECT_TRANSFORM &&
         ELEM(SHD_VECT_TRANSFORM_SPACE_LIGHT,
              static_cast<NodeShaderVectTransform *>(node.storage)->convert_from,
              static_cast<NodeShaderVectTransform *>(node.storage)->convert_to)))
    {
      ensure_nodes();
      /* Connect LightIndex socket */
      bke::node_add_link(*ntree,
                         *zone_input,
                         *ntree_shader_node_output_get(zone_input, 0),
                         node,
                         *ntree_shader_node_find_input(&node, "LightIndex"));

      if (node.type_legacy == SH_NODE_LIGHT_ACCUMULATION) {
        /* Connect accumulation result to the zone output node.
         * Create one zone IO for each Light Accumulation node. */
        bke::node_add_static_socket(
            *ntree, *zone_input, SOCK_IN, SOCK_SHADER, PROP_NONE, "ShaderZoneIO", "ShaderZoneIO");
        bke::node_add_static_socket(
            *ntree, *zone_input, SOCK_OUT, SOCK_SHADER, PROP_NONE, "ShaderZoneIO", "ShaderZoneIO");
        bNodeSocket *socket_in = bke::node_add_static_socket(
            *ntree, *zone_output, SOCK_IN, SOCK_SHADER, PROP_NONE, "ShaderZoneIO", "ShaderZoneIO");
        bNodeSocket *socket_out = bke::node_add_static_socket(*ntree,
                                                              *zone_output,
                                                              SOCK_OUT,
                                                              SOCK_SHADER,
                                                              PROP_NONE,
                                                              "ShaderZoneIO",
                                                              "ShaderZoneIO");

        bNodeSocket &accumulation_out = *ntree_shader_node_output_get(&node, 0);
        bke::node_add_link(*ntree, node, accumulation_out, *zone_output, *socket_in);
        accumulation_out_to_zone_out.add(&accumulation_out, socket_out);
      }
    }
  }

  Vector<bNodeLink *> links_to_remove;
  for (bNodeLink &link : ntree->links) {
    if (link.fromnode->type_legacy == SH_NODE_LIGHT_ACCUMULATION &&
        link.tonode->type_legacy != SH_NODE_LIGHT_ITER_INTERNAL_OUTPUT)
    {
      bke::node_add_link(*ntree,
                         *zone_output,
                         *accumulation_out_to_zone_out.lookup(link.fromsock),
                         *link.tonode,
                         *link.tosock);
      links_to_remove.append(&link);
    }
  }

  for (bNodeLink *link : links_to_remove) {
    bke::node_remove_link(ntree, *link);
  }
}

bool ntreeGPUMaterialNodesPreprocess(bNodeTree *localtree, GPUMaterial *mat, bool use_ray_surface)
{
  const bool is_filter_material = gpu_material_uses_filter_domain(mat);
  const bool is_outline_shell = GPU_material_is_outline_shell(mat);

  ntree_shader_unlink_script_nodes(localtree);
  bke::node_tree_runtime::materialize_shader_portals(*localtree);
  bNode *output = is_outline_shell ? ntreeShaderOutlineShellOutputNode(localtree) :
                  GPU_material_npr_capture_stage(mat) ? ntreeShaderNPROutputNode(localtree) :
                  is_filter_material ? ntreeShaderFilterOutputNode(localtree) :
                                       ntreeShaderOutputNode(localtree, SHD_OUTPUT_EEVEE);

  /* Select exactly one closure graph before pruning the localized copy. Material shadow
   * replay can evaluate varying Alpha and tint at the actual ray hit. */
  bool has_ray_surface = false;
  if (!is_outline_shell && !GPU_material_npr_capture_stage(mat) && !is_filter_material) {
    bNode *ray_output = const_cast<bNode *>(ntreeShaderRaySurfaceOutputNode(localtree));
    bNodeSocket *ray_surface = ray_output ? ntree_shader_node_find_input(ray_output, "Surface") :
                                            nullptr;
    if (ray_surface && ray_surface->link) {
      has_ray_surface = !ray_surface->link->is_muted();
      if (use_ray_surface && has_ray_surface) {
        if (output && output->type_legacy == SH_NODE_OUTPUT_MATERIAL) {
          bNodeSocket *surface = ntree_shader_node_find_input(output, "Surface");
          if (surface->link) {
            bke::node_remove_link(localtree, *surface->link);
          }
          surface->link = ray_surface->link;
          surface->link->tonode = output;
          surface->link->tosock = surface;
          ray_surface->link = nullptr;
          BKE_ntree_update_tag_link_changed(localtree);
        }
        else if (output == nullptr) {
          output = ray_output;
        }
      }
      else {
        bke::node_remove_link(localtree, *ray_surface->link);
      }
    }
  }

  /* Prune before implicit casts update the localized tree. Otherwise unreachable GLSL Function
   * nodes have their declarations rebuilt and sources parsed for every material pass before
   * being removed. Keep the later prune to also remove branches disconnected by the casts. */
  ntree_shader_pruned_unused(localtree, output, !is_outline_shell);

  /* Tree is valid if it contains no undefined implicit socket type cast. */
  bool valid_tree = is_filter_material ? true : ntree_shader_implicit_closure_cast(localtree);

  if (valid_tree) {
    ntree_shader_pruned_unused(localtree, output, !is_outline_shell);
    if (!is_filter_material && (output != nullptr || ntreeShaderGBufferOutputNode(localtree))) {
      ntree_shader_shader_to_rgba_branches(localtree);
      if (!is_outline_shell && output != nullptr) {
        ntree_shader_weight_tree_invert(localtree, output);
      }
      ntree_shader_setup_custom_lighting_zone(localtree);
    }
  }
  return has_ray_surface;
}

void ntreeGPUMaterialNodes(bNodeTree *localtree, GPUMaterial *mat, const bool preprocessed)
{
  if (!preprocessed) {
    ntreeGPUMaterialNodesPreprocess(localtree, mat);
  }
  const bool is_filter_material = gpu_material_uses_filter_domain(mat);
  const bool is_outline_shell = GPU_material_is_outline_shell(mat);
  bNode *output = is_outline_shell ? ntreeShaderOutlineShellOutputNode(localtree) :
                  GPU_material_npr_capture_stage(mat) ? ntreeShaderNPROutputNode(localtree) :
                  is_filter_material ? ntreeShaderFilterOutputNode(localtree) :
                                       ntreeShaderOutputNode(localtree, SHD_OUTPUT_EEVEE);
  if (!is_outline_shell && !GPU_material_npr_capture_stage(mat) && !is_filter_material &&
      output == nullptr)
  {
    output = const_cast<bNode *>(ntreeShaderRaySurfaceOutputNode(localtree));
  }
  bNodeTreeExec *exec = ntreeShaderBeginExecTree(localtree);
  if (is_filter_material) {
    if (output != nullptr) {
      ntreeExecGPUNodes(exec, mat, output);
    }
    ntree_exec_gpu_nodes_of_type(exec, mat, localtree, SH_NODE_OUTLINE_CONTROL);
    ntreeShaderEndExecTree(exec);
    return;
  }
  /* Execute nodes ordered by the number of ShaderToRGB nodes found in their path,
   * so all closures can be properly evaluated. */
  int16_t max_depth = 0;
  for (bNode &node : localtree->nodes) {
    node.runtime->tmp_flag = -1;
  }
  if (output != nullptr) {
    iter_shader_to_rgba_depth_count(localtree, output, max_depth);
  }
  const bNode *gbuffer_output = !is_outline_shell ? ntreeShaderGBufferOutputNode(localtree) :
                                                    nullptr;
  if (gbuffer_output != nullptr) {
    iter_shader_to_rgba_depth_count(localtree, const_cast<bNode *>(gbuffer_output), max_depth);
  }
  ntree_shader_to_rgba_depth_count_of_type(localtree, SH_NODE_OUTPUT_AOV, max_depth);
  for (int depth = max_depth; depth >= 0; depth--) {
    ntreeExecGPUNodes(exec, mat, output, &depth);
    ntree_exec_gpu_nodes_of_type(exec, mat, localtree, SH_NODE_OUTPUT_AOV, &depth);
    if (gbuffer_output != nullptr) {
      ntreeExecGPUNodes(exec, mat, const_cast<bNode *>(gbuffer_output), &depth);
    }
  }
  if (!is_outline_shell) {
    ntree_exec_gpu_nodes_of_type(exec, mat, localtree, SH_NODE_OUTLINE_CONTROL);
  }
  ntreeShaderEndExecTree(exec);
}

bNodeTreeExec *ntreeShaderBeginExecTree_internal(bNodeExecContext *context,
                                                 bNodeTree *ntree,
                                                 bNodeInstanceKey parent_key)
{
  /* ensures only a single output node is enabled */
  bke::node_tree_set_output(*ntree);

  /* common base initialization */
  bNodeTreeExec *exec = ntree_exec_begin(context, ntree, parent_key);

  /* allocate the thread stack listbase array */
  exec->threadstack = MEM_new_array_zeroed<ListBaseT<bNodeThreadStack>>(BLENDER_MAX_THREADS,
                                                                        "thread stack array");

  for (bNode &node : exec->nodetree->nodes) {
    node.runtime->need_exec = 1;
  }

  return exec;
}

bNodeTreeExec *ntreeShaderBeginExecTree(bNodeTree *ntree)
{
  bNodeExecContext context;
  bNodeTreeExec *exec;

  /* XXX hack: prevent exec data from being generated twice.
   * this should be handled by the renderer!
   */
  if (ntree->runtime->execdata) {
    return ntree->runtime->execdata;
  }

  exec = ntreeShaderBeginExecTree_internal(&context, ntree, bke::NODE_INSTANCE_KEY_BASE);

  /* XXX: this should not be necessary, but is still used for compositor/shader/texture nodes,
   * which only store the `ntree` pointer. Should be fixed at some point!
   */
  ntree->runtime->execdata = exec;

  return exec;
}

void ntreeShaderEndExecTree_internal(bNodeTreeExec *exec)
{
  if (exec->threadstack) {
    for (int a = 0; a < BLENDER_MAX_THREADS; a++) {
      for (bNodeThreadStack &nts : exec->threadstack[a]) {
        if (nts.stack) {
          MEM_delete(nts.stack);
        }
      }
      BLI_freelistN(&exec->threadstack[a]);
    }

    MEM_delete(exec->threadstack);
    exec->threadstack = nullptr;
  }

  ntree_exec_end(exec);
}

void ntreeShaderEndExecTree(bNodeTreeExec *exec)
{
  if (exec) {
    /* exec may get freed, so assign ntree */
    bNodeTree *ntree = exec->nodetree;
    ntreeShaderEndExecTree_internal(exec);

    /* XXX: clear node-tree back-pointer to exec data,
     * same problem as noted in #ntreeBeginExecTree. */
    ntree->runtime->execdata = nullptr;
  }
}

}  // namespace blender
