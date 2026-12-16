/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DNA_layer_types.h"
#include "DNA_node_types.h"

#include "BKE_node.hh"

#include "NOD_socket_items.hh"

struct BlendDataReader;
struct BlendWriter;
struct Material;
struct Scene;
struct StructRNA;

namespace blender {
struct bContext;
struct Main;
struct PointerRNA;
}  // namespace blender

namespace blender::nodes {

/* Non-native sources have no View Layer pass bit. Keep existing Image socket identifiers. */
constexpr int filter_geometry_line = -1;
constexpr int filter_combined = -2;
constexpr int filter_split_first = -3;
struct FilterChannel {
  const char *panel;
  const char *name;
  int source;

  /* Stage Output stores its explicit overrides in custom2, independent of display order.
   * Named AOVs have a separate output node, leaving their bit for Geometry Lines. */
  constexpr uint16_t override_bit() const
  {
    if (source == filter_geometry_line) {
      return 1u << VIEW_LAYER_NATIVE_POSTFX_SOURCE_AOV;
    }
    return source >= 0 ? 1u << source : 0;
  }
};
inline constexpr FilterChannel filter_channels[] = {
    {"Common", "Color Image", filter_combined},
    {"Lighting", "Diffuse Color", VIEW_LAYER_NATIVE_POSTFX_SOURCE_DIFFUSE_COLOR},
    {"Lighting", "Diffuse Light", VIEW_LAYER_NATIVE_POSTFX_SOURCE_DIFFUSE_LIGHT},
    {"Lighting", "Specular Color", VIEW_LAYER_NATIVE_POSTFX_SOURCE_SPECULAR_COLOR},
    {"Lighting", "Specular Light", VIEW_LAYER_NATIVE_POSTFX_SOURCE_SPECULAR_LIGHT},
    {"Lighting", "Emission", VIEW_LAYER_NATIVE_POSTFX_SOURCE_EMISSION},
    {"Lighting", "Shadow", VIEW_LAYER_NATIVE_POSTFX_SOURCE_SHADOW},
    {"Lighting", "AO", VIEW_LAYER_NATIVE_POSTFX_SOURCE_AO},
    {"Split Lighting", "Diffuse Direct", filter_split_first},
    {"Split Lighting", "Diffuse Indirect", filter_split_first - 1},
    {"Split Lighting", "Specular Direct", filter_split_first - 2},
    {"Split Lighting", "Specular Indirect", filter_split_first - 3},
    {"Geometry", "Depth Image", VIEW_LAYER_NATIVE_POSTFX_SOURCE_DEPTH},
    {"Geometry", "Normal Image", VIEW_LAYER_NATIVE_POSTFX_SOURCE_NORMAL},
    {"Geometry", "Position Image", VIEW_LAYER_NATIVE_POSTFX_SOURCE_POSITION},
    {"Geometry", "Vector", VIEW_LAYER_NATIVE_POSTFX_SOURCE_VECTOR},
    {"Other", "Environment", VIEW_LAYER_NATIVE_POSTFX_SOURCE_ENVIRONMENT},
    {"Other", "Volume Light", VIEW_LAYER_NATIVE_POSTFX_SOURCE_VOLUME_LIGHT},
    {"Other", "Transparent", VIEW_LAYER_NATIVE_POSTFX_SOURCE_TRANSPARENT},
    {"Other", "Outline", VIEW_LAYER_NATIVE_POSTFX_SOURCE_OUTLINE},
    {"Other", "Geometry Line Image", filter_geometry_line},
};

inline uint16_t filter_channel_bit(const StringRef name)
{
  for (const FilterChannel &channel : filter_channels) {
    if (name == channel.name) {
      return channel.override_bit();
    }
  }
  return 0;
}

bool filter_stage_set_channel(Main &bmain, bNodeTree &tree, bNode &node, StringRef name, bool enabled);
void filter_stage_channel_menu(bContext *C,
                               const bNode &node,
                               const bNodeLink *link,
                               const bNodeSocket *previous_input);

enum class FilterGraphOperation {
  None,
  Blur,
  DilateErode,
  Extend,
  Warp,
  Gradient,
  BilateralBlur,
  StructureTensor,
  Kuwahara,
  DirectionalBlur,
};

struct FilterGraphOperationInfo {
  FilterGraphOperation operation;
  const char *idname;
  const char *name;
  const char *description;
};

inline constexpr FilterGraphOperationInfo filter_graph_operations[] = {
    {FilterGraphOperation::Blur,
     "EeveeFilterGraphNodeBlur",
     "Blur",
     "Blur with a separable Gaussian or box kernel"},
    {FilterGraphOperation::DilateErode,
     "EeveeFilterGraphNodeDilateErode",
     "Dilate / Erode",
     "Expand positive distances or shrink negative distances using a circular mask kernel"},
    {FilterGraphOperation::Extend,
     "EeveeFilterGraphNodeExtend",
     "Extend",
     "Carry colors or data from the closest masked boundary up to the specified distance"},
    {FilterGraphOperation::Warp,
     "EeveeFilterGraphNodeWarp",
     "Warp",
     "Sample the image using a displacement field or absolute UV coordinates"},
    {FilterGraphOperation::Gradient,
     "EeveeFilterGraphNodeGradient",
     "Gradient",
     "Measure horizontal and vertical changes and their magnitude in source pixels"},
    {FilterGraphOperation::BilateralBlur,
     "EeveeFilterGraphNodeBilateralBlur",
     "Bilateral Blur",
     "Smooth pixels while preserving edges in the image or a separate guide"},
    {FilterGraphOperation::StructureTensor,
     "EeveeFilterGraphNodeStructureTensor",
     "Structure Tensor",
     "Estimate local stroke direction and coherence from color variation"},
    {FilterGraphOperation::Kuwahara,
     "EeveeFilterGraphNodeKuwahara",
     "Kuwahara",
     "Smooth color regions with a classic or anisotropic Kuwahara filter"},
    {FilterGraphOperation::DirectionalBlur,
     "EeveeFilterGraphNodeDirectionalBlur",
     "Directional Blur",
     "Blur along a constant direction or a per-pixel vector field"},
};

inline FilterGraphOperation filter_graph_operation(const bNode &node)
{
  for (const auto &info : filter_graph_operations) {
    if (StringRef(node.idname) == info.idname) {
      return info.operation;
    }
  }
  return FilterGraphOperation::None;
}

constexpr int eevee_filter_graph_input_cap = 32;
constexpr int eevee_filter_graph_output_cap = 32;
/** Create Image and Filter Pass share custom2 for the format and sampling semantics. */
constexpr int filter_graph_format_mask = 0x7;
constexpr int filter_graph_data = 1 << 3;
constexpr StringRefNull eevee_filter_graph_tree_idname = "EeveeFilterGraphNodeTree";

struct FilterGraphSocketItemsAccessorBase : public socket_items::SocketItemsAccessorDefaults {
  using ItemT = NodeEeveeFilterGraphSocketItem;
  static constexpr bool has_type = false;
  static constexpr bool has_name = true;

