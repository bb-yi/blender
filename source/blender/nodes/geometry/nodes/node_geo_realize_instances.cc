/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_geometry_util.hh"

#include "DNA_pointcloud_types.h"

#include "BKE_curves.hh"
#include "BKE_instances.hh"
#include "BKE_mesh.hh"
#include "BKE_modifier_memory_guard.hh"

#include "DEG_depsgraph_query.hh"

#include "GEO_realize_instances.hh"

#include "FN_multi_function_builder.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "NOD_rna_define.hh"

namespace blender::nodes::node_geo_realize_instances_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.use_custom_socket_order();
  b.allow_any_socket_order();
  b.add_input<decl::Geometry>("Geometry"_ustr)
      .description("Geometry whose instances are (partially) realized");
  b.add_output<decl::Geometry>("Geometry"_ustr).propagate_all_geometry().align_with_previous();
  b.add_input<decl::Bool>("Selection"_ustr)
      .default_value(true)
      .hide_value()
      .evaluated_geometry_field()
      .description("Which top-level instances to realize");
  b.add_input<decl::Bool>("Realize All"_ustr)
      .default_value(true)
      .evaluated_geometry_field()
      .description(
          "Realize all levels of nested instances for a top-level instances. Overrides the value "
          "of the Depth input");
  b.add_input<decl::Int>("Depth"_ustr)
      .default_value(0)
      .min(0)
      .evaluated_geometry_field()
      .description("Number of levels of nested instances to realize for each top-level instance");
  b.add_input<decl::Bool>("Preserve Normals"_ustr)
      .default_value(false)
      .description("Preserve the apparent face orientation of mirrored mesh instances");
}

static void node_layout_ex(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr, "realize_to_point_domain", UI_ITEM_NONE, std::nullopt, ICON_NONE);
}

