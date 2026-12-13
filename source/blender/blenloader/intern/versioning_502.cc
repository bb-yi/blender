/* SPDX-FileCopyrightText: 2025 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup blenloader
 */

#define DNA_DEPRECATED_ALLOW
#define DNA_GENFILE_VERSIONING_MACROS

#include <fmt/format.h>

#include "NOD_geometry_nodes_srna.hh"
#include "NOD_socket.hh"

#include "DNA_ID.h"
#include "DNA_genfile.h"
#include "DNA_light_types.h"
#include "DNA_brush_types.h"
#include "DNA_material_types.h"
#include "DNA_camera_types.h"
#include "DNA_curve_types.h"
#include "DNA_mesh_types.h"
#include "DNA_modifier_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_view3d_types.h"
#include "DNA_windowmanager_types.h"
#include "DNA_xr_types.h"

#include "BLI_listbase_iterator.hh"
#include "BLI_string.hh"
#include "BLI_string_utf8.hh"
#include "BLI_string_utils.hh"
#include "BLI_sys_types.hh"

#include "BKE_anim_visualization.h"
#include "BKE_animsys.hh"
#include "BKE_attribute.hh"
#include "BKE_colortools.hh"
#include "BKE_curves.hh"
#include "BKE_idprop.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_override.hh"
#include "BKE_main.hh"
#include "BKE_mesh_legacy_convert.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_report.hh"

#include "SEQ_effects.hh"
#include "SEQ_iterator.hh"
#include "SEQ_sequencer.hh"

#include "BLO_read_write.hh"
#include "readfile.hh"

#include "versioning_common.hh"

// #include "CLG_log.h"