  static void copy_item(const ItemT &src, ItemT &dst);
  static void destruct_item(ItemT *item);
  static char **get_name(ItemT &item);
  static socket_items::SocketItemsRef<ItemT> get_items_from_node(bNode &node);
  static void init_with_name(bNode &node, ItemT &item, const char *name);
  static std::string socket_identifier_for_item(const ItemT &item);
  static void blend_write_item(BlendWriter *writer, const ItemT &item);
  static void blend_read_data_item(BlendDataReader *reader, ItemT &item);
};

/** Infer the socket type when dragging a link onto either end of a Pass Input interface. */
struct FilterGraphExtendItemsAccessor : public FilterGraphSocketItemsAccessorBase {
  static constexpr bool has_type = true;
  static bool supports_socket_type(const eNodeSocketDatatype type, const int /*tree_type*/)
  {
    return ELEM(type, SOCK_IMAGE, SOCK_FLOAT, SOCK_INT, SOCK_BOOLEAN, SOCK_VECTOR, SOCK_RGBA);
  }
  static void init_with_socket_type_and_name(bNode &node,
                                             ItemT &item,
                                             const eNodeSocketDatatype type,
                                             const char *name)
  {
    item.input_kind = type == SOCK_IMAGE ? 0 : int(type) + 1;
    init_with_name(node, item, name);
  }
};

struct ShaderFilterGraphInputItemsAccessor : public FilterGraphSocketItemsAccessorBase {
  static StructRNA **item_srna;
  static constexpr bool has_post_item_change = true;
  static constexpr StringRefNull node_idname = "ShaderNodeFilterGraphInput";
  struct operator_idnames {
    static constexpr StringRefNull add_item = "NODE_OT_shader_filter_graph_input_item_add";
    static constexpr StringRefNull remove_item = "NODE_OT_shader_filter_graph_input_item_remove";
    static constexpr StringRefNull move_item = "NODE_OT_shader_filter_graph_input_item_move";
  };
  struct ui_idnames {
    static constexpr StringRefNull list = "DATA_UL_shader_filter_graph_inputs";
  };
  struct rna_names {
    static constexpr StringRefNull items = "interface_items";
    static constexpr StringRefNull active_index = "active_index";
  };