static void node_geo_exec(GeoNodeExecParams params)
{
  GeometrySet geometry_set = params.extract_input<GeometrySet>("Geometry"_ustr);
  if (!geometry_set.has_instances()) {
    params.set_output("Geometry"_ustr, std::move(geometry_set));
    return;
  }

  GeometryComponentEditData::remember_deformed_positions_if_necessary(geometry_set);

  Field<bool> realize_all_field = params.extract_input<Field<bool>>("Realize All"_ustr);
  Field<int> depth_field = params.extract_input<Field<int>>("Depth"_ustr);
  const bNode &node = params.node();
  const bool realize_to_point_domain = node.custom1 & GEO_NODE_REALIZE_TO_POINT_DOMAIN;

  static auto depth_override = mf::build::SI2_SO<int, bool, int>(
      "depth_override", [](int depth, bool realize_all_field) {
        return realize_all_field ? geometry::VariedDepthOptions::MAX_DEPTH : std::max(depth, 0);
      });

  Field<int> depth_field_overridden(FieldOperation::from(
      depth_override, {std::move(depth_field), std::move(realize_all_field)}));

  Field<bool> selection_field = params.extract_input<Field<bool>>("Selection"_ustr);

  static auto selection_override = mf::build::SI2_SO<int, bool, bool>(
      "selection_override",
      [](int depth_override, bool selection) { return depth_override == 0 ? false : selection; });

  Field<bool> selection_field_overrided(FieldOperation::from(
      selection_override, {depth_field_overridden, std::move(selection_field)}));

  const bke::Instances &instances = *geometry_set.get_instances();
  const bke::InstancesFieldContext field_context(instances);
  fn::FieldEvaluator evaluator(field_context, instances.instances_num());

  const int evaluated_depth_index = evaluator.add(depth_field_overridden);
  evaluator.set_selection(selection_field_overrided);
  evaluator.evaluate();

  geometry::VariedDepthOptions varied_depth_option;
  varied_depth_option.depths = evaluator.get_evaluated<int>(evaluated_depth_index);
  varied_depth_option.selection = evaluator.get_evaluated_selection_as_mask();

  bke::ModifierMemoryGuardResult guard;
  {
    /* Recursively estimate total realized verts/points/corners across meshes, curves, pointclouds,
     * nested instances, and Collection/Object instance references up to each instance's depth. */
    struct GeomCounts {
      double verts = 0.0;
      double corners = 0.0;
    };
    constexpr double OVERFLOW_CAP = 1e12;
    auto estimate_gs = [&](const auto &self,
                           const bke::GeometrySet &gs,
                           int remaining_depth,
                           int guard_depth) -> GeomCounts {
      GeomCounts out;
      if (const Mesh *m = gs.get_mesh()) {
        out.verts += double(m->verts_num);
        out.corners += double(m->corners_num);
      }
      if (const Curves *c = gs.get_curves()) {
        out.verts += double(c->geometry.wrap().points_num());
      }
      if (const PointCloud *pc = gs.get_pointcloud()) {
        out.verts += double(pc->totpoint);
      }
      if ((remaining_depth == 0) ||
          (remaining_depth < 0 && remaining_depth != geometry::VariedDepthOptions::MAX_DEPTH) ||
          guard_depth <= 0)
      {
        return out;
      }
      if (const bke::Instances *sub_inst = gs.get_instances()) {
        const Span<bke::InstanceReference> srefs = sub_inst->references();
        const Span<int> shandles = sub_inst->reference_handles();
        Array<GeomCounts> ref_counts(srefs.size());
        Array<bool> ref_done(srefs.size(), false);
        const int next_depth = remaining_depth == geometry::VariedDepthOptions::MAX_DEPTH ?
                                   geometry::VariedDepthOptions::MAX_DEPTH :
                                   remaining_depth - 1;
        for (const int h : shandles) {
          if (h < 0 || h >= srefs.size()) {
            continue;
          }
          if (!ref_done[h]) {
            ref_done[h] = true;
            const bke::InstanceReference &r = srefs[h];
            if (r.type() == bke::InstanceReference::Type::GeometrySet) {
              ref_counts[h] = self(self, r.geometry_set(), next_depth, guard_depth - 1);
            }
            else if (r.type() != bke::InstanceReference::Type::None) {
              bke::GeometrySet tmp_gs;
              r.to_geometry_set(tmp_gs);
              ref_counts[h] = self(self, tmp_gs, next_depth, guard_depth - 1);
            }
          }
          out.verts += ref_counts[h].verts;
          out.corners += ref_counts[h].corners;
          if (out.verts > OVERFLOW_CAP || out.corners > OVERFLOW_CAP) {
            return out;
          }
        }
      }
      return out;
    };

    const Span<bke::InstanceReference> refs = instances.references();
    const Span<int> handles = instances.reference_handles();
    Map<std::pair<int, int>, GeomCounts> top_cache;
    double total_v = 0.0;
    double total_c = 0.0;
    varied_depth_option.selection.foreach_index([&](const int64_t i) {
      if (total_v > OVERFLOW_CAP || total_c > OVERFLOW_CAP) {
        return;
      }
      const int h = handles[i];
      if (h < 0 || h >= refs.size()) {
        return;
      }
      const int d_raw = varied_depth_option.depths[i];
      if (d_raw == 0 || (d_raw < 0 && d_raw != geometry::VariedDepthOptions::MAX_DEPTH)) {
        return;
      }
      const int eff_depth = (d_raw == geometry::VariedDepthOptions::MAX_DEPTH) ?
                                geometry::VariedDepthOptions::MAX_DEPTH :
                                std::min(d_raw - 1, 16);
      const GeomCounts &cnt = top_cache.lookup_or_add_cb({h, eff_depth}, [&]() {
        const bke::InstanceReference &ref = refs[h];
        if (ref.type() == bke::InstanceReference::Type::GeometrySet) {
          return estimate_gs(estimate_gs, ref.geometry_set(), eff_depth, 16);
        }
        if (ref.type() != bke::InstanceReference::Type::None) {
          bke::GeometrySet tmp_gs;
          ref.to_geometry_set(tmp_gs);
          return estimate_gs(estimate_gs, tmp_gs, eff_depth, 16);
        }
        return GeomCounts{};
      });
      total_v += cnt.verts;
      total_c += cnt.corners;
    });
    guard = bke::modifier_memory_guard_check("Realize Instances", total_v, total_c, 128.0, 32.0);
    if (!guard.fits) {
      bke::modifier_memory_guard_record_refusal(guard.error_message);
      if (const Depsgraph *dg = params.depsgraph(); dg != nullptr && DEG_get_mode(dg) == DAG_EVAL_RENDER) {
        bke::modifier_memory_guard_log_render_skip(
            params.self_object() ? params.self_object()->id.name + 2 : "<object>",
            "Realize Instances",
            guard.error_message);
      }
      params.error_message_add(NodeWarningType::Error, guard.error_message);
      params.set_output("Geometry"_ustr, std::move(geometry_set));
      return;
    }
  }

  geometry::RealizeInstancesOptions options;
  options.keep_original_ids = false;
  options.realize_instance_attributes = true;
  options.realize_to_point_domain = realize_to_point_domain;
  options.preserve_normals = params.extract_input<bool>("Preserve Normals"_ustr);
  const NodeAttributeFilter attribute_filter = params.get_attribute_filter("Geometry"_ustr);
  options.attribute_filter = attribute_filter;
  geometry::RealizeInstancesResult realize_result = geometry::realize_instances(
      geometry_set, options, varied_depth_option);
  for (const StringRef error : realize_result.errors) {
    params.error_message_add(NodeWarningType::Error, error);
  }
  realize_result.geometry.set_name(geometry_set.name());
  params.set_output("Geometry"_ustr, std::move(realize_result.geometry));
}

static void node_rna(StructRNA *srna)
{
  RNA_def_node_boolean(srna,
                       "realize_to_point_domain",
                       "Realize to Point Domain",
                       "Propagate instance attributes to the point domain rather than the curve "
                       "domain. This property exists for compatibility with 5.0 and earlier.",
                       NOD_inline_boolean_accessors(custom1, GEO_NODE_REALIZE_TO_POINT_DOMAIN));
}

static void node_register()
{
  static bke::bNodeType ntype;

  geo_node_type_base(&ntype, "GeometryNodeRealizeInstances"_ustr, GEO_NODE_REALIZE_INSTANCES);
  ntype.ui_name = "Realize Instances";
  ntype.ui_description = "Convert instances into real geometry data";
  ntype.enum_name_legacy = "REALIZE_INSTANCES";
  ntype.nclass = NODE_CLASS_GEOMETRY;
  ntype.declare = node_declare;
  ntype.draw_buttons_ex = node_layout_ex;
  ntype.geometry_node_execute = node_geo_exec;
  bke::node_register_type(ntype);
  node_rna(ntype.rna_ext.srna);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_geo_realize_instances_cc