namespace blender {

// static CLG_LogRef LOG = {"blend.doversion"};

static void version_geometry_nodes_properties(FileData &fd,
                                              Main &bmain,
                                              Object &object,
                                              NodesModifierData &nmd)
{
  const IDProperty *old_props = nmd.settings_legacy.properties;
  if (!old_props) {
    /* Versioning has already been done, this check makes the function idempotent. */
    return;
  }
  if (!nmd.node_group) {
    IDP_FreeProperty(nmd.settings_legacy.properties);
    nmd.settings_legacy.properties = nullptr;
    BLO_reportf_wrap(fd.reports,
                     RPT_WARNING,
                     "Modifier '%s' from Object '%s' is missing its Geometry Node Group, its "
                     "settings will be lost (reset to default).",
                     nmd.modifier.name,
                     BKE_id_name(object.id));
    return;
  }
  if (ID_MISSING(&nmd.node_group->id)) {
    /* Keeping the old idproperties is not an option, and not really useful, since if the
     * blend-file is saved in this current state, it won't be re-versioned here later anyway.
     *
     * Furthermore, the whole remaining part of the code expects this to be nullptr, and keeping it
     * at runtime actually causes weird issues in depsgraph nodes building phase.
     *
     * So all in all, it's simpler and safer to also just lose these values here - if file is not
     * saved in this state, next loading will do the versioning if the node-group is available
     * again, otherwise that data is lost.
     */
    IDP_FreeProperty(nmd.settings_legacy.properties);
    nmd.settings_legacy.properties = nullptr;
    BLO_reportf_wrap(
        fd.reports,
        RPT_WARNING,
        "Modifier '%s' from Object '%s' is using a missing linked Geometry Node Group, its "
        "settings will be lost (reset to default) if the file is saved in this state.",
        nmd.modifier.name,
        BKE_id_name(object.id));
    return;
  }
  const bNodeTree &ntree = *nmd.node_group;
  ntree.ensure_interface_cache();

  IDProperty *system_props = bke::idprop::create_group("NodesModifierProperties").release();

  IDProperty *inputs = bke::idprop::create_group("inputs").release();
  IDP_AddToGroup(system_props, inputs);

  const std::string inputs_path_prefix = fmt::format("modifiers[\"{}\"]",
                                                     BLI_str_escape(nmd.modifier.name));
  const DriverMap driver_map = BKE_animdata_build_driver_target_map(bmain);
  for (const bNodeTreeInterfaceSocket *input : ntree.interface_inputs()) {
    const StringRefNull identifier = input->identifier;
    IDProperty *old_value_prop = IDP_GetPropertyFromGroup(old_props, identifier);
    if (!old_value_prop) {
      continue;
    }

    IDProperty *group = bke::idprop::create_group(identifier).release();
    IDP_AddToGroup(inputs, group);

    if (input->flag & NODE_INTERFACE_SOCKET_LAYER_SELECTION) {
      IDP_AddToGroup(
          group, bke::idprop::create("type", int(nodes::GeometryNodesInputType::Layer)).release());
      const StringRefNull layer_name = [&]() {
        const IDProperty *layer_name = IDP_GetPropertyTypeFromGroup(
            old_props, identifier, IDP_STRING);
        if (layer_name) {
          return StringRefNull(IDP_string_get(layer_name));
        }
        return StringRefNull();
      }();
      IDP_AddToGroup(group, bke::idprop::create("layer_name", layer_name).release());
      continue;
    }

    IDProperty *new_value_prop = IDP_CopyProperty(old_value_prop);
    STRNCPY(new_value_prop->name, "value");
    IDP_AddToGroup(group, new_value_prop);

    const std::string old_value_path = fmt::format("[\"{}\"]", identifier);
    const std::string new_value_path = fmt::format(".properties.inputs.{}.value", identifier);
    BKE_animdata_fix_paths(object.id,
                           inputs_path_prefix,
                           old_value_path,
                           new_value_path,
                           /*verify_paths=*/false,
                           driver_map);

    if (IDOverrideLibrary *override_library = object.id.override_library) {
      for (IDOverrideLibraryProperty &prop : override_library->properties) {
        const StringRef path = prop.rna_path;
        const int64_t i = path.find(inputs_path_prefix);
        if (i == StringRef::not_found) {
          continue;
        }
        if (path.drop_known_prefix(inputs_path_prefix) != old_value_path) {
          continue;
        }
        MEM_delete(prop.rna_path);
        prop.rna_path = BLI_sprintfN("%s%s", inputs_path_prefix.c_str(), new_value_path.c_str());
      }
    }

    bool use_attribute = false;
    if (const IDProperty *use_attribute_prop = IDP_GetPropertyFromGroup(
            old_props, identifier + "_use_attribute"))
    {
      /* This property changed to an enum property and animation is not versioned. */
      if (use_attribute_prop->type == IDP_INT) {
        use_attribute = bool(IDP_int_get(use_attribute_prop));
      }
      else if (use_attribute_prop->type == IDP_BOOLEAN) {
        use_attribute = bool(IDP_bool_get(use_attribute_prop));
      }
    }

    const auto input_type = use_attribute ? nodes::GeometryNodesInputType::Attribute :
                                            nodes::GeometryNodesInputType::Value;
    IDP_AddToGroup(group, bke::idprop::create("type", int(input_type)).release());
    const StringRefNull attribute_name = [&]() {
      const IDProperty *attribute_name = IDP_GetPropertyTypeFromGroup(
          old_props, identifier + "_attribute_name", IDP_STRING);
      if (attribute_name) {
        return StringRefNull(IDP_string_get(attribute_name));
      }
      return StringRefNull();
    }();
    IDP_AddToGroup(group, bke::idprop::create("attribute_name", attribute_name).release());
  }

  IDProperty *outputs = bke::idprop::create_group("outputs").release();
  IDP_AddToGroup(system_props, outputs);
  for (const bNodeTreeInterfaceSocket *output : ntree.interface_outputs()) {
    const StringRef identifier = output->identifier;
    IDProperty *old_name_prop = IDP_GetPropertyTypeFromGroup(
        old_props, identifier + "_attribute_name", IDP_STRING);
    if (!old_name_prop) {
      continue;
    }
    IDProperty *group = bke::idprop::create_group(identifier).release();
    IDP_AddToGroup(outputs, group);

    IDProperty *new_value_prop = IDP_CopyProperty(old_name_prop);
    STRNCPY(new_value_prop->name, "attribute_name");
    IDP_AddToGroup(group, new_value_prop);
  }

  if (nmd.modifier.system_properties) {
    IDP_FreeProperty(nmd.modifier.system_properties);
  }
  nmd.modifier.system_properties = system_props;
  IDP_FreeProperty(nmd.settings_legacy.properties);
  nmd.settings_legacy.properties = nullptr;
}

static void sanitize_node_tree_interface_socket_identifiers(bNodeTree &node_tree)
{
  node_tree.ensure_interface_cache();
  Set<StringRef> all_identifiers;
  Map<std::string, StringRefNull> identifier_map;
  for (bNodeTreeInterfaceItem *item : node_tree.interface_items()) {
    if (item->item_type == NodeTreeInterfaceItemType::Panel) {
      continue;
    }
    auto &socket = *bke::node_interface::get_item_as<bNodeTreeInterfaceSocket>(item);
    /* Socket identifiers are required to be valid RNA identifiers and unique. */
    if (!RNA_validate_identifier(socket.identifier, true)) {
      std::string prev_identifier(socket.identifier);
      RNA_identifier_sanitize(socket.identifier, true);
      if (all_identifiers.contains(socket.identifier)) {
        std::string new_identifier = BLI_uniquename_cb(
            [&](StringRef name) { return all_identifiers.contains(name); },
            '_',
            socket.identifier);
        MEM_SAFE_DELETE(socket.identifier);
        socket.identifier = BLI_strdup(new_identifier.c_str());
      }
      identifier_map.add(std::move(prev_identifier), socket.identifier);
    }
    all_identifiers.add(socket.identifier);
  }

  /* Rename all the node socket identifiers that got changed in the interface. */
  if (!identifier_map.is_empty()) {
    for (bNode &node : node_tree.nodes) {
      if (!(node.is_group_input() || node.is_group_output())) {
        continue;
      }
      ListBaseT<bNodeSocket> sockets = node.is_group_output() ? node.inputs : node.outputs;
      for (bNodeSocket &socket : sockets) {
        if (identifier_map.contains(socket.identifier)) {
          version_node_socket_identifier_set(socket, identifier_map.lookup(socket.identifier));
        }
      }
    }
  }
}

/* Saving file extension is now a property of the File Output node. So inherit this
 * setting from the active scene to restore the old behavior.
 * Note: One limitation is that node groups containing file outputs that are not part of any
 * scene are not affected by versioning. */
static void do_version_file_output_use_file_extension_recursive(bNodeTree &node_tree,
                                                                const Scene &scene)
{
  for (bNode &node : node_tree.nodes) {
    if (node.type_legacy == CMP_NODE_OUTPUT_FILE) {
      NodeCompositorFileOutput *data = static_cast<NodeCompositorFileOutput *>(node.storage);
      data->use_file_extension = (scene.r.scemode & R_EXTENSION) != 0;
    }
    else if (node.type_legacy == NODE_GROUP) {
      bNodeTree *ngroup = id_cast<bNodeTree *>(node.id);
      if (ngroup) {
        do_version_file_output_use_file_extension_recursive(*ngroup, scene);
      }
    }
  }
}

static void version_clear_strip_linear_modifier_flag(Main &bmain)
{
  for (Scene &scene : bmain.scenes) {
    Editing *ed = seq::editing_get(&scene);
    if (ed != nullptr) {
      seq::foreach_strip(&ed->seqbase, [&](Strip *strip) {
        constexpr eStripFlag flag_linear_modifiers = eStripFlag(1 << 23);
        strip->flag &= ~flag_linear_modifiers;
        return true;
      });
    }
  }
}

static void version_text_strip_space_line(Main &bmain)
{
  for (Scene &scene : bmain.scenes) {
    Editing *ed = seq::editing_get(&scene);
    if (ed == nullptr) {
      continue;
    }

    seq::foreach_strip(&ed->seqbase, [&](Strip *strip) {
      if (strip->type == STRIP_TYPE_TEXT && strip->effectdata != nullptr) {
        TextVars *data = static_cast<TextVars *>(strip->effectdata);
        data->space_line = 1.0f;
      }
      return true;
    });
  }
}

static void version_compositor_effect_initialized(Main &bmain)
{
  /* A file with compositor effects that was saved, opened in
   * previous version and saved there, would have lost the
   * compositor effect data since earlier versions would not
   * write it. Ensure the effect data is not null. */
  for (Scene &scene : bmain.scenes) {
    if (scene.ed) {
      seq::foreach_strip(&scene.ed->seqbase, [&](Strip *strip) {
        if (strip->type == STRIP_TYPE_COMPOSITOR) {
          seq::effect_ensure_initialized(strip);
        }
        return true;
      });
    }
  }
}

static void version_text_strip_abs_space_line(Main &bmain)
{
  for (Scene &scene : bmain.scenes) {
    Editing *ed = seq::editing_get(&scene);
    if (ed == nullptr) {
      continue;
    }

    seq::foreach_strip(&ed->seqbase, [&](Strip *strip) {
      if (strip->type == STRIP_TYPE_TEXT && strip->effectdata != nullptr) {
        TextVars *data = static_cast<TextVars *>(strip->effectdata);
        data->abs_space_line = 60.0f;
        data->flag &= ~SEQ_TEXT_USE_ABSOLUTE_LINE_SPACING;
      }
      return true;
    });
  }
}

static void fix_single_point_curves_custom_knots(Main *bmain)
{
  /* Fix corrupted flagu/flagv values created by older versions of the Curve Pen tool.
   * The tool could create loose vertices with invalid flag values (e.g. -2), where
   * CU_NURB_CUSTOM was set alongside other flags and knotsu/knotsv was left null,
   * causing a crash when opening these files in newer versions. */
  for (Curve &cu : bmain->curves) {
    for (Nurb *nu = cu.nurb.first(); nu != nullptr; nu = nu->next) {
      if (nu->knotsu == nullptr && (nu->flagu & CU_NURB_CUSTOM)) {
        nu->flagu &= (CU_NURB_CYCLIC | CU_NURB_BEZIER | CU_NURB_ENDPOINT);
      }
      if (nu->knotsv == nullptr && (nu->flagv & CU_NURB_CUSTOM)) {
        nu->flagv &= (CU_NURB_CYCLIC | CU_NURB_BEZIER | CU_NURB_ENDPOINT);
      }
    }
  }
}

static void version_strip_modifier_show_preview_flag(Main &bmain)
{
  for (Scene &scene : bmain.scenes) {
    Editing *ed = seq::editing_get(&scene);
    if (ed == nullptr) {
      continue;
    }
    seq::foreach_strip(&ed->seqbase, [&](Strip *strip) {
      for (StripModifierData &smd : strip->modifiers) {
        if ((smd.flag & STRIP_MODIFIER_FLAG_MUTE) == 0) {
          smd.flag |= STRIP_MODIFIER_FLAG_SHOW_PREVIEW;
        }
      }
      return true;
    });
  }
}

static void version_scene_strip_view_layer_name(Main &bmain)
{
  for (const Scene &scene : bmain.scenes) {
    Editing *ed = seq::editing_get(&scene);
    if (ed == nullptr) {
      continue;
    }

    seq::foreach_strip(&ed->seqbase, [&](Strip *strip) {
      if (strip->type != STRIP_TYPE_SCENE || strip->scene == nullptr) {
        return true;
      }
      strip->scene_view_layer_name = BLI_strdup(BKE_view_layer_default_render(strip->scene)->name);
      return true;
    });
  }
}

/* Compositor node trees with an image input and an image output can likely be used as strip
 * modifiers. */
static void enable_compositor_nodes_is_strip_modifier(Main &bmain)
{
  for (bNodeTree &group : bmain.nodetrees) {
    if (group.type != NTREE_COMPOSIT) {
      continue;
    }
    bool has_image_input = false;
    bool has_image_output = false;
    group.tree_interface.foreach_item([&](const bNodeTreeInterfaceItem &item) {
      if (item.item_type != NodeTreeInterfaceItemType::Socket) {
        /* Continue. */
        return true;
      }
      const auto &socket = reinterpret_cast<const bNodeTreeInterfaceSocket &>(item);
      if (socket.flag & NODE_INTERFACE_SOCKET_INPUT) {
        has_image_input = has_image_input || STREQ(socket.socket_type, "NodeSocketColor");
        /* Continue. */
        return true;
      }
      if (socket.flag & NODE_INTERFACE_SOCKET_OUTPUT) {
        has_image_output = has_image_output || STREQ(socket.socket_type, "NodeSocketColor");
        /* Continue. */
        return true;
      }
      /* Break. */
      return false;
    });

    if (has_image_input && has_image_output) {
      if (!group.compositor_node_asset_traits) {
        group.compositor_node_asset_traits = MEM_new<CompositorNodeAssetTraits>(__func__);
      }
      group.compositor_node_asset_traits->flag |= COMPOSIT_NODE_ASSET_STRIP_MODIFIER;
      bke::node_update_asset_metadata(group);
    }
  }
}

static void versioning_replace_legacy_compositor_switch_node(bNodeTree *node_tree)
{
  version_node_input_socket_name(node_tree, CMP_NODE_SWITCH, "On", "True");
  version_node_input_socket_name(node_tree, CMP_NODE_SWITCH, "Off", "False");
  version_node_output_socket_name(node_tree, CMP_NODE_SWITCH, "Image", "Output");

  for (bNode &node : node_tree->nodes) {
    if (node.type_legacy == CMP_NODE_SWITCH) {
      node.type_legacy = GEO_NODE_SWITCH;
      NodeSwitch *storage = MEM_new<NodeSwitch>(__func__);
      storage->input_type = SOCK_RGBA;
      STRNCPY_UTF8(node.idname, "GeometryNodeSwitch");
      node.storage = storage;
    }
  }
}

static bNodeSocket &version_ensure_outline_control_float_input(bNodeTree &ntree,
                                                               bNode &node,
                                                               const UString identifier,
                                                               const float value,
                                                               const float min,
                                                               const float max)
{
  if (bNodeSocket *input = bke::node_find_socket(node, SOCK_IN, identifier)) {
    return *input;
  }

  bNodeSocket &input = version_node_add_socket(
      ntree, node, SOCK_IN, "NodeSocketFloat", identifier.c_str());
  bNodeSocketValueFloat *default_value = input.default_value_typed<bNodeSocketValueFloat>();
  default_value->value = value;
  default_value->min = min;
  default_value->max = max;
  return input;
}

static void version_replace_outline_control_width_variation(Main *bmain)
{
  FOREACH_NODETREE_BEGIN (bmain, ntree, id) {
    if (ntree->type != NTREE_SHADER) {
      continue;
    }
    for (bNode &node : ntree->nodes) {
      if (node.type_legacy != SH_NODE_OUTLINE_CONTROL &&
          !STREQ(node.idname, "ShaderNodeOutlineControl"))
      {
        continue;
      }

      if (bNodeSocket *width_variation_input = bke::node_find_socket(
              node, SOCK_IN, "Width Variation"_ustr))
      {
        bke::node_remove_socket(*ntree, node, *width_variation_input);
      }

      version_ensure_outline_control_float_input(
          *ntree, node, "Depth Threshold Range"_ustr, 0.0f, 0.0f, 1.0f);
      version_ensure_outline_control_float_input(
          *ntree, node, "Depth Edge Width"_ustr, 1.0f, 0.0f, 1.0f);
      version_ensure_outline_control_float_input(
          *ntree, node, "Normal Threshold Range"_ustr, 0.0f, 0.0f, 1.0f);
      version_ensure_outline_control_float_input(
          *ntree, node, "Normal Edge Width"_ustr, 1.0f, 0.0f, 1.0f);
      version_ensure_outline_control_float_input(
          *ntree, node, "ID Edge Width"_ustr, 1.0f, 0.0f, 1.0f);
    }
  }
  FOREACH_NODETREE_END;
}

static void version_npr_image_sample_offset_socket_identifier(Main *bmain)
{
  FOREACH_NODETREE_BEGIN (bmain, ntree, id) {
    if (ntree->type != NTREE_SHADER) {
      continue;
    }

    for (bNode &node : ntree->nodes) {
      if (node.type_legacy != SH_NODE_NPR_IMAGE_SAMPLE &&
          !STREQ(node.idname, "ShaderNodeNPR_ImageSample"))
      {
        continue;
      }

      for (bNodeSocket &socket : node.inputs) {
        if (STREQ(socket.identifier, "Offset")) {
          version_node_socket_identifier_set(socket, "Vector");
        }
      }
    }
  }
  FOREACH_NODETREE_END;
}

static void version_scene_time_shader_nodes(Main *bmain)
{
  FOREACH_NODETREE_BEGIN (bmain, ntree, id) {
    if (ntree->type != NTREE_SHADER) {
      continue;
    }

    bool has_scene_time_node = false;
    for (bNode &node : ntree->nodes) {
      const bool is_legacy_scene_time =
          node.type_legacy == SH_NODE_NPR_SCENE_TIME ||
          STR_ELEM(node.idname, "ShaderNodeSceneTime", "Undefined[ShaderNodeSceneTime]");
      const bool is_scene_time = node.type_legacy == GEO_NODE_INPUT_SCENE_TIME ||
                                 STREQ(node.idname, "GeometryNodeInputSceneTime");
      if (is_legacy_scene_time) {
        STRNCPY(node.idname, "GeometryNodeInputSceneTime");
        node.type_legacy = GEO_NODE_INPUT_SCENE_TIME;
        has_scene_time_node = true;
      }
      else if (is_scene_time) {
        has_scene_time_node = true;
      }
    }

    if (!has_scene_time_node) {
      continue;
    }

    /* The legacy shader node may have no registered type after the custom node is removed. */
    bke::node_tree_set_type(*ntree);
    for (bNode &node : ntree->nodes) {
      if (node.type_legacy == GEO_NODE_INPUT_SCENE_TIME &&
          STREQ(node.idname, "GeometryNodeInputSceneTime"))
      {
        node_verify_sockets(bmain, ntree, &node, false);
      }
    }
  }
  FOREACH_NODETREE_END;
}

void do_versions_after_linking_502(FileData *fd, Main *bmain)
{
  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 2)) {
    for (Scene &scene : bmain->scenes) {
      bNodeTree *node_tree = version_get_scene_compositor_node_tree(bmain, &scene);
      if (node_tree == nullptr) {
        continue;
      }
      do_version_file_output_use_file_extension_recursive(*node_tree, scene);
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 16)) {
    for (Object &object : bmain->objects) {
      for (ModifierData &md : object.modifiers) {
        if (md.type == eModifierType_Nodes) {
          version_geometry_nodes_properties(
              *fd, *bmain, object, reinterpret_cast<NodesModifierData &>(md));
        }
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 27)) {
    version_scene_strip_view_layer_name(*bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 36)) {
    /* Shift animation data to accommodate the new thin wall input. */
    version_node_socket_index_animdata(bmain, NTREE_SHADER, SH_NODE_BSDF_PRINCIPLED, 5, 1, 31);
  }

  /* Official 44/45 files already have valid camera-space paths. Only the NPR fork reused
   * those subversions before importing this migration; its files contain use_outline. */
  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 44) ||
      (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 46) &&
       DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "char", "use_outline")))
  {
    /* We have to remove the invalid motion paths. Re-baking into clip space on file load would be
     * very expensive. */
    for (Object &object : bmain->objects) {
      if (object.mpath && (object.avs.path_bakeflag & MOTIONPATH_BAKE_CAMERA_SPACE)) {
        bke::motionpath::free(object.mpath);
        object.mpath = nullptr;
        object.avs.path_bakeflag &= ~MOTIONPATH_BAKE_HAS_PATHS;
      }
      if (object.pose && (object.pose->avs.path_bakeflag & MOTIONPATH_BAKE_CAMERA_SPACE)) {
        for (bPoseChannel &pose_bone : object.pose->chanbase) {
          if (pose_bone.mpath) {
            bke::motionpath::free(pose_bone.mpath);
            pose_bone.mpath = nullptr;
          }
        }
        object.pose->avs.path_bakeflag &= ~MOTIONPATH_BAKE_HAS_PATHS;
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 47)) {
    version_scene_time_shader_nodes(bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 50) ||
      !DNA_struct_member_exists(fd->filesdna, "LightShaderParameter", "float", "range_max"))
  {
    for (Light &light : bmain->lights) {
      for (LightShaderParameter &parameter : light.shader_parameters) {
        parameter.range_min = 0.0f;
        parameter.range_max = 1.0f;
        parameter.use_hard_limits = 0;
        parameter.subtype = 0;
        parameter.description[0] = '\0';
      }
    }
    FOREACH_NODETREE_BEGIN (bmain, node_tree, id) {
      for (bNode &node : node_tree->nodes) {
        if (node.type_legacy != SH_NODE_NPR_LIGHT_INFO || !node.storage) {
          continue;
        }
        auto &storage = *static_cast<NodeShaderLightInfo *>(node.storage);
        storage.has_legacy_layout = 1;
        /* Basic sockets were unavailable in legacy Parameter mode. Keep their dormant wires,
         * but do not unexpectedly activate them when both groups become visible. */
        if (node.custom1 == 1) {
          for (bNodeLink &link : node_tree->links) {
            if (link.fromnode == &node && link.fromsock &&
                ELEM(StringRef(link.fromsock->identifier), "Color", "Power", "Type", "Position",
                     "Direction", "Radius", "Spot Size", "Sun Angle", "Visible"))
            {
              link.flag |= NODE_LINK_MUTED;
            }
          }
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  /**
   * Always bump subversion in BKE_blender_version.h when adding versioning
   * code here, and wrap it inside a MAIN_VERSION_FILE_ATLEAST check.
   *
   * \note Keep this message at the bottom of the function.
   */
}

static void version_solid_color_width_height_defaults(Main &bmain)
{
  for (Scene &scene : bmain.scenes) {
    Editing *ed = seq::editing_get(&scene);
    if (ed == nullptr) {
      continue;
    }
    seq::foreach_strip(&ed->seqbase, [&](Strip *strip) {
      if (strip->type == STRIP_TYPE_COLOR && strip->effectdata != nullptr) {
        SolidColorVars *data = static_cast<SolidColorVars *>(strip->effectdata);
        data->width = scene.r.xsch;
        data->height = scene.r.ysch;
      }
      return true;
    });
  }
}

void blo_do_versions_502(FileData *fd, Library * /*lib*/, Main *bmain)
{
  if (DNA_struct_member_exists(fd->filesdna, "RaytraceEEVEE", "int", "denoise_backend")) {
    /* Nuru stores percentages in this field; native Eevee stores a downscale divisor.
     * Identify the foreign layout, not the file version shared by unrelated Blender forks.
     * The native grid cannot represent 75%; choose 50% without raising the saved ray budget. */
    for (Scene &scene : bmain->scenes) {
      int &scale = scene.eevee.ray_tracing_options.resolution_scale;
      switch (scale) {
        case 100:
          scale = 1;
          break;
        case 75:
        case 50:
          scale = 2;
          break;
        case 25:
          scale = 4;
          break;
      }
    }
  }

  if (!DNA_struct_member_exists(fd->filesdna, "RaytraceEEVEE", "int", "gi_spatial_samples")) {
    /* Preserve the earlier port's fixed ray budget. New scenes use Nuru's 16-sample default. */
    for (Scene &scene : bmain->scenes) {
      scene.eevee.ray_tracing_options.gi_spatial_samples = RAYTRACE_EEVEE_GI_SPATIAL_8;
    }
  }

  /* Presence checking also covers files from the parallel NPR feature branches. Keep the old
   * ray-tracing method, enable flag and indirect intensity exactly as saved. */
  if (!DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "int", "hardware_raytracing_features")) {
    const SceneEEVEE defaults;
    for (Scene &scene : bmain->scenes) {
      scene.eevee.hardware_raytracing_features = defaults.hardware_raytracing_features;
      scene.eevee.ray_tracing_reflection_bounces = defaults.ray_tracing_reflection_bounces;
      scene.eevee.ray_tracing_refraction_bounces = defaults.ray_tracing_refraction_bounces;
      scene.eevee.hardware_raytracing_shadow_samples = defaults.hardware_raytracing_shadow_samples;
      scene.eevee.hardware_raytracing_shadow_color_intensity =
          defaults.hardware_raytracing_shadow_color_intensity;
      scene.eevee.hardware_raytracing_shadow_transparency =
          defaults.hardware_raytracing_shadow_transparency;
    }
  }

  if (!DNA_struct_member_exists(
          fd->filesdna, "SceneEEVEE", "int", "hardware_raytracing_secondary_gi_samples"))
  {
    const SceneEEVEE defaults;
    for (Scene &scene : bmain->scenes) {
      scene.eevee.hardware_raytracing_secondary_gi_samples =
          defaults.hardware_raytracing_secondary_gi_samples;
      scene.eevee.hardware_raytracing_features &= ~RAYTRACE_EEVEE_HARDWARE_SECONDARY_GI;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 503, 0)) {
    if (DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "char", "use_outline")) {
      /* Official 5.3 assigned the old NPR outline and outliner bits new meanings. */
      const auto migrate_shading = [](View3DShading &shading) {
        if (shading.render_pass == (1 << 22)) {
          shading.render_pass = EEVEE_RENDER_PASS_OUTLINE;
        }
      };
      for (Scene &scene : bmain->scenes) {
        migrate_shading(scene.display.shading);
        for (ViewLayer &view_layer : scene.view_layers) {
          if (int(view_layer.eevee.render_passes) & (1 << 22)) {
            view_layer.eevee.render_passes = eViewLayerEEVEEPassType(
                (int(view_layer.eevee.render_passes) & ~(1 << 22)) | EEVEE_RENDER_PASS_OUTLINE);
          }
          if (int(view_layer.eevee.render_passes) & (1 << 23)) {
            view_layer.eevee.render_passes = eViewLayerEEVEEPassType(
                (int(view_layer.eevee.render_passes) & ~(1 << 23)) | EEVEE_RENDER_PASS_PRE_FX);
          }
        }
      }
      for (wmWindowManager &wm : bmain->wm) {
        migrate_shading(wm.xr.session_settings.shading);
      }
      for (bScreen &screen : bmain->screens) {
        for (ScrArea &area : screen.areabase) {
          for (SpaceLink &space : area.spacedata) {
            if (space.spacetype == SPACE_VIEW3D) {
              View3D &view = reinterpret_cast<View3D &>(space);
              migrate_shading(view.shading);
            }
            else if (space.spacetype == SPACE_OUTLINER) {
              SpaceOutliner &outliner = reinterpret_cast<SpaceOutliner &>(space);
              if (outliner.filter & (1 << 21)) {
                outliner.filter = eSpaceOutliner_Filter(
                    (outliner.filter & ~(1 << 21)) | SO_FILTER_NO_POSE_BONES);
              }
            }
          }
        }
      }
    }
    /* The NPR fork used shader node codes later allocated by official 5.3.
     * Match stable idnames, not colliding numeric codes, including linked node groups. */
    FOREACH_NODETREE_BEGIN (bmain, node_tree, id) {
      for (bNode &node : node_tree->nodes) {
        if (STREQ(node.idname, "ShaderNodeLightInfo")) {
          STRNCPY(node.idname, "ShaderNodeNPRLightInfo");
          node.type_legacy = SH_NODE_NPR_LIGHT_INFO;
        }
        else if (STREQ(node.idname, "ShaderNodeNPR_Input")) {
          node.type_legacy = SH_NODE_NPR_INPUT;
        }
        else if (STREQ(node.idname, "ShaderNodeNPR_Output")) {
          node.type_legacy = SH_NODE_NPR_OUTPUT;
        }
        else if (STREQ(node.idname, "ShaderNodeNPR_Refraction")) {
          node.type_legacy = SH_NODE_NPR_REFRACTION;
        }
        else if (STREQ(node.idname, "ShaderNodeNPR_ImageSample")) {
          node.type_legacy = SH_NODE_NPR_IMAGE_SAMPLE;
        }
        else if (STREQ(node.idname, "ShaderNodeInputAOV")) {
          node.type_legacy = SH_NODE_INPUT_AOV;
        }
        else if (STREQ(node.idname, "ShaderNodeRenderTexture")) {
          node.type_legacy = SH_NODE_RENDER_TEXTURE;
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 1)) {
    for (Scene &scene : bmain->scenes) {
      scene.r.mode |= R_SAVE_OUTPUT;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 4)) {
    for (Brush &brush : bmain->brushes) {
      if (brush.gpencil_settings != nullptr) {
        brush.blend = 0;
      }
    }
  }
  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 5)) {
    FOREACH_NODETREE_BEGIN (bmain, node_tree, id_owner) {
      for (bNode &node : node_tree->nodes) {
        if (node.type_legacy == FN_NODE_INPUT_VECTOR) {
          auto &data = *static_cast<NodeInputVector *>(node.storage);
          data.vector[3] = 0.0f;
          data.dimensions = 3;
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 6)) {
    for (Scene &scene : bmain->scenes) {
      SequencerToolSettings *sequencer_tool_settings = seq::tool_settings_ensure(&scene);
      sequencer_tool_settings->snap_flag |= SEQ_SNAP_TO_ALL_CHANNEL_STRIPS;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 7)) {
    for (Scene &scene : bmain->scenes) {
      scene.r.anisotropic_filter = 2;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 9)) {
    for (Mesh &mesh : bmain->meshes) {
      bke::mesh_freestyle_marks_to_generic(mesh);
    }
  }

  /* Convert H.264 codec value for older files (2.79), see #155775. */
  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 10)) {
    for (Scene &scene : bmain->scenes) {
      if (scene.r.ffcodecdata.codec == 28) {
        scene.r.ffcodecdata.codec = 27;
      }
    }
  }

  /* Disable "unified" flags for Grease Pencil Draw mode. */
  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 11)) {
    for (Scene &scene : bmain->scenes) {
      if (scene.toolsettings->gp_paint) {
        UnifiedPaintSettings &settings =
            scene.toolsettings->gp_paint->paint.unified_paint_settings;
        settings.flag &= ~(UNIFIED_PAINT_SIZE_DEPRECATED | UNIFIED_PAINT_ALPHA_DEPRECATED |
                           UNIFIED_PAINT_COLOR_DEPRECATED);
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 12)) {
    for (bScreen &screen : bmain->screens) {
      for (ScrArea &area : screen.areabase) {
        for (SpaceLink &space : area.spacedata) {
          if (space.spacetype == SPACE_NODE) {
            SpaceNode *space_node = reinterpret_cast<SpaceNode *>(&space);
            space_node->overlay.flag |= SN_OVERLAY_SHOW_RENDER_REGION;
            space_node->overlay.passepartout_alpha = 0.5f;
          }
        }
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 13)) {
    version_clear_strip_linear_modifier_flag(*bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 14)) {
    fix_single_point_curves_custom_knots(bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 15)) {
    for (Scene &scene : bmain->scenes) {
      scene.r.scemode |= R_USE_TEXTURE_CACHE;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 16)) {
    for (Brush &brush : bmain->brushes) {
      if (brush.gpencil_settings != nullptr) {
        brush.gpencil_settings->curve_type = CURVE_TYPE_POLY;
        brush.gpencil_settings->conversion_threshold = 0.001f;
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 17)) {
    for (Material &materials : bmain->materials) {
      if (materials.gp_style != nullptr) {
        materials.gp_style->placement_mode = GP_MATERIAL_PLACEMENT_COUNT;
        materials.gp_style->placement_count = 1;
        materials.gp_style->placement_density = 10.0f;
        materials.gp_style->placement_radius_spacing = 100.0f;
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 18)) {
    for (Scene &scene : bmain->scenes) {
      if (scene.toolsettings->sculpt) {
        Sculpt &sculpt = *scene.toolsettings->sculpt;
        MeshAutomaskingSettings *settings = MEM_new<MeshAutomaskingSettings>(__func__);
        settings->flags = eAutomasking_flag(sculpt.automasking_flags);
        settings->boundary_edges_propagation_steps =
            sculpt.automasking_boundary_edges_propagation_steps;
        settings->cavity_blur_steps = sculpt.automasking_cavity_blur_steps;
        settings->cavity_factor = sculpt.automasking_cavity_factor;
        settings->start_normal_limit = sculpt.automasking_start_normal_limit;
        settings->start_normal_falloff = sculpt.automasking_start_normal_falloff;
        settings->view_normal_limit = sculpt.automasking_view_normal_limit;
        settings->view_normal_falloff = sculpt.automasking_view_normal_falloff;
        settings->cavity_curve = BKE_curvemapping_copy(sculpt.automasking_cavity_curve);
        settings->cavity_curve_op = BKE_curvemapping_copy(sculpt.automasking_cavity_curve_op);

        scene.toolsettings->sculpt->paint.mesh_automasking_settings = settings;
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 19)) {
    for (bNodeTree &tree : bmain->nodetrees) {
      sanitize_node_tree_interface_socket_identifiers(tree);
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 20)) {
    for (Brush &brush : bmain->brushes) {
      if (brush.ob_mode != OB_MODE_SCULPT) {
        continue;
      }

      brush.mesh_automasking_settings = MEM_new<MeshAutomaskingSettings>(__func__);
      brush.mesh_automasking_settings->flags = eAutomasking_flag(brush.automasking_flags);
      brush.mesh_automasking_settings->boundary_edges_propagation_steps =
          brush.automasking_boundary_edges_propagation_steps;
      brush.mesh_automasking_settings->cavity_blur_steps = brush.automasking_cavity_blur_steps;
      brush.mesh_automasking_settings->cavity_factor = brush.automasking_cavity_factor;
      brush.mesh_automasking_settings->start_normal_falloff =
          brush.automasking_start_normal_falloff;
      brush.mesh_automasking_settings->start_normal_limit = brush.automasking_start_normal_limit;
      brush.mesh_automasking_settings->view_normal_falloff = brush.automasking_view_normal_falloff;
      brush.mesh_automasking_settings->view_normal_limit = brush.automasking_view_normal_limit;
      brush.mesh_automasking_settings->cavity_curve = BKE_curvemapping_copy(
          brush.automasking_cavity_curve);
      brush.mesh_automasking_settings->cavity_curve_op = nullptr;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 21)) {
    for (Material &materials : bmain->materials) {
      if (materials.gp_style != nullptr) {
        materials.gp_style->random_size_factor = 0.0f;
        materials.gp_style->random_strength_factor = 0.0f;
        materials.gp_style->random_rotation_factor = 0.0f;
        materials.gp_style->random_hue_factor = 0.0f;
        materials.gp_style->random_saturation_factor = 0.0f;
        materials.gp_style->random_value_factor = 0.0f;
        materials.gp_style->random_noise_scale = 1.0f;
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 22)) {
    version_strip_modifier_show_preview_flag(*bmain);
  }

  /* The ID member of the Viewer node is no longer initialized to the Viewer Image, so clear that
   * member. */
  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 23)) {
    FOREACH_NODETREE_BEGIN (bmain, node_tree, id) {
      if (node_tree->type == NTREE_COMPOSIT) {
        for (bNode &node : node_tree->nodes) {
          if (node.type_legacy == CMP_NODE_VIEWER) {
            node.id = nullptr;
          }
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 24)) {
    FOREACH_NODETREE_BEGIN (bmain, node_tree, id) {
      if (node_tree->type == NTREE_SHADER) {
        for (bNode &node : node_tree->nodes) {
          if (node.type_legacy == SH_NODE_RAYCAST && node.storage == nullptr) {
            node.storage = MEM_new<NodeShaderRaycast>(__func__);
          }
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 25)) {
    for (bScreen &screen : bmain->screens) {
      for (ScrArea &area : screen.areabase) {
        for (SpaceLink &space : area.spacedata) {
          if (space.spacetype == SPACE_OUTLINER) {
            SpaceOutliner *space_outliner = reinterpret_cast<SpaceOutliner *>(&space);
            space_outliner->flag |= SO_SCROLL_TO_ACTIVE;
          }
        }
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 26)) {
    FOREACH_NODETREE_BEGIN (bmain, tree, id) {
      if (tree->type != NTREE_GEOMETRY) {
        continue;
      }
      for (bNode &node : tree->nodes) {
        switch (node.type_legacy) {
          case FN_NODE_COMPARE:
          case FN_NODE_RANDOM_VALUE: {
            version_socket_identifier_suffixes_for_dynamic_types(node.inputs, "_");
            version_socket_identifier_suffixes_for_dynamic_types(node.outputs, "_");
            break;
          }
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 28)) {
    version_text_strip_space_line(*bmain);
    version_compositor_effect_initialized(*bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 29)) {
    for (bScreen &screen : bmain->screens) {
      for (ScrArea &area : screen.areabase) {
        for (SpaceLink &sl : area.spacedata) {
          if (sl.spacetype != SPACE_SEQ) {
            continue;
          }
          ListBaseT<ARegion> *regionbase = (&sl == area.spacedata.first_) ? &area.regionbase :
                                                                            &sl.regionbase;
          ARegion *scrubbing_region = do_versions_add_region_if_not_found(
              regionbase, RGN_TYPE_SCRUBBING, "Scrubbing Region", RGN_TYPE_FOOTER);
          if (scrubbing_region) {
            scrubbing_region->alignment = RGN_ALIGN_BOTTOM | RGN_STACK_ON_PREV |
                                          RGN_ALIGN_HIDE_WITH_PREV;
          }
        }
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 30)) {
    enable_compositor_nodes_is_strip_modifier(*bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 31)) {
    for (Mesh &mesh : bmain->meshes) {
      if (mesh.attributes().contains(".uv_seam")) {
        mesh.attributes_for_write().rename(".uv_seam", "uv_seam");
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 34)) {
    FOREACH_NODETREE_BEGIN (bmain, ntree, id) {
      if (ntree->type == NTREE_COMPOSIT) {
        versioning_replace_legacy_compositor_switch_node(ntree);
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 35)) {
    for (Object &object : bmain->objects) {
      object.parent_bone_head_tail_factor = 1.0;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 37)) {
    version_text_strip_abs_space_line(*bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 38)) {
    for (Brush &brush : bmain->brushes) {
      if (brush.gpencil_settings != nullptr) {
        brush.gpencil_settings->fill_gap_factor = 0.4f;
        brush.gpencil_settings->flag |= GP_BRUSH_FILL_INTERNAL_GAPS;
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 39)) {
    for (bScreen &screen : bmain->screens) {
      for (ScrArea &area : screen.areabase) {
        for (SpaceLink &sl : area.spacedata) {
          if (sl.spacetype == SPACE_SEQ) {
            SpaceSeq *sseq = reinterpret_cast<SpaceSeq *>(&sl);
            sseq->preview_overlay.flag |= SEQ_PREVIEW_SHOW_COMPOSITION_GUIDES;
            float default_col[4] = {0.5f, 0.5f, 0.5f, 1.0f};
            copy_v4_v4(sseq->preview_overlay.composition_guide_color, default_col);
          }
        }
      }
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 40)) {
    for (wmWindowManager &wm : bmain->wm) {
      wm.xr.session_settings.viewfinder_enabled = false;
      wm.xr.session_settings.viewfinder_crosshair_enabled = true;

      wm.xr.session_settings.viewfinder_hand = XR_VIEWFINDER_HAND_RIGHT;
      wm.xr.session_settings.viewfinder_scale = 1.0f;

      wm.xr.session_settings.viewfinder_passepartout_overscan = 0.5f;
      wm.xr.session_settings.viewfinder_passepartout_opacity = 0.5f;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 41)) {
    version_solid_color_width_height_defaults(*bmain);
  }

  /* Fix the fact that previously, making a linked data local and/or clearing a liboverride would
   * not properly flag some sub-data like modifiers or constraints as local. The official and NPR
   * branches both used subversion 43, so run both migrations under a new merged subversion. */
  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 45)) {
    for (ID &id : MainAllIDsIterator{*bmain}) {
      if (!ID_IS_LINKED(&id) && !ID_IS_OVERRIDE_LIBRARY(&id)) {
        BKE_lib_override_flag_subdata_local(id);
      }
    }
    version_replace_outline_control_width_variation(bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 46)) {
    version_npr_image_sample_offset_socket_identifier(bmain);
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 48) ||
      !DNA_struct_exists(fd->filesdna, "NodeShaderLightInfo"))
  {
    FOREACH_NODETREE_BEGIN (bmain, node_tree, id) {
      for (bNode &node : node_tree->nodes) {
        if (STREQ(node.idname, "ShaderNodeNPRLightInfo") && !node.storage) {
          node.storage = MEM_new<NodeShaderLightInfo>(__func__);
          node.custom1 = 0;
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "int", "volumetric_method")) {
    const SceneEEVEE defaults{};
    for (Scene &scene : bmain->scenes) {
      scene.eevee.volumetric_method = defaults.volumetric_method;
      scene.eevee.volumetric_multiple_scattering = defaults.volumetric_multiple_scattering;
      scene.eevee.use_volumetric_detail = defaults.use_volumetric_detail;
      scene.eevee.volumetric_detail_scale = defaults.volumetric_detail_scale;
    }
  }

  /* DLSS first shipped on a branch: main's 502.50 files do not contain these
   * fields, while DLSS 502.49 files already contain user settings. File version
   * alone cannot distinguish them. Initialize only absent data, once before linking. */
  if (!DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "float", "dlss5_intensity")) {
    for (Scene &scene : bmain->scenes) {
      scene.eevee.dlss5_intensity = 1.0f;
      scene.eevee.dlss5_local_tone_strength = 1.0f;
      scene.eevee.dlss5_local_structure_strength = 1.0f;
      scene.eevee.dlss5_skin_structure_strength = -1.0f;
      scene.eevee.dlss5_mode = SCE_EEVEE_DLSS5_OFF;
      scene.eevee.dlss5_use_auto_mask = false;
      scene.eevee.dlss5_ui_correction = false;
      scene.eevee.dlss5_render_scale = 1;
    }
  }
  if (!DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "char", "dlss5_style")) {
    for (Scene &scene : bmain->scenes) {
      scene.eevee.dlss5_style = 2;
    }
  }

  if (!DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "float", "dlss_sr_render_percentage")) {
    for (Scene &scene : bmain->scenes) {
      scene.eevee.dlss_sr_viewport_percentage = 80.0f;
      scene.eevee.dlss_sr_render_percentage = 80.0f;
    }
  }

  if (!DNA_struct_member_exists(fd->filesdna, "SceneEEVEE", "char", "dlss5_mask_aov[64]")) {
    for (Scene &scene : bmain->scenes) {
      scene.eevee.dlss_sr_viewport_quality = SCE_EEVEE_DLSS_SR_OFF;
      scene.eevee.dlss_sr_render_quality = SCE_EEVEE_DLSS_SR_OFF;
      scene.eevee.dlss5_mask_aov[0] = '\0';
      scene.eevee.dlss5_mask_invert = false;
      scene.eevee.dlss5_mask_aov_output = false;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 52) ||
      !DNA_struct_member_exists(
          fd->filesdna, "Material", "char", "outline_shell_cull_method"))
  {
    for (Material &material : bmain->materials) {
      material.outline_shell_render_method = MA_OUTLINE_SHELL_DEFERRED;
      material.outline_shell_cull_method = MA_SURFACE_CULL_FRONT;
      material.outline_shell_ztest_mode = MA_ZTEST_LESS_EQUAL;
      material.outline_shell_depth_write = true;
      material.outline_shell_flag = 0;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 54) ||
      !DNA_struct_member_exists(
          fd->filesdna, "Material", "float", "outline_shell_alpha_threshold"))
  {
    for (Material &material : bmain->materials) {
      material.outline_shell_transparency_method = MA_OUTLINE_SHELL_DITHERED;
      material.outline_shell_alpha_threshold = 0.5f;
    }
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 55)) {
    FOREACH_NODETREE_BEGIN (bmain, ntree, id) {
      for (bNode &node : ntree->nodes) {
        if (!STREQ(node.idname, "EeveeFilterGraphNodeFilterMaterial") || !node.storage) {
          continue;
        }
        auto &data = *static_cast<NodeEeveeFilterGraphFilterMaterial *>(node.storage);
        const float scale = data.resolution_scale;
        data.resolution_scale = scale <= 0.07f ? 0.0625f :
                                scale <= 0.14f ? 0.125f :
                                scale <= 0.30f ? 0.25f :
                                scale <= 0.75f ? 0.5f :
                                                 1.0f;
        data.resolution_basis = 0;
        data.resolution_input = data.items_num ? data.items[0].identifier : 0;
        data.resolution_width = data.resolution_height = 256;
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 502, 56)) {
    FOREACH_NODETREE_BEGIN (bmain, ntree, id) {
      for (bNode &node : ntree->nodes) {
        if (STREQ(node.idname, "NodeCombineBundle") && node.storage) {
          auto &storage = *static_cast<NodeCombineBundle *>(node.storage);
          for (int i = 0; i < storage.items_num; i++) {
            storage.items[i].vector_socket_dimensions = 3;
          }
        }
        if (STREQ(node.idname, "NodeSeparateBundle") && node.storage) {
          auto &storage = *static_cast<NodeSeparateBundle *>(node.storage);
          for (int i = 0; i < storage.items_num; i++) {
            storage.items[i].vector_socket_dimensions = 3;
          }
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  if (!MAIN_VERSION_FILE_ATLEAST(bmain, 503, 32)) {
    /* Replace the old selected Result in place so all links keep their original meaning. */
    static const char *output_names[] = {"Is Outline Shell",
                                         "Is Shadow Pass",
                                         "Is Render Texture Capture",
                                         "Is Probe Capture",
                                         "Is Image Render",
                                         "Is Color Bake",
                                         "Is Viewport",
                                         "Is Depth Prepass",
                                         "Is Deferred",
                                         "Is Forward",
                                         "Is NPR Evaluation",
                                         "Is Filter Pass",
                                         "Is World",
                                         "Is Vertex Evaluation",
                                         "Is Fragment Evaluation",
                                         "Is Volume Evaluation",
                                         "Is Sphere Probe Capture",
                                         "Is Planar Probe Capture",
                                         "Is Irradiance Capture",
                                         "Is Pre-FX Render",
                                         "Is Playback",
                                         "Is Navigating"};
    FOREACH_NODETREE_BEGIN (bmain, ntree, id) {
      for (bNode &node : ntree->nodes) {
        if (!STREQ(node.idname, "ShaderNodeDrawInfo")) {
          continue;
        }
        for (bNodeSocket &socket : node.outputs) {
          if (STREQ(socket.identifier, "Result")) {
            const int query = (node.custom1 >= 0 && node.custom1 <= SHD_DRAW_INFO_NAVIGATING) ?
                                  node.custom1 :
                                  SHD_DRAW_INFO_OUTLINE_SHELL;
            version_node_socket_identifier_set(socket, output_names[query]);
            STRNCPY_UTF8(socket.name, output_names[query]);
          }
        }
      }
    }
    FOREACH_NODETREE_END;
  }

  /**
   * Always bump subversion in BKE_blender_version.h when adding versioning
   * code here, and wrap it inside a MAIN_VERSION_FILE_ATLEAST check.
   *
   * \note Keep this message at the bottom of the function.
   */
}

}  // namespace blender