  static socket_items::SocketItemsRef<ItemT> get_items_from_node(bNode &node);
  static void post_item_change(bContext *C, PointerRNA node_ptr);
  static void post_item_change(Main &bmain, bNodeTree &ntree, bNode &node);
};

struct ShaderFilterOutputItemsAccessor : public FilterGraphSocketItemsAccessorBase {
  static StructRNA **item_srna;
  static constexpr bool has_post_item_change = true;
  static constexpr StringRefNull node_idname = "ShaderNodeOutputFilter";
  struct operator_idnames {
    static constexpr StringRefNull add_item = "NODE_OT_shader_filter_output_item_add";
    static constexpr StringRefNull remove_item = "NODE_OT_shader_filter_output_item_remove";
    static constexpr StringRefNull move_item = "NODE_OT_shader_filter_output_item_move";
  };
  struct ui_idnames {
    static constexpr StringRefNull list = "DATA_UL_shader_filter_outputs";
  };
  struct rna_names {
    static constexpr StringRefNull items = "interface_items";
    static constexpr StringRefNull active_index = "active_index";
  };

  static socket_items::SocketItemsRef<ItemT> get_items_from_node(bNode &node);
  static void post_item_change(bContext *C, PointerRNA node_ptr);
  static void post_item_change(Main &bmain, bNodeTree &ntree, bNode &node);
};

struct EeveeFilterGraphMaterialItemsAccessor : public FilterGraphSocketItemsAccessorBase {
  static StructRNA **item_srna;
  static constexpr bool has_post_item_change = true;
  static constexpr StringRefNull node_idname = "EeveeFilterGraphNodeFilterMaterial";
  struct operator_idnames {
    static constexpr StringRefNull add_item = "NODE_OT_eevee_filter_graph_material_input_add";
    static constexpr StringRefNull remove_item = "NODE_OT_eevee_filter_graph_material_input_remove";
    static constexpr StringRefNull move_item = "NODE_OT_eevee_filter_graph_material_input_move";
    static constexpr StringRefNull sync_interface =
        "NODE_OT_eevee_filter_graph_material_sync_interface";
  };
  struct ui_idnames {
    static constexpr StringRefNull list = "DATA_UL_eevee_filter_graph_material_inputs";
  };
  struct rna_names {
    static constexpr StringRefNull items = "input_items";
    static constexpr StringRefNull active_index = "active_index";
  };

  static socket_items::SocketItemsRef<ItemT> get_items_from_node(bNode &node);
  static void post_item_change(bContext *C, PointerRNA node_ptr);
  static void post_item_change(Main &bmain, bNodeTree &ntree, bNode &node);
};

void register_node_tree_type_eevee_filter_graph();
void register_node_type_eevee_filter_graph_scene_color();
void register_node_type_eevee_filter_graph_aov_input();
void register_node_type_eevee_filter_graph_filter_material();
void register_node_type_eevee_filter_graph_stage_output();
void register_node_type_eevee_filter_graph_aov_output();

void filter_graph_stage_output_activate(bNodeTree &ntree, bNode &node);
void filter_graph_stage_outputs_ensure(bNodeTree &ntree);
void filter_graph_tag_tree_changed(Main &bmain, bNodeTree &ntree);
bool filter_graph_filter_pass_has_pass_input(const bNode &node);
void filter_graph_filter_pass_material_changed(Main &bmain, bNodeTree &ntree, bNode &node);
void filter_graph_filter_pass_interface_changed(Main &bmain, bNodeTree &ntree, bNode &node);
void filter_graph_pass_input_interface_changed(Main &bmain, bNodeTree &ntree, bNode &node);
void filter_graph_filter_output_interface_changed(Main &bmain, bNodeTree &ntree, bNode &node);
NodeShaderFilterOutput *ensure_shader_filter_output_storage(bNode &node);
bool filter_graph_sync_material_interface_to_filter_pass(Main &bmain, bNodeTree &ntree, bNode &node);
bool filter_graph_sync_filter_pass_interface_from_material_storage(bNodeTree &ntree, bNode &node);
void filter_graph_sync_filter_pass_interfaces_from_materials(bNodeTree &ntree);
bool filter_graph_sync_legacy_filter_materials(Main &bmain,
                                               Scene &scene,
                                               bool clear_legacy_materials);

}  // namespace blender::nodes
