/* SPDX-FileCopyrightText: 2016 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 */

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <variant>

#include "CLG_log.h"

#include "BLI_enum_flags.hh"
#include "BLI_function_ref.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_sys_types.hh"
#include "BLI_task.hh"
#include "BLI_task_c.hh"
#include "BLI_threads.hh"

#include "BLF_api.hh"

#include "BLT_translation.hh"

#include "BKE_camera.h"
#include "BKE_collection.hh"
#include "BKE_compositor.hh"
#include "BKE_context.hh"
#include "BKE_curve.hh"
#include "BKE_curves.h"
#include "BKE_duplilist.hh"
#include "BKE_editmesh.hh"
#include "BKE_geometry_set_instances.hh"
#include "BKE_global.hh"
#include "BKE_grease_pencil.h"
#include "BKE_idprop.hh"
#include "BKE_lattice.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mball.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_wrapper.hh"
#include "BKE_modifier.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_particle.h"
#include "BKE_pointcache.h"
#include "BKE_pointcloud.hh"
#include "BKE_scene.hh"
#include "BKE_screen.hh"
#include "BKE_subdiv_modifier.hh"
#include "BKE_volume.hh"

#include "DNA_camera_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_userdef_types.h"
#include "DNA_view3d_types.h"
#include "DNA_world_types.h"

#include "ED_gpencil_legacy.hh"
#include "ED_screen.hh"
#include "ED_space_api.hh"
#include "ED_view3d.hh"

#include "GPU_capabilities.hh"
#include "GPU_framebuffer.hh"
#include "GPU_immediate.hh"
#include "GPU_matrix.hh"
#include "GPU_platform.hh"
#include "GPU_shader_shared.hh"
#include "GPU_state.hh"
#include "GPU_uniform_buffer.hh"
#include "GPU_viewport.hh"

#include "UI_resources.hh"
#include "UI_view2d.hh"

#include "WM_api.hh"
#include "WM_toolsystem.hh"

#include "DRW_render.hh"
#include "draw_cache.hh"
#include "draw_color_management.hh"
#include "draw_common_c.hh"
#include "draw_context_private.hh"
#include "draw_handle.hh"
#include "draw_manager_text.hh"
#include "draw_resource.hh"
#include "draw_shader.hh"
#include "draw_subdivision.hh"
#include "draw_view_c.hh"
#include "draw_view_data.hh"

/* only for callbacks */
#include "draw_cache_impl.hh"

#include "engines/compositor/compositor_engine.h"
#include "engines/eevee/eevee_engine.h"
#include "engines/external/external_engine.h"
#include "engines/gpencil/gpencil_engine.hh"
#include "engines/image/image_engine.h"
#include "engines/overlay/overlay_engine.h"
#include "engines/select/select_engine.hh"
#include "engines/workbench/workbench_engine.h"

#include "GPU_context.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "BLI_time.hh"

#include "DRW_select_buffer.hh"
#include "render_types.h"

namespace blender {

thread_local DRWContext *DRWContext::g_context = nullptr;

DRWContext::DRWContext(Mode mode_,
                       Depsgraph *depsgraph,
                       const int2 size,
                       const bContext *C,
                       ARegion *region,
                       View3D *v3d)
    : mode(mode_)
{
  BLI_assert(size.x > 0 && size.y > 0);

  this->size = float2(size);
  this->inv_size = 1.0f / this->size;

  this->depsgraph = depsgraph;
  this->scene = DEG_get_evaluated_scene(depsgraph);
  this->view_layer = DEG_get_evaluated_view_layer(depsgraph);

  this->evil_C = C;

  this->region = (region) ? region : ((C) ? CTX_wm_region(C) : nullptr);
  this->space_data = (C) ? CTX_wm_space_data(C) : nullptr;
  this->v3d = (v3d) ? v3d : ((C) ? CTX_wm_view3d(C) : nullptr);
  if (this->v3d != nullptr && this->region != nullptr) {
    this->rv3d = static_cast<RegionView3D *>(this->region->regiondata);
  }
  /* Active object. Set to nullptr for render (when region is nullptr). */
  this->obact = (this->region) ? BKE_view_layer_active_object_get(this->view_layer) : nullptr;
  /* Object mode. */
  this->object_mode = (this->obact) ? this->obact->mode : OB_MODE_OBJECT;
  /* Edit object. */
  this->object_edit = (this->object_mode & OB_MODE_EDIT) ? this->obact : nullptr;
  /* Pose object. */
  if (this->object_mode & OB_MODE_POSE) {
    this->object_pose = this->obact;
  }
  else if (this->object_mode & OB_MODE_ALL_WEIGHT_PAINT) {
    this->object_pose = BKE_object_pose_armature_get(this->obact);
  }
  else {
    this->object_pose = nullptr;
  }

  if (C != nullptr) {
    this->active_tool = WM_toolsystem_ref_from_context(C);
  }

  /* View layer can be lazily synced. */
  BKE_view_layer_synced_ensure(*DEG_get_bmain(depsgraph), this->scene, this->view_layer);

  /* fclem: Is this still needed ? */
  if (this->object_edit && rv3d) {
    ED_view3d_init_mats_rv3d(this->object_edit, rv3d);
  }

  BLI_assert(g_context == nullptr);
  g_context = this;
}

DRWContext::DRWContext(Mode mode_,
                       Depsgraph *depsgraph,
                       GPUViewport *viewport,
                       const bContext *C,
                       ARegion *region,
                       View3D *v3d)
    : DRWContext(mode_,
                 depsgraph,
                 int2(GPU_texture_width(GPU_viewport_color_texture(viewport, 0)),
                      GPU_texture_height(GPU_viewport_color_texture(viewport, 0))),
                 C,
                 region,
                 v3d)
{
  this->viewport = viewport;

  draw::color_management::viewport_color_management_set(*viewport, *this);
}

DRWContext::~DRWContext()
{
  BLI_assert(g_context == this);
  g_context = nullptr;
}

gpu::FrameBuffer *DRWContext::default_framebuffer()
{
  return view_data_active->dfbl.default_fb;
}

DefaultFramebufferList *DRWContext::viewport_framebuffer_list_get() const
{
  return const_cast<DefaultFramebufferList *>(&view_data_active->dfbl);
}

DefaultTextureList *DRWContext::viewport_texture_list_get() const
{
  return const_cast<DefaultTextureList *>(&view_data_active->dtxl);
}

static bool draw_show_annotation()
{
  DRWContext &draw_ctx = drw_get();
  SpaceLink *space_data = draw_ctx.space_data;
  View3D *v3d = draw_ctx.v3d;

  if (space_data != nullptr) {
    switch (space_data->spacetype) {
      case SPACE_IMAGE: {
        SpaceImage *sima = reinterpret_cast<SpaceImage *>(space_data);
        return (sima->flag & SI_SHOW_GPENCIL) != 0;
      }
      case SPACE_NODE:
        /* Don't draw the annotation for the node editor. Annotations are handled by space_image as
         * the draw manager is only used to draw the background. */
        return false;
      default:
        break;
    }
  }
  return (v3d && ((v3d->flag2 & V3D_SHOW_ANNOTATION) != 0) &&
          ((v3d->flag2 & V3D_HIDE_OVERLAYS) == 0));
}

/* -------------------------------------------------------------------- */
/** \name Threaded Extraction
 * \{ */

struct ExtractionGraph {
 public:
  TaskGraph *graph = BLI_task_graph_create();

  ~ExtractionGraph()
  {
    BLI_assert_msg(graph == nullptr, "Missing call to work_and_wait");
  }

  void work_and_wait()
  {
    BLI_assert_msg(graph, "Trying to submit more than once");

    BLI_task_graph_work_and_wait(graph);
    BLI_task_graph_free(graph);
    graph = nullptr;
  }
};

/** Evaluated instances kept by a viewport or render's draw data. */
struct DupliInstanceCache {
  using FlatRecords = Array<DupliObject, 0>;
  using Records = std::variant<FlatRecords, DupliList>;

  static int64_t records_num(const Records &records)
  {
    return std::visit([](const auto &list) { return list.size(); }, records);
  }

  static bool same_dupli_metadata(const DupliObject &a, const DupliObject &b)
  {
    return a.ob == b.ob && a.ob_data == b.ob_data && a.level == b.level && a.type == b.type &&
           a.no_draw == b.no_draw && a.random_id == b.random_id &&
           a.particle_system == b.particle_system && a.preview_base_geometry == b.preview_base_geometry &&
           a.preview_instance_index == b.preview_instance_index &&
           std::memcmp(a.orco, b.orco, sizeof(a.orco)) == 0 &&
           std::memcmp(a.uv, b.uv, sizeof(a.uv)) == 0 &&
           std::memcmp(a.persistent_id, b.persistent_id, sizeof(a.persistent_id)) == 0;
  }

  static bool same_dupli_record(const DupliObject &a, const DupliObject &b)
  {
    return same_dupli_metadata(a, b) && std::memcmp(a.mat, b.mat, sizeof(a.mat)) == 0;
  }

  struct Source {
    const Object *object;
    const ID *data;
    uint32_t uid;
    uint32_t name_hash;
    uint64_t transform;
    uint64_t geometry;
    uint64_t material_slots;

    static uint64_t material_layout(const Material *material)
    {
      return material ? get_default_hash(material,
                                         material->surface_render_method,
                                         material->blend_flag,
                                         material->eevee_domain,
                                         material->outline_shell_transparency_method,
                                         material->outline_shell_flag) :
                        0;
    }

    static Source from_object(const Object &object)
    {
      uint64_t slots = get_default_hash(object.totcol);
      for (const int i : IndexRange(object.totcol)) {
        slots = get_default_hash(slots,
                                 material_layout(object.mat ? object.mat[i] : nullptr),
                                 object.matbits ? object.matbits[i] : 0);
      }
      if (object.type == OB_MESH && object.data) {
        const Mesh &mesh = *reinterpret_cast<const Mesh *>(object.data);
        for (const int i : IndexRange(mesh.totcol)) {
          slots = get_default_hash(slots, material_layout(mesh.mat ? mesh.mat[i] : nullptr));
        }
      }
      return {&object,
              static_cast<const ID *>(object.data),
              DEG_get_original(&object)->id.session_uid,
              BLI_hash_string(object.id.name + 2),
              object.runtime->last_update_transform,
              object.runtime->last_update_geometry,
              slots};
    }

    bool operator==(const Source &) const = default;
  };

  struct CollectionSignature {
    const Collection *collection;
    float3 offset;
    Vector<const Object *> objects;

    bool operator==(const CollectionSignature &) const = default;
  };

  struct Entry {
    const Object *instancer = nullptr;
    const bke::GeometrySet *geometry = nullptr;
    const bke::Instances *instances = nullptr;
    float4x4 world_matrix;
    uint32_t name_hash = 0;
    uint64_t transform_update = 0;
    uint64_t geometry_update = 0;
    uint64_t depsgraph_update = 0;
    uint64_t last_used = 0;
    Vector<CollectionSignature> collections;
    /* Hold the instance component so that its lists stay valid across depsgraph evaluation.
     * The dupli attribute lookup also uses this stable GeometrySet address. */
    bke::GeometrySet attribute_geometry;
    Vector<Source> sources;
    Records duplis;
    Map<int, uint32_t> motion_history_overrides;
    Vector<draw::InstanceBatch> batches;
    bool flat = false;
    bool direct_objects = false;
  };

  const Depsgraph *graph = nullptr;
  uint64_t evaluated_update = 0;
  uint64_t iteration = 0;
  Map<uint32_t, std::unique_ptr<Entry>> entries;
  Set<const Object *> evaluated_objects;
  InstanceCacheStats stats;
  const bool enabled = [] {
    const char *value = std::getenv("BLENDER_INSTANCE_CACHE");
    return value == nullptr || !STREQ(value, "0");
  }();
  const bool flat_build_enabled = [] {
    const char *value = std::getenv("BLENDER_INSTANCE_CACHE_FLAT_BUILD");
    return value == nullptr || !STREQ(value, "0");
  }();
  const bool nested_updates_enabled = [] {
    const char *value = std::getenv("BLENDER_INSTANCE_CACHE_NESTED_UPDATE");
    return value == nullptr || !STREQ(value, "0");
  }();

  void begin_sync()
  {
    stats = {};
  }

  void begin_iteration(const Depsgraph *depsgraph)
  {
    iteration++;
    if (graph != depsgraph) {
      graph = depsgraph;
      evaluated_update = 0;
      entries.clear();
      evaluated_objects.clear();
    }
  }

  void end_iteration()
  {
    entries.remove_if([&](const auto &key_value) {
      return key_value.value->last_used != iteration;
    });
  }

  const Set<const Object *> &live_objects()
  {
    const uint64_t update = DEG_get_update_count(graph);
    if (evaluated_update != update || evaluated_objects.is_empty()) {
      evaluated_update = update;
      evaluated_objects.clear_and_keep_capacity();
      DEG_foreach_ID(graph, [&](ID *id) {
        if (id->id_type() == ID_OB) {
          evaluated_objects.add(reinterpret_cast<Object *>(DEG_get_evaluated_id(graph, id)));
        }
      });
    }
    return evaluated_objects;
  }

  static const bke::Instances *candidate_instances(const Object &instancer)
  {
    if (instancer.mode != OB_MODE_OBJECT || (instancer.transflag & OB_DUPLI) ||
        instancer.runtime->geometry_set_eval == nullptr ||
        DEG_get_original(&instancer)->id.session_uid == MAIN_ID_SESSION_UID_UNSET)
    {
      return nullptr;
    }
    return instancer.runtime->geometry_set_eval->get_instances();
  }

  static bool has_flat_mesh_instances(const Object &instancer, const bke::Instances &instances)
  {
    const bke::GeometrySet &geometry = *instancer.runtime->geometry_set_eval;
    return (!geometry.get_mesh() || instancer.type == OB_MESH) && !geometry.get_pointcloud() &&
           !geometry.get_curves() && !geometry.get_volume() && !geometry.get_grease_pencil() &&
           std::ranges::all_of(instances.references(), [](const bke::InstanceReference &ref) {
             return ELEM(ref.type(),
                         bke::InstanceReference::Type::Object,
                         bke::InstanceReference::Type::Collection,
                         bke::InstanceReference::Type::None);
           });
  }

  Vector<CollectionSignature> collection_signatures(const bke::Instances &instances) const
  {
    Vector<CollectionSignature> result;
    const eEvaluationMode mode = DEG_get_mode(graph);
    Set<const bke::Instances *> seen_instances;
    Set<const Collection *> seen_collections;
    Vector<const bke::Instances *> pending = {&instances};
    while (!pending.is_empty()) {
      const bke::Instances *current = pending.pop_last();
      if (!seen_instances.add(current)) {
        continue;
      }
      for (const bke::InstanceReference &ref : current->references()) {
        if (ref.type() == bke::InstanceReference::Type::GeometrySet) {
          if (const bke::Instances *nested = ref.geometry_set().get_instances()) {
            pending.append(nested);
          }
        }
        if (ref.type() != bke::InstanceReference::Type::Collection ||
            !seen_collections.add(&ref.collection()))
        {
          continue;
        }
        Collection &collection = ref.collection();
        CollectionSignature signature{&collection, float3(collection.instance_offset), {}};
        FOREACH_COLLECTION_VISIBLE_OBJECT_RECURSIVE_BEGIN (&collection, object, mode) {
          signature.objects.append(object);
        }
        FOREACH_COLLECTION_VISIBLE_OBJECT_RECURSIVE_END;
        result.append(std::move(signature));
      }
    }
    return result;
  }

  static bool same_flat_members(const bke::Instances &a, const bke::Instances &b)
  {
    const Span<int> a_handles = a.reference_handles(), b_handles = b.reference_handles();
    const Span<bke::InstanceReference> a_refs = a.references(), b_refs = b.references();
    if (a_handles.size() != b_handles.size()) {
      return false;
    }
    if (a_refs == b_refs && a_handles == b_handles) {
      return true;
    }

    /* A rebuilt index table is not a membership change if all instance slots still choose
     * the same reference. Only flat Object, Collection and None references get here. */
    for (const int i : a_handles.index_range()) {
      if (a_refs[a_handles[i]] != b_refs[b_handles[i]]) {
        return false;
      }
    }
    return true;
  }

  static bool same_raw_ids(const bke::Instances &a, const bke::Instances &b)
  {
    const auto a_ids = a.attributes().lookup<int>("id"), b_ids = b.attributes().lookup<int>("id");
    if (bool(a_ids) != bool(b_ids)) {
      return false;
    }
    return !a_ids || VArraySpan<int>(a_ids.varray) == VArraySpan<int>(b_ids.varray);
  }

  static bool same_nested_motion_tree(const bke::Instances &previous,
                                      const bke::Instances &current,
                                      const int depth = 0)
  {
    const Span<bke::InstanceReference> old_refs = previous.references();
    const Span<bke::InstanceReference> new_refs = current.references();
    if (depth == MAX_DUPLI_RECUR || old_refs.size() != new_refs.size() ||
        previous.reference_handles() != current.reference_handles())
    {
      return false;
    }
    /* Sanitized duplicates and implicit indices can be reassigned to different instances after
     * a reevaluation. Require explicit unique IDs throughout the compared hierarchy. */
    const auto ids = previous.attributes().lookup<int>("id");
    const auto next_ids = current.attributes().lookup<int>("id");
    if (!ids || !next_ids) {
      return false;
    }
    const Span<int> unique_ids = previous.unique_ids();
    if (VArraySpan<int>(ids.varray) != unique_ids || VArraySpan<int>(next_ids.varray) != unique_ids ||
        std::ranges::find(unique_ids, INT_MAX) != unique_ids.end())
    {
      return false;
    }
    for (const int i : old_refs.index_range()) {
      const bke::InstanceReference &a = old_refs[i], &b = new_refs[i];
      using Type = bke::InstanceReference::Type;
      if (a.type() != b.type()) {
        return false;
      }
      if (ELEM(a.type(), Type::Object, Type::None)) {
        if (a != b || (a.type() == Type::Object &&
                       bke::object_has_geometry_set_instances(a.object())))
        {
          return false;
        }
        continue;
      }
      if (a.type() != Type::GeometrySet) {
        return false;
      }
      const bke::Instances *a_children = a.geometry_set().get_instances();
      const bke::Instances *b_children = b.geometry_set().get_instances();
      if (!a_children || !b_children || a.geometry_set().has_realized_data() ||
          b.geometry_set().has_realized_data() ||
          !same_nested_motion_tree(*a_children, *b_children, depth + 1))
      {
        return false;
      }
    }
    return true;
  }

  static bool can_refresh_prototype(const Entry &entry, const Source &previous, const Source &next)
  {
    const Object &object = *next.object;
    /* Only direct mesh draws from the same object may retain their instance records. A mesh can
     * gain additional components or child instances when its modifier stack changes. */
    return entry.flat && object.type == OB_MESH && object.mode == OB_MODE_OBJECT &&
           next.data != nullptr && next.data->id_type() == ID_ME && next.uid == previous.uid &&
           next.name_hash == previous.name_hash && next.transform == previous.transform &&
           next.material_slots == previous.material_slots && !(object.transflag & OB_DUPLI) &&
           object.particlesystem.is_empty() && !bke::object_has_geometry_set_instances(object);
  }

  static void refresh_attribute_geometry(Entry &entry, const bke::GeometrySet &geometry)
  {
    entry.attribute_geometry = geometry;
  }

  void update_evaluated_result(Entry &entry, const Object &instancer, const bke::Instances &instances)
  {
    const bke::ObjectRuntime &runtime = *instancer.runtime;
    entry.geometry = runtime.geometry_set_eval;
    entry.instances = &instances;
    entry.transform_update = runtime.last_update_transform;
    entry.geometry_update = runtime.last_update_geometry;
    entry.depsgraph_update = DEG_get_update_count(graph);
    refresh_attribute_geometry(entry, *runtime.geometry_set_eval);
  }

  Entry *lookup(const Object &instancer, const bke::Instances &instances, Entry *&r_verify)
  {
    auto *value = entries.lookup_ptr(DEG_get_original(&instancer)->id.session_uid);
    if (value == nullptr) {
      stats.cold_builds++;
      return nullptr;
    }
    Entry &entry = **value;
    const auto &runtime = *instancer.runtime;
    const uint64_t current_update = DEG_get_update_count(graph);
    if (entry.instancer != &instancer || entry.name_hash != BLI_hash_string(instancer.id.name + 2))
    {
      stats.instancer_rebuilds++;
      return nullptr;
    }
    Vector<CollectionSignature> collections;
    Set<const Collection *, 4> moved_collections;
    if (!entry.collections.is_empty() && entry.depsgraph_update != current_update) {
      collections = collection_signatures(instances);
      if (entry.collections != collections) {
        if (!entry.flat || entry.collections.size() != collections.size()) {
          stats.prototype_rebuilds++;
          return nullptr;
        }
        for (const CollectionSignature &next : collections) {
          const auto previous = std::ranges::find(
              entry.collections, next.collection, &CollectionSignature::collection);
          if (previous == entry.collections.end() || previous->objects != next.objects) {
            stats.prototype_rebuilds++;
            return nullptr;
          }
          if (previous->offset != next.offset) {
            moved_collections.add(next.collection);
          }
        }
      }
    }
    const auto &live = live_objects();
    Map<const Object *, Source, 4> refreshed_prototypes;
    for (const Source &previous : entry.sources) {
      /* Evaluation can free a prototype even though its instancer still exists. */
      if (!live.contains(previous.object)) {
        stats.prototype_rebuilds++;
        return nullptr;
      }
      const Source next = Source::from_object(*previous.object);
      if (next != previous) {
        if (!can_refresh_prototype(entry, previous, next)) {
          stats.prototype_rebuilds++;
          return nullptr;
        }
        refreshed_prototypes.add_new(next.object, next);
      }
    }
    const bool unchanged = entry.geometry == runtime.geometry_set_eval &&
                           entry.instances == &instances &&
                           entry.transform_update == runtime.last_update_transform &&
                           entry.geometry_update == runtime.last_update_geometry;
    if (!unchanged || !moved_collections.is_empty()) {
      const bke::Instances *previous = entry.attribute_geometry.get_instances();
      if (!entry.flat || !previous || !has_flat_mesh_instances(instancer, instances)) {
        if (moved_collections.is_empty() && refreshed_prototypes.is_empty()) {
          r_verify = &entry;
        }
        stats.instancer_rebuilds++;
        return nullptr;
      }
      if (!same_flat_members(instances, *previous) ||
          instances.unique_ids() != previous->unique_ids() || !same_raw_ids(instances, *previous))
      {
        if (refreshed_prototypes.is_empty()) {
          r_verify = &entry;
        }
        stats.instancer_rebuilds++;
        return nullptr;
      }
      const bool transforms_changed = instances.transforms() != previous->transforms();
      if (entry.world_matrix != instancer.object_to_world() || transforms_changed ||
          !moved_collections.is_empty())
      {
        if (!update_transforms(entry, instancer, instances, *previous, moved_collections)) {
          stats.instancer_rebuilds++;
          return nullptr;
        }
      }
      else {
        stats.equivalent_outputs++;
      }
      update_evaluated_result(entry, instancer, instances);
      entry.world_matrix = instancer.object_to_world();
    }
    if (!refreshed_prototypes.is_empty()) {
      for (draw::InstanceBatch &batch : entry.batches) {
        const DupliObject &first = *batch.instances[0];
        const Source *prototype = refreshed_prototypes.lookup_ptr(first.ob);
        if (prototype == nullptr) {
          continue;
        }
        if (prototype->data != first.ob_data) {
          for (DupliObject *dupli : batch.instances) {
            dupli->ob_data = static_cast<ID *>(dupli->ob->data);
          }
        }
        /* Invalidate the prototype's resource ranges and caster batch. Other prototypes keep
         * their versions, transforms and GPU ranges. Bounds are read from the new mesh at sync. */
        batch.version = new_version();
        batch.chunk_versions.as_mutable_span().fill(batch.version);
      }
      for (Source &source : entry.sources) {
        if (const Source *next = refreshed_prototypes.lookup_ptr(source.object)) {
          source = *next;
        }
      }
    }
    if (!collections.is_empty()) {
      entry.collections = std::move(collections);
    }
    entry.depsgraph_update = current_update;
    return &entry;
  }

  bool verify_evaluated_duplis(Entry &entry,
                              const Object &instancer,
                              const bke::Instances &instances,
                              const Records &duplis)
  {
    static CLG_LogRef log = {"draw.instance_cache"};
    const bke::Instances *previous_instances = entry.attribute_geometry.get_instances();
    if (records_num(duplis) != records_num(entry.duplis) || !previous_instances ||
        !same_raw_ids(instances, *previous_instances))
    {
      return false;
    }
    const bke::GeometrySet *geometry = instancer.runtime->geometry_set_eval;
    if (entry.flat && !has_flat_mesh_instances(instancer, instances)) {
      return false;
    }
    auto is_flat_record = [&](const DupliObject &dupli) {
      if (dupli.instance_data[0] != geometry || dupli.instance_data[1] ||
          dupli.ob_data != dupli.ob->data)
      {
        return false;
      }
      const auto type =
          instances.references()[instances.reference_handles()[dupli.instance_idx[0]]].type();
      return (dupli.level == 0 && type == bke::InstanceReference::Type::Object) ||
             (dupli.level == 1 && type == bke::InstanceReference::Type::Collection);
    };
    bool matrices_changed = false;
    auto refresh_records = [&](auto &cached_records, const auto &current_records) {
      auto cached = cached_records.begin();
      bool same_attribute_indices = true;
      for (const DupliObject &current : current_records) {
        const DupliObject &previous = *cached;
        if (!can_cache(current, geometry) || (entry.flat && !is_flat_record(current)) ||
            !same_dupli_metadata(current, previous) ||
            (entry.flat && current.instance_idx[0] != previous.instance_idx[0]))
        {
          return false;
        }
        if (nested_updates_enabled && !entry.flat && same_attribute_indices) {
          same_attribute_indices = std::ranges::equal(current.instance_idx, previous.instance_idx);
        }
        if (std::memcmp(current.mat, previous.mat, sizeof(current.mat)) != 0) {
          if (entry.flat || !nested_updates_enabled || current.ob_data != current.ob->data ||
              is_negative_m4(current.mat) != is_negative_m4(previous.mat))
          {
            return false;
          }
          matrices_changed = true;
        }
        ++cached;
      }
      if (matrices_changed &&
          (!same_attribute_indices || !same_nested_motion_tree(*previous_instances, instances)))
      {
        return false;
      }
      /* The ordered draw records keep their slots. Refresh the owners before reading attributes
       * from the new evaluation. Cached attribute layouts are checked separately by the Manager. */
      update_evaluated_result(entry, instancer, instances);
      entry.world_matrix = instancer.object_to_world();
      entry.collections = collection_signatures(instances);
      auto current = current_records.begin();
      for (DupliObject &cached_dupli : cached_records) {
        const DupliObject &record = *current;
        if (matrices_changed) {
          std::memcpy(cached_dupli.mat, record.mat, sizeof(record.mat));
        }
        std::ranges::copy(record.instance_idx, cached_dupli.instance_idx);
        std::ranges::copy(record.instance_data, cached_dupli.instance_data);
        for (const bke::GeometrySet *&owner : cached_dupli.instance_data) {
          if (owner == geometry) {
            owner = &entry.attribute_geometry;
          }
        }
        ++current;
      }
      return true;
    };
    if (!std::visit(refresh_records, entry.duplis, duplis)) {
      return false;
    }
    if (matrices_changed) {
      for (draw::InstanceBatch &batch : entry.batches) {
        threading::parallel_for(batch.chunk_versions.index_range(), 1, [&](IndexRange chunks) {
          for (const int chunk : chunks) {
            const IndexRange part = batch.matrices.index_range()
                                        .drop_front(chunk * draw::InstanceBatch::chunk_size)
                                        .take_front(draw::InstanceBatch::chunk_size);
            for (const int i : part) {
              const DupliObject &dupli = *batch.instances[i];
              if (std::memcmp(dupli.mat, batch.matrices[i].model.ptr(), sizeof(dupli.mat)) != 0) {
                batch.matrices[i].sync(float4x4(dupli.mat));
                batch.chunk_versions[chunk] = 0;
              }
            }
          }
        });
        commit_transform_chunks(batch);
      }
      CLOG_DEBUG(&log, "Updated verified nested instance transforms for %s", instancer.id.name + 2);
    }
    else {
      stats.equivalent_outputs++;
    }
    stats.instancer_rebuilds--;
    return true;
  }

  static uint64_t new_version()
  {
    static std::atomic<uint64_t> serial = 0;
    return ++serial;
  }

  static uint32_t new_motion_history(const uint64_t version)
  {
    return uint32_t((version - 1) % UINT32_MAX) + 1;
  }

  static void commit_transform_chunks(draw::InstanceBatch &batch)
  {
    if (std::ranges::find(batch.chunk_versions, 0) == batch.chunk_versions.end()) {
      return;
    }
    batch.version = new_version();
    for (uint64_t &version : batch.chunk_versions) {
      if (version == 0) {
        version = batch.version;
      }
    }
  }

  static bool update_transforms(Entry &entry,
                                const Object &instancer,
                                const bke::Instances &instances,
                                const bke::Instances &previous,
                                const Set<const Collection *, 4> &moved_collections)
  {
    const Span<float4x4> next = instances.transforms(), old = previous.transforms();
    const Span<int> handles = instances.reference_handles();
    const Span<bke::InstanceReference> refs = instances.references();
    const bool parent_changed = entry.world_matrix != instancer.object_to_world();
    for (draw::InstanceBatch &batch : entry.batches) {
      std::atomic<bool> handedness_changed = false;
      threading::parallel_for(batch.chunk_versions.index_range(), 1, [&](const IndexRange chunks) {
        for (const int c : chunks) {
          const IndexRange chunk = batch.matrices.index_range()
                                       .drop_front(c * draw::InstanceBatch::chunk_size)
                                       .take_front(draw::InstanceBatch::chunk_size);
          for (const int j : chunk) {
            DupliObject &dupli = *batch.instances[j];
            const int i = dupli.instance_idx[0];
            const Collection *collection = dupli.level == 1 ? &refs[handles[i]].collection() :
                                                               nullptr;
            if (!parent_changed && old[i] == next[i] &&
                (!collection || !moved_collections.contains(collection)))
            {
              continue;
            }
            if (collection != nullptr) {
              /* Match the multiplication order in #make_duplis_geometry_set_impl. */
              float collection_matrix[4][4];
              unit_m4(collection_matrix);
              sub_v3_v3(collection_matrix[3], collection->instance_offset);
              mul_m4_m4_pre(collection_matrix, next[i].ptr());
              mul_m4_m4_pre(collection_matrix, instancer.object_to_world().ptr());
              mul_m4_m4m4(dupli.mat, collection_matrix, dupli.ob->object_to_world().ptr());
            }
            else {
              mul_m4_m4m4(dupli.mat, instancer.object_to_world().ptr(), next[i].ptr());
            }
            if (is_negative_m4(dupli.mat) != batch.negative_scale) {
              handedness_changed.store(true, std::memory_order_relaxed);
            }
            batch.matrices[j].sync(float4x4(dupli.mat));
            batch.chunk_versions[c] = 0;
          }
        }
      });
      if (handedness_changed.load(std::memory_order_relaxed)) {
        return false;
      }
      commit_transform_chunks(batch);
    }
    return true;
  }

  static bool can_cache(const DupliObject &dupli, const bke::GeometrySet *root)
  {
    return dupli.ob && dupli.ob->mode == OB_MODE_OBJECT && dupli.ob_data &&
           ELEM(dupli.ob_data->id_type(), ID_ME, ID_CU_LEGACY, ID_PT, ID_CV) &&
           !dupli.no_draw && !dupli.particle_system && !dupli.preview_base_geometry &&
           std::ranges::find(dupli.instance_data, root) != std::end(dupli.instance_data);
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Settings
 * \{ */

bool DRW_object_is_renderable(const Object *ob)
{
  BLI_assert((ob->base_flag & BASE_ENABLED_AND_MAYBE_VISIBLE_IN_VIEWPORT) != 0);

  if (ob->type == OB_MESH) {
    DRWContext &draw_ctx = drw_get();
    /* The evaluated object might be a mesh even though the original object has a different type.
     * Also make sure the original object is a mesh (see #140762). */
    if (draw_ctx.object_edit && draw_ctx.object_edit->type != OB_MESH) {
      /* Noop. */
    }
    else if ((ob == draw_ctx.object_edit) || ob->mode == OB_MODE_EDIT) {
      View3D *v3d = draw_ctx.v3d;
      if (v3d && ((v3d->flag2 & V3D_HIDE_OVERLAYS) == 0) && RETOPOLOGY_ENABLED(v3d)) {
        return false;
      }
    }
  }

  return true;
}

bool DRW_object_is_in_edit_mode(const Object *ob)
{
  if (BKE_object_is_in_editmode(ob)) {
    if (ELEM(ob->type, OB_MESH, OB_CURVES)) {
      if ((ob->mode & OB_MODE_EDIT) == 0) {
        return false;
      }
    }
    return true;
  }
  return false;
}

int DRW_object_visibility_in_active_context(const Object *ob)
{
  const eEvaluationMode mode = DRW_context_get()->is_scene_render() ? DAG_EVAL_RENDER :
                                                                      DAG_EVAL_VIEWPORT;
  return BKE_object_visibility(ob, mode);
}

bool DRW_object_use_hide_faces(const Object *ob)
{
  if (ob->type == OB_MESH) {
    switch (ob->mode) {
      case OB_MODE_SCULPT:
      case OB_MODE_TEXTURE_PAINT:
      case OB_MODE_VERTEX_PAINT:
      case OB_MODE_WEIGHT_PAINT:
        return true;
      default:
        break;
    }
  }

  return false;
}

bool DRW_object_is_visible_psys_in_active_context(const Object *object, const ParticleSystem *psys)
{
  const bool for_render = DRW_context_get()->is_image_render();
  /* NOTE: psys_check_enabled is using object and particle system for only
   * reading, but is using some other functions which are more generic and
   * which are hard to make const-pointer. */
  if (!psys_check_enabled(
          const_cast<Object *>(object), const_cast<ParticleSystem *>(psys), for_render))
  {
    return false;
  }
  const DRWContext *draw_ctx = DRW_context_get();
  const Scene *scene = draw_ctx->scene;
  if (object == draw_ctx->object_edit) {
    return false;
  }
  const ParticleSettings *part = psys->part;
  const ParticleEditSettings *pset = &scene->toolsettings->particle;
  if (object->mode == OB_MODE_PARTICLE_EDIT) {
    if (psys_in_edit_mode(draw_ctx->depsgraph, psys)) {
      if ((pset->flag & PE_DRAW_PART) == 0) {
        return false;
      }
      if ((part->childtype == 0) &&
          (psys->flag & PSYS_HAIR_DYNAMICS && psys->pointcache->flag & PTCACHE_BAKED) == 0)
      {
        return false;
      }
    }
  }
  return true;
}

const Mesh *DRW_object_get_editmesh_cage_for_drawing(const Object &object)
{
  /* Same as DRW_object_get_data_for_drawing, but for the cage mesh. */
  BLI_assert(object.type == OB_MESH);
  const Mesh *cage_mesh = BKE_object_get_editmesh_eval_cage(&object);
  if (cage_mesh == nullptr) {
    return nullptr;
  }

  if (BKE_subsurf_modifier_has_gpu_subdiv(cage_mesh)) {
    return cage_mesh;
  }
  return BKE_mesh_wrapper_ensure_subdivision(cage_mesh);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Viewport (DRW_viewport)
 * \{ */

DRWData *DRW_viewport_data_create()
{
  DRWData *drw_data = MEM_new_zeroed<DRWData>("DRWData");

  drw_data->default_view = new draw::View("DrawDefaultView");
  drw_data->dupli_instance_cache = MEM_new<DupliInstanceCache>("DupliInstanceCache");

  for (int i = 0; i < 2; i++) {
    drw_data->view_data[i] = new DRWViewData();
  }
  return drw_data;
}

void DRWData::modules_init()
{
  using namespace blender::draw;
  DRW_pointcloud_init(this);
  DRW_gsplat_init(this);
  DRW_curves_init(this);
  DRW_volume_init(this);
}

void DRWData::modules_begin_sync()
{
  using namespace blender::draw;
  dupli_instance_cache->begin_sync();
  DRW_curves_begin_sync(this);
  DRW_smoke_begin_sync(this);
  DRW_gsplat_begin_sync();
}

void DRWData::modules_exit()
{
  DRW_smoke_exit(this);
}

void DRW_viewport_data_free(DRWData *drw_data)
{
  for (int i = 0; i < 2; i++) {
    delete drw_data->view_data[i];
  }
  DRW_volume_module_free(drw_data->volume_module);
  DRW_pointcloud_module_free(drw_data->pointcloud_module);
  DRW_gsplat_module_free(drw_data->gsplat_module);
  DRW_curves_module_free(drw_data->curves_module);
  delete drw_data->default_view;
  MEM_delete(drw_data->dupli_instance_cache);
  MEM_delete(drw_data);
}

static DRWData *drw_viewport_data_ensure(GPUViewport *viewport)
{
  DRWData **data_p = GPU_viewport_data_get(viewport);
  DRWData *data = *data_p;

  if (data == nullptr) {
    *data_p = data = DRW_viewport_data_create();
  }
  return data;
}

void DRWContext::acquire_data()
{
  BLI_assert(GPU_context_active_get() != nullptr);

  gpu::TexturePool::get().reset();

  {
    /* Acquire DRWData. */
    if (!this->viewport && this->data) {
      /* Manager was init first without a viewport, created DRWData, but is being re-init.
       * In this case, keep the old data. */
    }
    else if (this->viewport) {
      /* Use viewport's persistent DRWData. */
      this->data = drw_viewport_data_ensure(this->viewport);
    }
    else {
      /* Create temporary DRWData. Freed in drw_manager_exit(). */
      this->data = DRW_viewport_data_create();
    }
    int view = (this->viewport) ? GPU_viewport_active_view_get(this->viewport) : 0;
    this->view_data_active = this->data->view_data[view];

    this->view_data_active->texture_list_size_validate(int2(this->size));

    if (this->viewport) {
      DRW_view_data_default_lists_from_viewport(this->view_data_active, this->viewport);
    }
  }
  {
    /* Create the default view. */
    if (this->rv3d != nullptr) {
      draw::View::default_set(float4x4(this->rv3d->viewmat), float4x4(this->rv3d->winmat));
    }
    else if (this->region) {
      /* Assume that if rv3d is nullptr, we are drawing for a 2D area. */
      View2D *v2d = &this->region->v2d;
      rctf region_space = {0.0f, 1.0f, 0.0f, 1.0f};

      float4x4 viewmat;
      BLI_rctf_transform_calc_m4_pivot_min(&v2d->cur, &region_space, viewmat.ptr());

      float4x4 winmat = float4x4::identity();
      winmat[0][0] = winmat[1][1] = 2.0f;
      winmat[3][0] = winmat[3][1] = -1.0f;

      draw::View::default_set(viewmat, winmat);
    }
    else {
      /* Assume that this is the render mode or custom mode and
       * that the default view will be set appropriately or not used. */
      BLI_assert(this->is_image_render() || this->mode == DRWContext::CUSTOM);
    }
  }

  /* Init modules ahead of time because the begin_sync happens before DRW_render_object_iter. */
  this->data->modules_init();
}

void DRWContext::release_data()
{
  BLI_assert(GPU_context_active_get() != nullptr);

  this->data->modules_exit();

  /* Reset drawing state to avoid to side-effects. */
  draw::command::StateSet::set();

  DRW_view_data_reset(this->view_data_active);

  if (this->data != nullptr && this->viewport == nullptr) {
    DRW_viewport_data_free(this->data);
  }
  this->data = nullptr;
  this->viewport = nullptr;
}

draw::TextureFromPool &DRW_viewport_pass_texture_get(const char *pass_name)
{
  return *drw_get().view_data_active->viewport_compositor_passes.lookup_or_add_cb(
      pass_name, [&]() { return std::make_unique<draw::TextureFromPool>(pass_name); });
}

bool DRW_viewport_pass_texture_exists(const char *pass_name)
{
  return drw_get().view_data_active->viewport_compositor_passes.contains(pass_name);
}

void DRW_viewport_request_redraw()
{
  if (drw_get().viewport) {
    GPU_viewport_tag_update(drw_get().viewport);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Duplis
 * \{ */

/* The Dupli systems generate a lot of transient objects that share the batch caches.
 * So we ensure to only clear and generate the cache once per source instance type using this
 * set. */
/* TODO(fclem): This should be reconsidered as this has some unneeded overhead and complexity.
 * Maybe it isn't needed at all. */
struct DupliCacheManager {
 private:
  /* Key identifying a single instance source. */
  struct DupliKey {
    Object *ob = nullptr;
    ID *ob_data = nullptr;

    DupliKey() = default;
    DupliKey(const DupliObject *ob_dupli) : ob(ob_dupli->ob), ob_data(ob_dupli->ob_data) {}

    uint64_t hash() const
    {
      return get_default_hash(this->ob, this->ob_data);
    }

    friend bool operator==(const DupliKey &a, const DupliKey &b)
    {
      return a.ob == b.ob && a.ob_data == b.ob_data;
    }
  };

  /* Last key used. Allows to avoid the overhead of polling the `dupli_set` for each instance.
   * This helps when a Dupli system generates a lot of similar geometry consecutively. */
  DupliKey last_key_ = {};

  /* Set containing all visited Dupli source object. */
  Set<DupliKey> *dupli_set_ = nullptr;

 public:
  void try_add(draw::ObjectRef &ob_ref);
  void extract_all(ExtractionGraph &extraction);
};

void DupliCacheManager::try_add(draw::ObjectRef &ob_ref)
{
  if (ob_ref.is_dupli() == false) {
    return;
  }
  if (last_key_ == ob_ref.dupli_object_) {
    /* Same data as previous iteration. No need to perform the check again. */
    return;
  }

  last_key_ = ob_ref.dupli_object_;

  if (dupli_set_ == nullptr) {
    dupli_set_ = MEM_new<Set<DupliKey>>("DupliCacheManager::dupli_set_");
  }

  if (dupli_set_->add(last_key_)) {
    /* Key is newly added. It is the first time we sync this object. */
    /* TODO: Meh a bit out of place but this is nice as it is
     * only done once per instance type. */
    /* Note that this can happen for geometry data whose type is different from the original
     * object (e.g. Text evaluated as Mesh, Geometry node instance etc...).
     * In this case, key.ob is not going to have the same data type as ob_ref.object nor the same
     * data at all. */
    draw::drw_batch_cache_validate(ob_ref.object);
  }
}

void DupliCacheManager::extract_all(ExtractionGraph &extraction)
{
  /* Reset for next iter. */
  last_key_ = {};

  if (dupli_set_ == nullptr) {
    return;
  }

  /* Note these can referenced by the temporary object pointer `Object *ob` and needs to have at
   * least the same lifetime. */
  bke::ObjectRuntime tmp_runtime;
  Object tmp_object;

  using Iter = Set<DupliKey>::Iterator;
  Iter begin = dupli_set_->begin();
  Iter end = dupli_set_->end();
  for (Iter iter = begin; iter != end; ++iter) {
    const DupliKey &key = *iter;
    Object *ob = iter->ob;

    if (key.ob_data != ob->data) {
      /* Copy both object data and runtime. */
      tmp_runtime = *ob->runtime;
      tmp_object = dna::shallow_copy(*ob);
      tmp_object.runtime = &tmp_runtime;
      /* Geometry instances shouldn't be rendered with edit mode overlays. */
      tmp_object.mode = OB_MODE_OBJECT;
      /* Do not modify the original bound-box. */
      BKE_object_replace_data_on_shallow_copy(&tmp_object, key.ob_data);

      ob = &tmp_object;
    }

    draw::drw_batch_cache_generate_requested(ob, *extraction.graph);
  }

  /* TODO(fclem): Could eventually keep the set allocated. */
  MEM_SAFE_DELETE(dupli_set_);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name ObjectRef
 * \{ */

namespace draw {

ObjectRef::ObjectRef(Object *ob, Object *dupli_parent, DupliObject *dupli_object)
    : dupli_object_(dupli_object), dupli_parent_(dupli_parent), object(ob)
{
}

ObjectRef::ObjectRef(Object &ob, Object *dupli_parent, const VectorList<DupliObject *> &duplis)
    : dupli_object_(duplis[0]), dupli_parent_(dupli_parent), duplis_(&duplis), object(&ob)
{
}

ObjectRef::ObjectRef(Object &ob, Object *dupli_parent, const InstanceBatch &instance_batch)
    : dupli_object_(instance_batch.instances[0]),
      dupli_parent_(dupli_parent),
      instance_batch_(&instance_batch),
      object(&ob)
{
}

}  // namespace draw

/** \} */

/* -------------------------------------------------------------------- */
/** \name Scene Iteration
 *
 * Iterate the objects and duplis of the scene for drawing and selection,
 * see #foreach_obref_in_scene and #draw_filter_from_viewport_object_impl.
 *
 * Viewport Selectability & Visibility Settings
 * ============================================
 *
 * The per object type toggles in the 3D viewport header, see: #159219.
 *
 * Visibility applies to what users see, as if the instances were made real:
 * a cube instanced by an empty is still a mesh.
 * So instances are filtered by the type of the object they come from, not their instancer's.
 *
 * When an object evaluates to geometry of a different type than its own
 * (a text object's mesh, geometry-nodes output), the geometry is drawn as an instance
 * of the object (see #object_has_geometry_set_instances) and takes the object's type:
 * a text object is "Text" to the user whatever it evaluates to,
 * so hiding "Text" hides text objects and hiding "Mesh" doesn't.
 *
 * Selectability applies to the object that gets selected,
 * since picking an instance selects its instancer, the instance's own type isn't checked.
 *
 * Viewport Drawing
 * ----------------
 *
 * - Hiding a type hides the objects and instances of that type.
 * - An instancer of a hidden type still shows its instances of other types.
 *
 * Viewport Selection
 * ------------------
 *
 * - Anything hidden in the viewport can't be selected.
 * - An instance of an unselectable type can still be picked, selecting its instancer,
 *   so an empty can be selected through its mesh instances with mesh selection disabled.
 * - An unselectable object (by type or the outliner toggle) isn't drawn for selection,
 *   nor are its instances since picking them would select it.
 *   So they never block clicks on objects behind them.
 * - When an instancer's type is hidden its instances are still drawn for selection
 *   but can't be picked (that would select it), so they block clicks on objects behind them.
 *   They could be skipped like an unselectable instancer's, however to my knowledge
 *   users haven't reported this as a problem, so leave as-is.
 * - Objects in pose or edit mode ignore their type's selectability toggle and the outliner's,
 *   see the element select note in #draw_filter_from_viewport_object_impl.
 * \{ */

namespace draw {

static bool supports_handle_ranges(const DupliObject *dupli,
                                   Object *parent,
                                   const DRWContext &draw_ctx)
{
  int ob_type = dupli->ob_data ? BKE_object_obdata_to_type(dupli->ob_data) : OB_EMPTY;
  if (!ELEM(ob_type, OB_MESH, OB_CURVES_LEGACY, OB_SURF, OB_FONT, OB_POINTCLOUD, OB_CURVES)) {
    /* TODO: Add Grease Pencil support. */
    return false;
  }

  Object *ob = dupli->ob;
  if (eDrawType(min(int(ob->dt), int(parent->dt))) == OB_BOUNDBOX) {
    /* Bounds overlays read a single object matrix. In a rendered EEVEE viewport with
     * overlays hidden, only the mesh is drawn and it supports per-instance matrices.
     * Restrict this to the regular viewport so picking and depth passes keep single objects. */
    const View3D *v3d = draw_ctx.v3d;
    const bool rendered_viewport = draw_ctx.mode == DRWContext::VIEWPORT && v3d != nullptr &&
                                   v3d->shading.type == OB_RENDER &&
                                   (v3d->flag2 & V3D_HIDE_OVERLAYS) &&
                                   draw_ctx.view_data_active->eevee.instance != nullptr &&
                                   draw_ctx.view_data_active->eevee.instance->used;
    if (!rendered_viewport || draw_ctx.object_mode != OB_MODE_OBJECT || ob_type != OB_MESH ||
        ob->type != OB_MESH || ob->mode != OB_MODE_OBJECT || parent->mode != OB_MODE_OBJECT ||
        dupli->preview_base_geometry != nullptr)
    {
      return false;
    }
  }

  if (BKE_sculptsession_use_pbvh_draw(ob, draw_ctx.rv3d)) {
    return false;
  }

  if (ob_type == OB_MESH) {
    for (ParticleSystem &psys : ob->particlesystem) {
      const int draw_as = (psys.part->draw_as == PART_DRAW_REND) ? psys.part->ren_as :
                                                                   psys.part->draw_as;
      if (!ELEM(draw_as, PART_DRAW_NOT, PART_DRAW_OB, PART_DRAW_GR) &&
          DRW_object_is_visible_psys_in_active_context(ob, &psys))
      {
        /* Particles don't support handle ranges.
         * Objects and Group particles are the only exceptions,
         * since they're generated as regular instances by the Depsgraph. */
        return false;
      }
    }
    /* Smoke drawing doesn't support handle ranges. */
    return !BKE_modifiers_findby_type(ob, eModifierType_Fluid);
  }

  return true;
}

enum class InstancesFlags : uint8_t {
  IsNegativeScale = 1 << 0,
};
ENUM_OPERATORS(InstancesFlags);

struct InstancesKey {
  uint64_t hash_value;

  Object *object;
  ID *ob_data;
  const bke::GeometrySet *preview_base_geometry;
  int preview_instance_index;
  InstancesFlags flags;

  InstancesKey(Object *object,
               ID *ob_data,
               InstancesFlags flags,
               const bke::GeometrySet *preview_base_geometry,
               int preview_instance_index)
      : object(object),
        ob_data(ob_data),
        preview_base_geometry(preview_base_geometry),
        preview_instance_index(preview_instance_index),
        flags(flags)
  {
    hash_value = get_default_hash(object);
    hash_value = get_default_hash(hash_value, ob_data);
    hash_value = get_default_hash(hash_value, preview_base_geometry);
    hash_value = get_default_hash(hash_value, preview_instance_index);
    hash_value = get_default_hash(hash_value, uint8_t(flags));
  }

  uint64_t hash() const
  {
    return hash_value;
  }

  bool operator==(const InstancesKey &k) const
  {
    if (hash_value != k.hash_value) {
      return false;
    }
    if (object != k.object) {
      return false;
    }
    if (ob_data != k.ob_data) {
      return false;
    }
    if (flags != k.flags) {
      return false;
    }
    if (preview_base_geometry != k.preview_base_geometry) {
      return false;
    }
    if (preview_instance_index != k.preview_instance_index) {
      return false;
    }
    return true;
  }
};

using DuplicateIDBuckets = Map<int, Vector<int, 2>>;

static DuplicateIDBuckets duplicate_id_buckets(const Span<int> raw_ids, const Span<int> unique_ids)
{
  DuplicateIDBuckets buckets;
  for (const int i : raw_ids.index_range()) {
    if (raw_ids[i] != unique_ids[i]) {
      buckets.lookup_or_add_default(raw_ids[i]);
    }
  }
  for (const int i : raw_ids.index_range()) {
    if (Vector<int, 2> *bucket = buckets.lookup_ptr(raw_ids[i])) {
      bucket->append(i);
    }
  }
  return buckets;
}

static void update_duplicate_motion_history(DupliInstanceCache::Entry &entry,
                                             const DupliInstanceCache::Entry *previous,
                                             const bke::Instances &instances,
                                             const Span<int> raw_ids)
{
  const bke::Instances *old_instances = previous && previous->direct_objects && !previous->motion_history_overrides.is_empty() ?
                                           previous->attribute_geometry.get_instances() :
                                           nullptr;
  const VArraySpan<int> old_raw_ids(old_instances ?
                                      old_instances->attributes().lookup<int>("id").varray :
                                      VArray<int>());
  const Span<int> unique_ids = instances.unique_ids();
  const Span<int> old_unique_ids = old_instances ? old_instances->unique_ids() : Span<int>();
  const DuplicateIDBuckets buckets = duplicate_id_buckets(raw_ids, unique_ids);
  const DuplicateIDBuckets old_buckets = duplicate_id_buckets(old_raw_ids, old_unique_ids);
  const Span<int> handles = instances.reference_handles();
  const Span<bke::InstanceReference> refs = instances.references();
  const uint32_t revision = DupliInstanceCache::new_motion_history(entry.batches[0].version);

  for (const auto [raw_id, members] : buckets.items()) {
    const Vector<int, 2> *old_members = old_buckets.lookup_ptr(raw_id);
    bool same_members = old_members && old_members->size() == members.size();
    if (same_members) {
      const Span<int> old_handles = old_instances->reference_handles();
      const Span<bke::InstanceReference> old_refs = old_instances->references();
      for (const int i : members.index_range()) {
        const int next = members[i], old = (*old_members)[i];
        if (next != old || unique_ids[next] != old_unique_ids[old] ||
            refs[handles[next]] != old_refs[old_handles[old]])
        {
          same_members = false;
          break;
        }
      }
    }
    /* A change to the bucket can reassign a sanitized ID to a different member. Keep the
     * revision local to the ambiguous bucket so unique IDs keep their history. */
    for (const int i : members) {
      const int id = unique_ids[i];
      entry.motion_history_overrides.add_new(
          id, same_members ? previous->motion_history_overrides.lookup(id) : revision);
    }
  }
  for (InstanceBatch &batch : entry.batches) {
    batch.motion_history_overrides = &entry.motion_history_overrides;
  }
}

template<typename RecordList> static DupliInstanceCache::Entry *cache_mesh_instances(
    DupliInstanceCache &cache,
    Object &instancer,
    const bke::Instances &instances,
    RecordList &duplilist,
    Map<InstancesKey, VectorList<DupliObject *>> &groups,
    const DRWContext &draw_ctx)
{
  static CLG_LogRef log = {"draw.instance_cache"};
  if (duplilist.size() < DRW_COMMAND_GROUP_SIZE) {
    return nullptr;
  }

  const bke::ObjectRuntime &runtime = *instancer.runtime;
  const eEvaluationMode eval_mode = DEG_get_mode(draw_ctx.depsgraph);
  const auto &live = cache.live_objects();
  auto entry = std::make_unique<DupliInstanceCache::Entry>();
  Set<const Object *> sources;
  groups.clear();

  for (DupliObject &dupli : duplilist) {
    if (!DupliInstanceCache::can_cache(dupli, runtime.geometry_set_eval)) {
      CLOG_INFO(&log,
                "Using ordinary instances for %s: non-mesh, nested, or special instance output",
                instancer.id.name + 2);
      return nullptr;
    }
    if (sources.add(dupli.ob)) {
      if (!live.contains(dupli.ob) || (dupli.ob->transflag & OB_DUPLI) ||
          !dupli.ob->particlesystem.is_empty() ||
          !DEG_iterator_dupli_is_visible(&dupli, eval_mode) ||
          !supports_handle_ranges(&dupli, &instancer, draw_ctx))
      {
        CLOG_INFO(&log,
                  "Using ordinary instances for %s: unsupported prototype %s",
                  instancer.id.name + 2,
                  dupli.ob->id.name + 2);
        return nullptr;
      }
      entry->sources.append(DupliInstanceCache::Source::from_object(*dupli.ob));
    }
    const InstancesFlags flags = is_negative_m4(dupli.mat) ? InstancesFlags::IsNegativeScale :
                                                          InstancesFlags(0);
    InstancesKey key(dupli.ob, dupli.ob_data, flags, nullptr, dupli.preview_instance_index);
    groups.lookup_or_add_default(key).append(&dupli);
  }

  const auto *prior = cache.entries.lookup_ptr(DEG_get_original(&instancer)->id.session_uid);
  const auto ids = instances.attributes().lookup<int>("id");
  const VArraySpan<int> raw_ids(ids.varray);
  const bool unique_ids = ids && raw_ids == instances.unique_ids();
  bool direct = unique_ids && duplilist.size() == instances.instances_num();
  if (direct) {
    for (const DupliObject &d : duplilist) {
      if (d.level != 0 || d.instance_data[0] != runtime.geometry_set_eval) {
        direct = false;
        break;
      }
    }
  }
  for (auto [key, duplis] : groups.items()) {
    entry->batches.append_as();
    InstanceBatch &batch = entry->batches.last();
    batch.negative_scale = flag_is_set(key.flags, InstancesFlags::IsNegativeScale);
    batch.version = DupliInstanceCache::new_version();
    const InstanceBatch *old = nullptr;
    if (direct && prior && (*prior)->direct_objects) {
      for (const InstanceBatch &previous : (*prior)->batches) {
        if (previous.negative_scale == batch.negative_scale &&
            previous.instances[0]->ob == key.object &&
            previous.instances[0]->ob_data == key.ob_data)
        {
          old = &previous;
          break;
        }
      }
    }
    /* Preserve encounter order even for opaque materials: tied depths can expose it. */
    batch.instances = std::move(duplis);
    batch.chunk_versions.resize((batch.size() + InstanceBatch::chunk_size - 1) /
                                    InstanceBatch::chunk_size, batch.version);
    batch.matrices.resize(batch.instances.size());
    threading::parallel_for(batch.chunk_versions.index_range(), 1, [&](const IndexRange chunks) {
      for (const int c : chunks) {
        const int start = c * InstanceBatch::chunk_size;
        const IndexRange part = batch.matrices.index_range().drop_front(start).take_front(InstanceBatch::chunk_size);
        bool same = old && part.one_after_last() <= old->size();
        for (const int i : part) {
          const DupliObject &a = *batch.instances[i];
          if (old && i < old->size()) {
            const DupliObject &b = *old->instances[i];
            if (a.persistent_id[0] == b.persistent_id[0] && a.random_id == b.random_id &&
                std::memcmp(a.mat, b.mat, sizeof(a.mat)) == 0) {
              batch.matrices[i] = old->matrices[i];
              continue;
            }
          }
          same = false;
          batch.matrices[i].sync(float4x4(a.mat));
        }
        if (same) {
          batch.chunk_versions[c] = old->chunk_versions[c];
        }
      }
    });
  }

  entry->instancer = &instancer;
  entry->geometry = runtime.geometry_set_eval;
  entry->instances = &instances;
  entry->world_matrix = instancer.object_to_world();
  entry->name_hash = BLI_hash_string(instancer.id.name + 2);
  entry->transform_update = runtime.last_update_transform;
  entry->geometry_update = runtime.last_update_geometry;
  entry->depsgraph_update = DEG_get_update_count(draw_ctx.depsgraph);
  entry->collections = cache.collection_signatures(instances);
  entry->flat = DupliInstanceCache::has_flat_mesh_instances(instancer, instances);
  entry->direct_objects = entry->flat && duplilist.size() == instances.instances_num();
  DupliInstanceCache::refresh_attribute_geometry(*entry, *runtime.geometry_set_eval);
  for (DupliObject &dupli : duplilist) {
    if (entry->flat) {
      entry->flat = dupli.instance_data[0] == runtime.geometry_set_eval &&
                    dupli.instance_data[1] == nullptr && dupli.ob_data == dupli.ob->data;
      if (entry->flat) {
        const auto type =
            instances.references()[instances.reference_handles()[dupli.instance_idx[0]]].type();
        entry->flat = (dupli.level == 0 && type == bke::InstanceReference::Type::Object) ||
                      (dupli.level == 1 && type == bke::InstanceReference::Type::Collection);
      }
    }
    entry->direct_objects &= entry->flat && dupli.level == 0;
    for (const bke::GeometrySet *&owner : dupli.instance_data) {
      if (owner == runtime.geometry_set_eval) {
        owner = &entry->attribute_geometry;
      }
    }
  }
  for (InstanceBatch &batch : entry->batches) {
    batch.shared_attribute_owner = entry->flat;
  }
  if (ids && !unique_ids && entry->direct_objects) {
    update_duplicate_motion_history(*entry, prior ? prior->get() : nullptr, instances, raw_ids);
  }
  if (!ids && entry->direct_objects) {
    /* Ordinal IDs can silently follow another point after membership changes. Invalidate motion
     * for the affected prototype range when its sequence of IDs or input positions changed. */
    for (InstanceBatch &batch : entry->batches) {
      batch.ordinal_motion_history = DupliInstanceCache::new_motion_history(batch.version);
      if (!prior || !(*prior)->direct_objects) {
        continue;
      }
      const DupliObject &head = *batch.instances[0];
      for (const InstanceBatch &previous : (*prior)->batches) {
        if (previous.ordinal_motion_history == 0 || previous.size() != batch.size() ||
            previous.negative_scale != batch.negative_scale || previous.instances[0]->ob != head.ob ||
            previous.instances[0]->ob_data != head.ob_data) {
          continue;
        }
        bool same_members = true;
        auto old_instance = previous.instances.begin();
        for (const DupliObject *instance : batch.instances) {
          if (instance->persistent_id[0] != (*old_instance)->persistent_id[0] ||
              instance->instance_idx[0] != (*old_instance)->instance_idx[0]) {
            same_members = false;
            break;
          }
          ++old_instance;
        }
        if (same_members) {
          batch.ordinal_motion_history = previous.ordinal_motion_history;

        }
        break;
      }
    }
  }
  /* Both containers keep their element addresses when moved. The batches point into them. */
  entry->duplis.emplace<RecordList>(std::move(duplilist));
  DupliInstanceCache::Entry *result = entry.get();
  cache.entries.add_overwrite(DEG_get_original(&instancer)->id.session_uid, std::move(entry));
  return result;
}

namespace {
/**
 * Result of the per-object predicate passed to #foreach_obref_in_scene.
 * Controls two independent decisions: whether the object itself is drawn, and whether
 * its duplis (if any) are generated and iterated.
 */
enum class DrawFilter {
  /**
   * Draw this object. If it is an instancer, its duplis are walked and passed to the
   * predicate and draw callback in turn.
   */
  Draw,
  /**
   * Skip drawing this object, but still generate and iterate its duplis (if any).
   * A dupli may be visible when its instancer is not.
   */
  Skip,
  /**
   * Skip this object and its duplis. Used for instancers that the caller's filter rejects
   * or that can't be selected, so #object_duplilist is never called for them.
   *
   * Equivalent to #Skip when there are no duplis to cull (a dupli or an object without instances).
   */
  SkipRecursive,
};

/**
 * Whether `ob` would spawn duplis on the #foreach_obref_in_scene dupli path.
 *
 * Answers "does this object generate instances?"
 * without checking viewport-visibility of those instances.
 */
bool is_object_instancer(const Object &ob)
{
  return (ob.transflag & OB_DUPLI) || (ob.runtime->geometry_set_eval != nullptr);
}

/**
 * This shared function decides which objects are displayed/selectable.
 * As the logic involved here is fairly involved, avoid the checks between
 * drawing and selection diverging.
 *
 * The `check_select` argument applies some additional checks,
 * since there are times when an object may be drawn but not selectable,
 * however the reverse should never occur (hidden but selectable).
 *
 * This function should only be accessed via wrapper functions:
 *
 * - #draw_filter_from_viewport_object_for_draw
 * - #draw_filter_from_viewport_object_for_select
 *
 * \param dupli: The dupli `ob` was created from, null unless `ob` is a dupli.
 * \param object_filter_fn: Optional caller filter (may be null).
 * \param check_select: Also apply the selection checks (type exclusion & select-ability).
 */
DrawFilter draw_filter_from_viewport_object_impl(const DRWContext &draw_ctx,
                                                 Object &ob,
                                                 const DupliObject *dupli,
                                                 const DRW_ObjectFilterFn object_filter_fn,
                                                 void *object_filter_user_data,
                                                 const bool check_select)
{
  const View3D &v3d = *draw_ctx.v3d;

  /* The temporary object for a dupli takes its type from its data (a text's evaluated mesh is
   * `OB_MESH`), use the type of the object it instances so generated geometry follows its
   * object's toggles. For what else it copies from that object and the instancer,
   * see #DEG_iterator_temp_object_from_dupli. */
  const ObjectType ob_type = (dupli != nullptr) ? dupli->ob->type : ob.type;

  /* NOTE: checks returning `SkipRecursive` must run before those returning `Skip`,
   * an object rejected by both would otherwise walk its duplis.
   * The element select branch can `Skip` first, an object hits either it or the select-ability
   * check, never both. */

  /* Duplis skip the caller's filter, it already ran on their instancer. */
  if ((dupli == nullptr) && (object_filter_fn != nullptr)) {
    if (object_filter_fn(&ob, object_filter_user_data) == false) {
      return DrawFilter::SkipRecursive;
    }
  }

  if (check_select) {
    /* When selecting elements (pose-bones, edit-mode bones & meta-ball elements),
     * check for visibility not select-ability as the elements have their own selection
     * restriction flags.
     *
     * NOTE: this also ignores the object type & outliner select-ability for the object
     * (also when weight painting an object an armature in pose mode deforms).
     * What should happen here isn't well defined, keep as-is. */
    const bool use_element_select = ((draw_ctx.object_pose != nullptr) &&
                                     (ob.mode & OB_MODE_POSE)) ||
                                    (ob.mode & OB_MODE_EDIT);
    if (use_element_select) {
      if ((ob.base_flag & BASE_ENABLED_AND_VISIBLE_IN_DEFAULT_VIEWPORT) == 0) {
        return DrawFilter::Skip;
      }
    }
    else if (((ob.base_flag & BASE_SELECTABLE) == 0) ||
             ((dupli == nullptr) && ((v3d.object_type_exclude_select & (1 << ob_type)) != 0)))
    {
      /* Picking a dupli selects its instancer (they share a `select_id`),
       * so the duplis of an unselectable instancer are skipped too,
       * otherwise they block clicks on objects behind them.
       * A dupli's own type isn't checked as it's the instancer that's selected. */
      return DrawFilter::SkipRecursive;
    }
  }

  /* Only skips the object itself, a dupli may be visible when its instancer is not. */
  if (!BKE_object_is_visible_in_viewport_ex(&v3d, &ob, ob_type)) {
    return DrawFilter::Skip;
  }

  return DrawFilter::Draw;
}

/** Predicate for the viewport draw loop, see #draw_filter_from_viewport_object_impl. */
DrawFilter draw_filter_from_viewport_object_for_draw(const DRWContext &draw_ctx,
                                                     Object &ob,
                                                     const DupliObject *dupli)
{
  return draw_filter_from_viewport_object_impl(draw_ctx, ob, dupli, nullptr, nullptr, false);
}

/** Predicate for the selection loop, see #draw_filter_from_viewport_object_impl. */
DrawFilter draw_filter_from_viewport_object_for_select(const DRWContext &draw_ctx,
                                                       Object &ob,
                                                       const DupliObject *dupli,
                                                       const DRW_ObjectFilterFn object_filter_fn,
                                                       void *object_filter_user_data)
{
  return draw_filter_from_viewport_object_impl(
      draw_ctx, ob, dupli, object_filter_fn, object_filter_user_data, true);
}
}  // namespace

/**
 * Iterate the scene, invoking `draw_object_cb` for objects and duplis that
 * `should_draw_object_cb` accepts.
 *
 * \param draw_ctx: The active draw context; supplies depsgraph, evaluation mode, and
 * viewport state.
 *
 * \param should_draw_object_cb: Per-object predicate.
 * See #DrawFilter for return-value semantics.
 *
 * Invoked:
 * - Once per top-level scene object,
 *   but only when the object is either self-visible or has duplis to process;
 *   fully hidden non-instancers are short-circuited without a call.
 *   The `dupli` argument is null except for preview duplis.
 * - Once per dupli (or for a group of duplis with the same `InstancesKey`) on a temporary #Object,
 *   the `dupli` argument is the #DupliObject it was created from.
 *   On this path the return value controls only whether the dupli is drawn;
 *   #SkipRecursive has no extra effect.
 *
 * \param draw_object_cb: Callback to sync an `ObjectRef` (populate the engines to prepare for
 * drawing). A single `ObjectRef` can point to multiple compatible (same `InstancesKey`) `Object`
 * instances.
 */
static void foreach_obref_in_scene(
    DRWContext &draw_ctx,
    FunctionRef<DrawFilter(Object &, const DupliObject *dupli)> should_draw_object_cb,
    FunctionRef<void(ObjectRef &)> draw_object_cb)
{
  static CLG_LogRef log = {"draw.instance_cache"};
  DupliInstanceCache::Records duplis;
  Map<InstancesKey, VectorList<DupliObject *>> dupli_map;

  Object tmp_object;
  bke::ObjectRuntime tmp_runtime;

  Depsgraph *depsgraph = draw_ctx.depsgraph;
  eEvaluationMode eval_mode = DEG_get_mode(depsgraph);
  View3D *v3d = draw_ctx.v3d;

  DEGObjectIterSettings deg_iter_settings = {nullptr};
  deg_iter_settings.depsgraph = depsgraph;
  deg_iter_settings.flags = DEG_ITER_OBJECT_FLAG_LINKED_DIRECTLY |
                            DEG_ITER_OBJECT_FLAG_LINKED_VIA_SET;
  if (v3d && (v3d->flag2 & V3D_SHOW_VIEWER) && !v3d->viewer_path.path.is_empty()) {
    deg_iter_settings.viewer_path = &v3d->viewer_path;
  }

  DupliInstanceCache *cache = draw_ctx.is_select() || draw_ctx.is_depth() ||
                                      draw_ctx.mode == DRWContext::CUSTOM ||
                                      deg_iter_settings.viewer_path ?
                                  nullptr :
                                  draw_ctx.data->dupli_instance_cache;
  if (cache) {
    cache->begin_iteration(depsgraph);
  }

  auto draw_range = [&](Object *parent,
                        const VectorList<DupliObject *> &duplis,
                        bool negative_scale,
                        const InstanceBatch *batch) {
    DupliObject *first_dupli = duplis[0];
    if (evil::DEG_iterator_temp_object_from_dupli(
            parent, first_dupli, eval_mode, false, &tmp_object, &tmp_runtime) &&
        should_draw_object_cb(tmp_object, first_dupli) == DrawFilter::Draw)
    {
      tmp_object.light_linking = first_dupli->ob->light_linking;
      SET_FLAG_FROM_TEST(tmp_object.transflag, negative_scale, OB_NEG_SCALE);
      tmp_runtime.object_to_world = float4x4();
      tmp_runtime.world_to_object = float4x4();
#ifndef NDEBUG
      tmp_runtime.is_draw_dupli_reference_tmp_object = true;
#endif
      ObjectRef ob_ref = batch ? ObjectRef(tmp_object, parent, *batch) :
                                 ObjectRef(tmp_object, parent, duplis);
      draw_object_cb(ob_ref);
    }
    evil::DEG_iterator_temp_object_free_properties(first_dupli, &tmp_object);
  };

  auto draw_uncached = [&](Object *ob, auto &records) {
    dupli_map.clear();
    for (DupliObject &dupli : records) {
      if (!DEG_iterator_dupli_is_visible(&dupli, eval_mode)) {
        continue;
      }

      /* TODO: Optimize.
       * We can't check the dupli.ob since visibility may be different than the dupli itself.
       * But we should be able to check the dupli visibility without creating a temp object. */
#if 0
      if (should_draw_object_cb(*dupli.ob, &dupli) != DrawFilter::Draw) {
        continue;
      }
#endif

      if (!supports_handle_ranges(&dupli, ob, draw_ctx)) {
        /* Sync the dupli as a single object. */
        if (!evil::DEG_iterator_temp_object_from_dupli(
                ob, &dupli, eval_mode, false, &tmp_object, &tmp_runtime) ||
            should_draw_object_cb(tmp_object, &dupli) != DrawFilter::Draw)
        {
          evil::DEG_iterator_temp_object_free_properties(&dupli, &tmp_object);
          continue;
        }

        tmp_object.light_linking = dupli.ob->light_linking;
        SET_FLAG_FROM_TEST(tmp_object.transflag, is_negative_m4(dupli.mat), OB_NEG_SCALE);
        tmp_object.runtime->object_to_world = float4x4(dupli.mat);
        tmp_object.runtime->world_to_object = invert(tmp_object.runtime->object_to_world);

        draw::ObjectRef ob_ref(&tmp_object, ob, &dupli);
        draw_object_cb(ob_ref);

        evil::DEG_iterator_temp_object_free_properties(&dupli, &tmp_object);
        continue;
      }

      InstancesFlags flags = InstancesFlags(0);
      {
        SET_FLAG_FROM_TEST(flags, is_negative_m4(dupli.mat), InstancesFlags::IsNegativeScale);
      }
      InstancesKey key(dupli.ob,
                       dupli.ob_data,
                       flags,
                       dupli.preview_base_geometry,
                       dupli.preview_instance_index);

      dupli_map.lookup_or_add_default(key).append(&dupli);
    }

    for (const auto &[key, instances] : dupli_map.items()) {
      draw_range(ob, instances, flag_is_set(key.flags, InstancesFlags::IsNegativeScale), nullptr);
    }
  };

  DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {

    if (!DEG_iterator_object_is_visible(eval_mode, ob)) {
      continue;
    }

    const int visibility = BKE_object_visibility(ob, eval_mode);
    const bool ob_visible = visibility & (OB_VISIBLE_SELF | OB_VISIBLE_PARTICLES);
    const bool instances_visible = (visibility & OB_VISIBLE_INSTANCES) && is_object_instancer(*ob);
    /* Don't create duplis from temporary preview objects, object_duplilist_preview already takes
     * care of everything. (See #146194, #146211) */
    const bool is_preview_dupli = data_.dupli_parent && data_.dupli_object_current;
    const bool process_duplis = instances_visible && !is_preview_dupli;

    /* Fully hidden non-instancers don't need a predicate call: the iterator has nothing
     * to do with them. Skip them before invoking the predicate. */
    if (!ob_visible && !process_duplis) {
      continue;
    }

    /* Decide drawability for the top-level object, then fall through to the dupli path. */
    const DrawFilter parent_filter = should_draw_object_cb(*ob, data_.dupli_object_current);

    if (parent_filter == DrawFilter::Draw && ob_visible) {
      /* NOTE: object_duplilist_preview is still handled by DEG_OBJECT_ITER,
       * dupli_parent and dupli_object_current won't be null for these. */
      ObjectRef ob_ref(ob, data_.dupli_parent, data_.dupli_object_current);
      draw_object_cb(ob_ref);
    }

    if (!process_duplis) {
      continue;
    }

    if (parent_filter == DrawFilter::SkipRecursive) {
      /* Filter rejected this instancer; skip its duplis entirely. */
      continue;
    }

    const bke::Instances *instances = cache && cache->enabled ?
                                          DupliInstanceCache::candidate_instances(*ob) :
                                          nullptr;
    DupliInstanceCache::Entry *verify_entry = nullptr;
    DupliInstanceCache::Entry *entry = instances ? cache->lookup(*ob, *instances, verify_entry) :
                                                 nullptr;
    if (entry) {
      cache->stats.hits++;
    }
    else {
      const double start = instances ? BLI_time_now_seconds() : 0.0;
      DupliInstanceCache::FlatRecords flat;
      if (instances && cache->flat_build_enabled && !deg_iter_settings.included_objects) {
        flat = try_object_duplilist_flat_mesh(*depsgraph, *ob);
      }
      if (!flat.is_empty() && CLOG_CHECK(&log, CLG_LEVEL_DEBUG)) {
        DupliList ordinary;
        object_duplilist(depsgraph, ob, nullptr, ordinary);
        bool equal = flat.size() == ordinary.size();
        if (equal) {
          auto record = flat.begin();
          for (const DupliObject &reference : ordinary) {
            if (!DupliInstanceCache::same_dupli_record(*record, reference) ||
                !std::ranges::equal(record->instance_idx, reference.instance_idx) ||
                !std::ranges::equal(record->instance_data, reference.instance_data))
            {
              equal = false;
              break;
            }
            ++record;
          }
        }
        if (equal) {
          CLOG_DEBUG(&log, "Flat mesh instance records matched ordinary expansion for %s",
                     ob->id.name + 2);
        }
        else {
          CLOG_ERROR(&log, "Flat mesh instance records differ from ordinary expansion for %s",
                     ob->id.name + 2);
          flat = {};
        }
      }
      if (!flat.is_empty()) {
        CLOG_INFO(&log, "Built flat mesh instance records for %s", ob->id.name + 2);
        duplis.emplace<DupliInstanceCache::FlatRecords>(std::move(flat));
      }
      else {
        DupliList *list = std::get_if<DupliList>(&duplis);
        if (!list) {
          list = &duplis.emplace<DupliList>();
        }
        list->clear();
        object_duplilist(depsgraph, ob, deg_iter_settings.included_objects, *list);
      }
      if (instances && DupliInstanceCache::records_num(duplis) != 0) {
        if (verify_entry && cache->verify_evaluated_duplis(*verify_entry, *ob, *instances, duplis))
        {
          entry = verify_entry;
          cache->stats.hits++;
        }
        else {
          entry = std::visit(
              [&](auto &list) {
                return cache_mesh_instances(*cache, *ob, *instances, list, dupli_map, draw_ctx);
              },
              duplis);
        }
        cache->stats.build_ms += (BLI_time_now_seconds() - start) * 1000.0;
        cache->stats.unsupported += (entry == nullptr);
      }
    }

    if (entry) {
      entry->last_used = cache->iteration;
      /* These predicates depend only on shared prototype state and the cached no_draw bit,
       * which was checked for every instance when building the range. */
      const bool can_draw_batches = std::ranges::all_of(entry->batches, [&](const InstanceBatch &batch) {
        const DupliObject *first = batch.instances[0];
        return DEG_iterator_dupli_is_visible(first, eval_mode) &&
               supports_handle_ranges(first, ob, draw_ctx);
      });
      if (can_draw_batches) {
        cache->stats.instances += DupliInstanceCache::records_num(entry->duplis);
        for (const InstanceBatch &batch : entry->batches) {
          draw_range(ob, batch.instances, batch.negative_scale, &batch);
        }
        continue;
      }
      cache->stats.visibility_fallbacks++;
    }

    std::visit([&](auto &list) { draw_uncached(ob, list); }, entry ? entry->duplis : duplis);
  }
  DEG_OBJECT_ITER_END;
  if (cache) {
    cache->end_iteration();
  }
}

}  // namespace draw

/** \} */

/* -------------------------------------------------------------------- */
/** \name Garbage Collection
 * \{ */

void DRW_cache_free_old_batches(Main *bmain)
{
  using namespace blender::draw;
  Scene *scene;
  static int lasttime = 0;
  int ctime = int(BLI_time_now_seconds());

  if (U.vbotimeout == 0 || (ctime - lasttime) < U.vbocollectrate || ctime == lasttime) {
    return;
  }

  lasttime = ctime;

  for (scene = bmain->scenes.first(); scene; scene = static_cast<Scene *>(scene->id.next)) {
    for (ViewLayer &view_layer : scene->view_layers) {
      Depsgraph *depsgraph = BKE_scene_get_depsgraph(scene, &view_layer);
      if (depsgraph == nullptr) {
        continue;
      }
      /* Skip depsgraphs that may still hold dangling IDs from before their last rebuild
       * (e.g. an inactive view layer), to avoid dereferencing freed data below. */
      if (!DEG_is_fully_evaluated(depsgraph)) {
        continue;
      }

      /* TODO(fclem): This is not optimal since it iter over all dupli instances.
       * In this case only the source object should be tagged. */
      DEGObjectIterSettings deg_iter_settings = {nullptr};
      deg_iter_settings.depsgraph = depsgraph;
      deg_iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
      DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {
        DRW_batch_cache_free_old(ob, ctime);
      }
      DEG_OBJECT_ITER_END;
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Rendering (DRW_engines)
 * \{ */

static void drw_engines_cache_populate(draw::ObjectRef &ref,
                                       DupliCacheManager &dupli_cache,
                                       ExtractionGraph &extraction)
{
  if (ref.is_dupli() == false) {
    draw::drw_batch_cache_validate(ref.object);
  }
  else {
    dupli_cache.try_add(ref);
  }

  DRWContext &ctx = drw_get();
  ctx.view_data_active->foreach_enabled_engine(
      [&](DrawEngine &instance) { instance.object_sync(ref, *DRW_manager_get()); });

  /* TODO: in the future it would be nice to generate once for all viewports.
   * But we need threaded DRW manager first. */
  if (ref.is_dupli() == false) {
    draw::drw_batch_cache_generate_requested(ref.object, *extraction.graph);
  }
  /* Batch generation for duplis happens after iter_callback. */
}

static constexpr size_t deferred_tangent_result_budget = 64 * 1024 * 1024;

bool DRWContext::reserve_deferred_tangent_result(const size_t bytes)
{
  if (bytes > tangent_result_budget_remaining_) {
    tangent_result_fallback_bytes_ += bytes;
    return false;
  }
  tangent_result_budget_remaining_ -= bytes;
  return true;
}

void DRWContext::sync(iter_callback_t iter_callback)
{
  const bool capture = performance_metrics_.valid;
  double phase_start = capture ? BLI_time_now_seconds() : 0.0;

  /* Enable modules and init for next sync. */
  data->modules_begin_sync();
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_modules_begin_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  DupliCacheManager dupli_handler;
  ExtractionGraph extraction;
  tangent_result_budget_remaining_ = deferred_tangent_result_budget;
  tangent_result_fallback_bytes_ = 0;

  /* Custom callback defines the set of object to sync. */
  iter_callback(dupli_handler, extraction);
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_object_iteration_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  dupli_handler.extract_all(extraction);
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_dupli_extraction_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }
  for (Object *object : this->delayed_extraction) {
    draw::drw_batch_cache_generate_requested_evaluated_mesh_or_curve(object, *extraction.graph);
  }
  this->delayed_extraction.clear();
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_delayed_extraction_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  extraction.work_and_wait();
  const size_t deferred_tangent_bytes = deferred_tangent_result_budget -
                                        tangent_result_budget_remaining_;
  tangent_result_budget_remaining_ = 0;
  if ((deferred_tangent_bytes || tangent_result_fallback_bytes_) &&
      std::getenv("BLENDER_EEVEE_TANGENT_BUDGET_LOG"))
  {
    std::fprintf(stderr,
                 "Draw tangent budget frame=%d budget_bytes=%zu deferred_bytes=%zu "
                 "fallback_bytes=%zu\n",
                 scene->r.cfra,
                 deferred_tangent_result_budget,
                 deferred_tangent_bytes,
                 tangent_result_fallback_bytes_);
  }
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_extraction_wait_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  DRW_curves_update(*view_data_active->manager);
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_curves_update_ms = (phase_end - phase_start) * 1000.0;
  }
}

void DRWContext::engines_init_and_sync(iter_callback_t iter_callback)
{
  double start_time = BLI_time_now_seconds();
  const bool capture = performance_metrics_.valid;
  double phase_start = start_time;

  view_data_active->foreach_enabled_engine([&](DrawEngine &instance) { instance.init(); });
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_engine_init_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  view_data_active->manager->begin_sync(this->obact);
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_manager_begin_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  view_data_active->foreach_enabled_engine([&](DrawEngine &instance) { instance.begin_sync(); });
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_engine_begin_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  sync(iter_callback);

  if (capture) {
    phase_start = BLI_time_now_seconds();
  }

  view_data_active->foreach_enabled_engine([&](DrawEngine &instance) { instance.end_sync(); });
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_engine_end_ms = (phase_end - phase_start) * 1000.0;
    phase_start = phase_end;
  }

  view_data_active->manager->end_sync();
  if (capture) {
    const double phase_end = BLI_time_now_seconds();
    performance_metrics_.sync_manager_end_ms = (phase_end - phase_start) * 1000.0;
    performance_metrics_.instance_cache = instance_cache_statistics_get();
  }

  last_sync_time_ = float(BLI_time_now_seconds() - start_time);
}

/**
 * The render border is relative to the camera frame, which is rotated on screen when the camera
 * view is rolled. Engines can only render an axis aligned region, so they render the expanded
 * bounds of the rotated border. This masks out the pixels outside the border.
 */
static void drw_render_border_mask(const DRWContext &ctx)
{
  const View3D *v3d = ctx.v3d;
  const RegionView3D *rv3d = ctx.rv3d;

  /* Check if we need to do any render border masking. */
  if (v3d == nullptr || rv3d == nullptr || rv3d->persp != RV3D_CAMOB || v3d->camera == nullptr ||
      rv3d->camroll == 0.0f)
  {
    return;
  }

  bool uses_render_border = false;
  ctx.view_data_active->foreach_enabled_engine(
      [&](DrawEngine &instance) { uses_render_border |= instance.uses_render_border(); });
  if (!uses_render_border) {
    return;
  }

  rctf border, unrolled_border;
  if (!BKE_camera_view_render_border(ctx.scene,
                                     ctx.depsgraph,
                                     v3d,
                                     rv3d,
                                     int(ctx.size.x),
                                     int(ctx.size.y),
                                     &border,
                                     &unrolled_border))
  {
    return;
  }

  float roll_angle = rv3d->camroll;
  if ((rv3d->rflag & RV3D_FLIP_X) != 0) {
    roll_angle = -roll_angle;
  }

  /* Compute corners of the render border. */
  const float2 pivot = ctx.size * 0.5f;
  const float2x2 roll = math::from_rotation<float2x2>(math::AngleRadian(roll_angle));
  const float2 corner[4] = {
      pivot + roll * (float2(unrolled_border.xmin, unrolled_border.ymin) - pivot),
      pivot + roll * (float2(unrolled_border.xmax, unrolled_border.ymin) - pivot),
      pivot + roll * (float2(unrolled_border.xmax, unrolled_border.ymax) - pivot),
      pivot + roll * (float2(unrolled_border.xmin, unrolled_border.ymax) - pivot),
  };

  GPU_debug_group_begin("RenderBorderMask");

  gpu::FrameBuffer *previous_fb = GPU_framebuffer_active_get();

  DefaultFramebufferList *dfbl = ctx.viewport_framebuffer_list_get();
  GPU_framebuffer_viewport_reset(dfbl->default_fb);
  GPU_framebuffer_bind(dfbl->default_fb);

  GPU_matrix_push_projection();
  GPU_matrix_push();
  GPU_matrix_identity_set();
  GPU_matrix_ortho_set(0.0f, ctx.size.x, 0.0f, ctx.size.y, -1.0f, 1.0f);

  /* Replace the RGBA and depth pixels without blending. */
  GPU_blend(GPU_BLEND_NONE);
  GPU_depth_test(GPU_DEPTH_ALWAYS);
  GPU_depth_mask(true);
  GPU_color_mask(true, true, true, true);

  /* Scissor set to the expanded render border bounds. */
  rcti scissor;
  const rcti viewport_rect = {0, int(ctx.size.x), 0, int(ctx.size.y)};
  BLI_rcti_rctf_copy_floor(&scissor, &border);
  BLI_rcti_isect(&scissor, &viewport_rect, &scissor);
  GPU_scissor_test(true);
  GPU_scissor(scissor.xmin, scissor.ymin, BLI_rcti_size_x(&scissor), BLI_rcti_size_y(&scissor));

  GPU_apply_state();

  uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  immUniformColor4f(0.0f, 0.0f, 0.0f, 0.0f);

  /* Draw 4 quads to mask out the area outside the rotated border. */
  const float extend = 2.0f * (ctx.size.x + ctx.size.y);
  /* View space forward is -Z, and we have set the far plane at unit length. */
  const float far_z = -1.0f;

  immBegin(GPU_PRIM_TRIS, 6 * 4);
  for (const int i : IndexRange(4)) {
    const float2 v0 = corner[i];
    const float2 v1 = corner[(i + 1) % 4];
    const float2 tangent = math::normalize(v1 - v0);
    const float2 normal = float2(tangent.y, -tangent.x);
    const float2 quad[4] = {
        v0 - tangent * extend,
        v1 + tangent * extend,
        v1 + tangent * extend + normal * extend,
        v0 - tangent * extend + normal * extend,
    };
    for (const int j : {0, 1, 2, 0, 2, 3}) {
      immVertex3f(pos, quad[j].x, quad[j].y, far_z);
    }
  }
  immEnd();

  immUnbindProgram();

  GPU_scissor_test(false);

  GPU_matrix_pop();
  GPU_matrix_pop_projection();

  draw::command::StateSet::set();
  GPU_framebuffer_bind(previous_fb);

  GPU_debug_group_end();
}

void DRWContext::engines_draw_scene()
{
  double start_time = BLI_time_now_seconds();
  /* Start Drawing */
  draw::command::StateSet::set();

  const bool capture_engine_gpu =
      performance_metrics_.valid && this->mode == DRWContext::VIEWPORT &&
      view_data_active != nullptr && this->scene != nullptr &&
      (this->scene->eevee.performance_profiler_viewport_pause & 2) == 0 &&
      GPU_backend_get_type() == GPU_BACKEND_VULKAN && GPU_context_active_get() != nullptr;

  DRWViewData::PendingEngineGpuFrame gpu_frame;
  if (capture_engine_gpu) {
    gpu_frame.pool = gpu::TimestampPool::create();
    if (gpu_frame.pool) {
      gpu_frame.total_begin = gpu_frame.pool->timestamp_write(false);
    }
  }

  bool render_border_masked = false;

  view_data_active->foreach_enabled_engine([&](DrawEngine &instance) {
#ifdef __APPLE__
    if (G.debug & G_DEBUG_GPU) {
      /* Put each engine inside their own command buffers. */
      GPU_flush();
    }
#endif

    if (&instance == view_data_active->overlay.instance && this->mode == DRWContext::VIEWPORT) {
      /* Mask the render result before the overlay engine. */
      drw_render_border_mask(*this);
      render_border_masked = true;
    }

    int engine_begin = -1;
    int *begin_slot = nullptr;
    int *end_slot = nullptr;
    if (gpu_frame.pool) {
      if (&instance == view_data_active->eevee.instance) {
        begin_slot = &gpu_frame.eevee_begin;
        end_slot = &gpu_frame.eevee_end;
      }
      else if (&instance == view_data_active->overlay.instance) {
        begin_slot = &gpu_frame.overlay_begin;
        end_slot = &gpu_frame.overlay_end;
      }
      else if (&instance == view_data_active->compositor.instance) {
        begin_slot = &gpu_frame.compositor_begin;
        end_slot = &gpu_frame.compositor_end;
      }
      else if (&instance == view_data_active->grease_pencil.instance) {
        begin_slot = &gpu_frame.gpencil_begin;
        end_slot = &gpu_frame.gpencil_end;
      }
      if (begin_slot != nullptr) {
        engine_begin = gpu_frame.pool->timestamp_write(false);
        *begin_slot = engine_begin;
      }
    }

    GPU_debug_group_begin(instance.name_get().c_str());
    instance.draw(*DRW_manager_get());
    GPU_debug_group_end();

    if (gpu_frame.pool && end_slot != nullptr && engine_begin >= 0) {
      *end_slot = gpu_frame.pool->timestamp_write(false);
    }
  });

  if (!render_border_masked && this->mode == DRWContext::VIEWPORT) {
    drw_render_border_mask(*this);
  }

  if (gpu_frame.pool && gpu_frame.total_begin >= 0) {
    gpu_frame.total_end = gpu_frame.pool->timestamp_write(false);
    view_data_active->pending_engine_gpu_frames.append(std::move(gpu_frame));
    while (view_data_active->pending_engine_gpu_frames.size() > 6) {
      view_data_active->pending_engine_gpu_frames.remove(0);
    }
  }

  if (capture_engine_gpu && view_data_active != nullptr) {
    auto &pending = view_data_active->pending_engine_gpu_frames;
    for (int i = 0; i < pending.size();) {
      auto &pf = pending[i];
      pf.pool->timestamp_resolve(false);
      if (pf.pool->timestamp_is_ready() || pf.age >= 12) {
        double total_ms = 0.0;
        const bool ok_total = (pf.total_begin >= 0 && pf.total_end >= 0 &&
                               pf.pool->timestamp_duration(pf.total_begin, pf.total_end, total_ms));
        if (ok_total) {
          double eevee_ms = 0.0, overlay_ms = 0.0, comp_ms = 0.0, gp_ms = 0.0;
          if (pf.eevee_begin >= 0 && pf.eevee_end >= 0) {
            pf.pool->timestamp_duration(pf.eevee_begin, pf.eevee_end, eevee_ms);
          }
          if (pf.overlay_begin >= 0 && pf.overlay_end >= 0) {
            pf.pool->timestamp_duration(pf.overlay_begin, pf.overlay_end, overlay_ms);
          }
          if (pf.compositor_begin >= 0 && pf.compositor_end >= 0) {
            pf.pool->timestamp_duration(pf.compositor_begin, pf.compositor_end, comp_ms);
          }
          if (pf.gpencil_begin >= 0 && pf.gpencil_end >= 0) {
            pf.pool->timestamp_duration(pf.gpencil_begin, pf.gpencil_end, gp_ms);
          }
          view_data_active->last_gpu_total_viewport_ms = total_ms;
          view_data_active->last_gpu_eevee_ms = eevee_ms;
          view_data_active->last_gpu_overlay_ms = overlay_ms;
          view_data_active->last_gpu_compositor_ms = comp_ms;
          view_data_active->last_gpu_gpencil_ms = gp_ms;
          view_data_active->has_resolved_engine_gpu = true;
          pending.remove(i);
          continue;
        }
      }
      pf.age++;
      if (pf.age > 12) {
        pending.remove(i);
        continue;
      }
      i++;
    }
    if (view_data_active->has_resolved_engine_gpu) {
      performance_metrics_.has_cross_engine_gpu = true;
      performance_metrics_.gpu_total_viewport_ms = view_data_active->last_gpu_total_viewport_ms;
      performance_metrics_.gpu_eevee_ms = view_data_active->last_gpu_eevee_ms;
      performance_metrics_.gpu_overlay_ms = view_data_active->last_gpu_overlay_ms;
      performance_metrics_.gpu_compositor_ms = view_data_active->last_gpu_compositor_ms;
      performance_metrics_.gpu_gpencil_ms = view_data_active->last_gpu_gpencil_ms;
    }
  }

  /* Reset state after drawing */
  draw::command::StateSet::set();

  /* Fix 3D view "lagging" on APPLE and WIN32+NVIDIA. (See #56996, #61474) */
  if (GPU_type_matches_ex(GPU_DEVICE_ANY, GPU_OS_ANY, GPU_DRIVER_ANY, GPU_BACKEND_OPENGL)) {
    GPU_flush();
  }

  last_submission_time_ = float(BLI_time_now_seconds() - start_time);
  if (performance_metrics_.valid) {
    performance_metrics_.submission_engine_draw_ms = double(last_submission_time_) * 1000.0;
  }
}

void DRWContext::performance_sync_begin(const double sync_start_time)
{
  performance_metrics_ = {};
  performance_sync_start_time_ = sync_start_time;
}

void DRWContext::performance_capture_enable()
{
  /* Only the regular 3D viewport and viewport-image-render paths publish Eevee telemetry.
   * XR, generic offscreen, selection, depth, and custom loops have different
   * ownership/lifecycle semantics. */
  if (!ELEM(mode, VIEWPORT, VIEWPORT_RENDER) || view_data_active == nullptr) {
    return;
  }

  view_data_active->foreach_enabled_engine([&](DrawEngine &instance) {
    performance_metrics_.valid |= instance.performance_capture_requested(*this);
  });
  if (performance_metrics_.valid) {
    performance_metrics_.sync_engine_setup_ms =
        (BLI_time_now_seconds() - performance_sync_start_time_) * 1000.0;
    if (depsgraph != nullptr) {
      const std::optional<double> evaluation_time = DEG_get_last_evaluation_time(depsgraph);
      performance_metrics_.has_last_evaluation = evaluation_time.has_value();
      performance_metrics_.last_evaluation_ms = evaluation_time.value_or(0.0) * 1000.0;
      performance_metrics_.depsgraph_eval_serial = DEG_get_update_count(depsgraph);
    }
  }
}

InstanceCacheStats DRWContext::instance_cache_statistics_get() const
{
  InstanceCacheStats stats = data->dupli_instance_cache->stats;
  view_data_active->manager->instance_cache_stats(stats);
  return stats;
}

void DRWContext::performance_sync_end()
{
  const double sync_total_ms = (BLI_time_now_seconds() - performance_sync_start_time_) * 1000.0;
  /* Keep the inexpensive root timing available to the existing View3D overlay even when detailed
   * profiler capture is disabled. */
  last_sync_time_ = float(sync_total_ms / 1000.0);
  if (performance_metrics_.valid) {
    performance_metrics_.sync_total_ms = sync_total_ms;
  }
}

void DRWContext::performance_submission_end(const double total_ms,
                                            const double framebuffer_ms,
                                            const double callbacks_pre_ms,
                                            const double engine_draw_ms,
                                            const double callbacks_post_ms,
                                            const double framebuffer_restore_ms)
{
  /* Keep the inexpensive root timing available to the existing View3D overlay even when detailed
   * profiler capture is disabled. */
  last_submission_time_ = float(total_ms / 1000.0);
  if (!performance_metrics_.valid) {
    return;
  }

  performance_metrics_.submission_total_ms = total_ms;
  performance_metrics_.submission_framebuffer_ms = framebuffer_ms;
  performance_metrics_.submission_callbacks_pre_ms = callbacks_pre_ms;
  performance_metrics_.submission_engine_draw_ms = engine_draw_ms;
  performance_metrics_.submission_callbacks_post_ms = callbacks_post_ms;
  performance_metrics_.submission_framebuffer_restore_ms = framebuffer_restore_ms;

  view_data_active->foreach_enabled_engine(
      [&](DrawEngine &instance) { instance.performance_frame_end(performance_metrics_); });
}

void DRW_draw_region_engine_info(int xoffset, int *yoffset, int line_height)
{
  DRWContext &ctx = drw_get();
  ctx.view_data_active->foreach_enabled_engine([&](DrawEngine &instance) {
    if (instance.info[0] != '\0') {
      const char *buf_step = IFACE_(instance.info);
      do {
        const char *buf = buf_step;
        buf_step = BLI_strchr_or_end(buf, '\n');
        const int buf_len = buf_step - buf;
        *yoffset -= line_height;
        BLF_draw_default(xoffset, *yoffset, 0.0f, buf, buf_len);
      } while (*buf_step ? ((void)buf_step++, true) : false);
    }
  });
}

void DRWContext::enable_engines(bool gpencil_engine_needed, RenderEngineType *render_engine_type)
{
  DRWViewData &view_data = *this->view_data_active;

  SpaceLink *space_data = this->space_data;
  if (space_data && space_data->spacetype == SPACE_IMAGE) {
    if (DRW_engine_external_acquire_for_image_editor(this)) {
      view_data.external.set_used(true);
    }
    else {
      view_data.image.set_used(true);
    }
    view_data.overlay.set_used(true);
    return;
  }

  if (space_data && space_data->spacetype == SPACE_NODE) {
    /* Only enable when drawing the space image backdrop. */
    SpaceNode *snode = reinterpret_cast<SpaceNode *>(space_data);
    if ((snode->flag & SNODE_BACKDRAW) != 0) {
      view_data.image.set_used(true);
      view_data.overlay.set_used(true);
    }
    return;
  }

  if (ELEM(this->mode, DRWContext::SELECT_OBJECT, DRWContext::SELECT_OBJECT_MATERIAL)) {
    view_data.grease_pencil.set_used(gpencil_engine_needed);
    view_data.object_select.set_used(true);
    return;
  }

  if (ELEM(this->mode, DRWContext::SELECT_EDIT_MESH)) {
    view_data.edit_select.set_used(true);
    return;
  }

  if (ELEM(this->mode, DRWContext::DEPTH, DRWContext::DEPTH_ACTIVE_OBJECT)) {
    view_data.grease_pencil.set_used(gpencil_engine_needed);
    view_data.overlay.set_used(true);
    return;
  }

  /* Regular V3D drawing. */
  {
    const eDrawType drawtype = eDrawType(this->v3d->shading.type);
    const bool use_xray = XRAY_ENABLED(this->v3d);

    /* Base engine. */
    switch (drawtype) {
      case OB_WIRE:
      case OB_SOLID:
        view_data.workbench.set_used(true);
        break;
      case OB_MATERIAL:
      case OB_RENDER:
      default:
        if (render_engine_type == &DRW_engine_viewport_eevee_type) {
          view_data.eevee.set_used(true);
        }
        else if (render_engine_type == &DRW_engine_viewport_workbench_type) {
          view_data.workbench.set_used(true);
        }
        else if ((render_engine_type->flag & RE_INTERNAL) == 0) {
          view_data.external.set_used(true);
        }
        else {
          BLI_assert_unreachable();
        }
        break;
    }

    if ((drawtype >= OB_SOLID) || !use_xray) {
      view_data.grease_pencil.set_used(gpencil_engine_needed);
    }

    view_data.compositor.set_used(is_viewport_compositor_used());

    view_data.overlay.set_used(true);

#ifdef WITH_DRAW_DEBUG
    if (G.debug_value == 31) {
      view_data.edit_select_debug.set_used(true);
    }
#endif
  }
}

void DRWContext::engines_data_validate()
{
  DRW_view_data_free_unused(this->view_data_active);
}

static bool gpencil_object_is_excluded(View3D *v3d)
{
  if (v3d) {
    return ((v3d->object_type_exclude_viewport & (1 << OB_GREASE_PENCIL)) != 0);
  }
  return false;
}

static bool gpencil_any_exists(Depsgraph *depsgraph)
{
  return (DEG_id_type_any_exists(depsgraph, ID_GD_LEGACY) ||
          DEG_id_type_any_exists(depsgraph, ID_GP));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Callbacks
 * \{ */

#ifdef WITH_XR_OPENXR
static void drw_callbacks_xr(DRWContext &draw_ctx, const int cb_type)
{
  /* XR-specific callbacks (controllers and custom draw functions). */
  const View3D *v3d = draw_ctx.v3d;

  if ((v3d->flag2 & V3D_XR_SHOW_CONTROLLERS) != 0) {
    ARegionType *art = WM_xr_surface_controller_region_type_get();
    if (art) {
      ED_region_surface_draw_cb_draw(draw_ctx.evil_C, art, cb_type);
    }
  }
  if ((v3d->flag2 & V3D_XR_SHOW_CUSTOM_OVERLAYS) != 0) {
    SpaceType *st = BKE_spacetype_from_id(SPACE_VIEW3D);
    if (st) {
      ARegionType *art = BKE_regiontype_from_id(st, RGN_TYPE_XR);
      if (art) {
        ED_region_surface_draw_cb_draw(draw_ctx.evil_C, art, cb_type);
      }
    }
  }
}
#endif

static void drw_callbacks_pre_scene(DRWContext &draw_ctx)
{
  if (draw_ctx.evil_C == nullptr) {
    return;
  }

  const RegionView3D *rv3d = draw_ctx.rv3d;

  GPU_matrix_projection_set(rv3d->winmat);
  GPU_matrix_set(rv3d->viewmat);

  draw::command::StateSet::set();
  DRW_submission_start();

  if (draw_ctx.mode != DRWContext::VIEWPORT_XR) {
    /* Regular View3D region pre-view callbacks. */
    ED_region_draw_cb_draw(draw_ctx.evil_C, draw_ctx.region, REGION_DRAW_PRE_VIEW);

    /* View3D XR session mirror pre-view callbacks. */
#ifdef WITH_XR_OPENXR
    if ((draw_ctx.v3d->flag & V3D_XR_SESSION_MIRROR) != 0) {
      drw_callbacks_xr(draw_ctx, REGION_DRAW_PRE_VIEW);
    }
#endif
  }
#ifdef WITH_XR_OPENXR
  else {
    /* XR surface pre-view callbacks. */
    drw_callbacks_xr(draw_ctx, REGION_DRAW_PRE_VIEW);
  }
#endif

  DRW_submission_end();

  /* State is reset later at the beginning of `draw_ctx.engines_draw_scene()`. */
}

static void drw_callbacks_post_scene_view3d(DRWContext &draw_ctx)
{
  Depsgraph *depsgraph = draw_ctx.depsgraph;
  ARegion *region = draw_ctx.region;
  RegionView3D *rv3d = draw_ctx.rv3d;
  View3D *v3d = draw_ctx.v3d;

  const bool do_annotations = draw_show_annotation();

  DefaultFramebufferList *dfbl = DRW_context_get()->viewport_framebuffer_list_get();

  GPU_framebuffer_bind(dfbl->overlay_fb);

  GPU_matrix_projection_set(rv3d->winmat);
  GPU_matrix_set(rv3d->viewmat);

  /* annotations - temporary drawing buffer (3d space) */
  /* XXX: Or should we use a proper draw/overlay engine for this case? */
  if (do_annotations) {
    GPU_depth_test(GPU_DEPTH_NONE);
    /* XXX: as `scene->gpd` is not copied for copy-on-eval yet. */
    ED_annotation_draw_view3d(DEG_get_input_scene(depsgraph), depsgraph, v3d, region, true);
    GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
  }

  if (draw_ctx.evil_C) {
    GPU_depth_test(GPU_DEPTH_NONE);
    /* Apply state for callbacks. */
    GPU_apply_state();

    ED_region_draw_cb_draw(draw_ctx.evil_C, draw_ctx.region, REGION_DRAW_POST_VIEW);

    /* View3D XR mirror view. */
#ifdef WITH_XR_OPENXR
    if ((v3d->flag & V3D_XR_SESSION_MIRROR) != 0) {
      drw_callbacks_xr(draw_ctx, REGION_DRAW_POST_VIEW);
    }
#endif

    /* Callback can be nasty and do whatever they want with the state.
     * Don't trust them! */
    draw::command::StateSet::set();

    /* Needed so gizmo isn't occluded. */
    if ((v3d->gizmo_flag & V3D_GIZMO_HIDE) == 0) {
      GPU_depth_test(GPU_DEPTH_NONE);
      DRW_draw_gizmo_3d(draw_ctx.evil_C, region);
    }

    GPU_depth_test(GPU_DEPTH_NONE);
    DRW_draw_region_info(draw_ctx.evil_C, region);

    /* Annotations - temporary drawing buffer (screen-space). */
    /* XXX: Or should we use a proper draw/overlay engine for this case? */
    if (((v3d->flag2 & V3D_HIDE_OVERLAYS) == 0) && (do_annotations)) {
      GPU_depth_test(GPU_DEPTH_NONE);
      /* XXX: as `scene->gpd` is not copied for copy-on-eval yet */
      ED_annotation_draw_view3d(DEG_get_input_scene(depsgraph), depsgraph, v3d, region, false);
    }

    if ((v3d->gizmo_flag & V3D_GIZMO_HIDE) == 0) {
      /* Draw 2D after region info so we can draw on top of the camera passepartout overlay.
       * 'DRW_draw_region_info' sets the projection in pixel-space. */
      GPU_depth_test(GPU_DEPTH_NONE);
      DRW_draw_gizmo_2d(draw_ctx.evil_C, region);
    }

    GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
  }
}

#ifdef WITH_XR_OPENXR
static void drw_callbacks_post_scene_xr_surface(DRWContext &draw_ctx)
{
  Depsgraph *depsgraph = draw_ctx.depsgraph;
  ARegion *region = draw_ctx.region;
  RegionView3D *rv3d = draw_ctx.rv3d;
  View3D *v3d = draw_ctx.v3d;

  if (v3d && ((v3d->flag2 & V3D_SHOW_ANNOTATION) != 0)) {
    GPU_depth_test(GPU_DEPTH_NONE);
    /* XXX: as `scene->gpd` is not copied for copy-on-eval yet */
    ED_annotation_draw_view3d(DEG_get_input_scene(depsgraph), depsgraph, v3d, region, true);
    GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
  }

  DefaultFramebufferList *dfbl = DRW_context_get()->viewport_framebuffer_list_get();

  draw::command::StateSet::set();

  GPU_framebuffer_bind(dfbl->overlay_fb);

  GPU_matrix_projection_set(rv3d->winmat);
  GPU_matrix_set(rv3d->viewmat);

  if (((v3d->flag2 & V3D_XR_SHOW_CONTROLLERS) != 0) ||
      ((v3d->flag2 & V3D_XR_SHOW_CUSTOM_OVERLAYS) != 0))
  {
    GPU_depth_test(GPU_DEPTH_NONE);
    GPU_apply_state();

    drw_callbacks_xr(draw_ctx, REGION_DRAW_POST_VIEW);

    draw::command::StateSet::set();
  }

  GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
}
#endif

static void drw_callbacks_post_scene(DRWContext &draw_ctx)
{

  /* State has been reset at the end `draw_ctx.engines_draw_scene()`. */
  DRW_submission_start();

  if (draw_ctx.mode != DRWContext::VIEWPORT_XR) {
    /* Regular View3D post-view callbacks. */
    drw_callbacks_post_scene_view3d(draw_ctx);
  }
#ifdef WITH_XR_OPENXR
  else {
    /* XR surface post-view callbacks. */
    drw_callbacks_post_scene_xr_surface(draw_ctx);
  }
#endif

  DRW_submission_end();

  draw::command::StateSet::set();
}

static void drw_callbacks_pre_scene_2D(DRWContext &draw_ctx)
{
  if (draw_ctx.evil_C) {
    draw::command::StateSet::set();
    DRW_submission_start();
    ED_region_draw_cb_draw(draw_ctx.evil_C, draw_ctx.region, REGION_DRAW_PRE_VIEW);
    DRW_submission_end();
  }

  /* State is reset later at the beginning of `draw_ctx.engines_draw_scene()`. */
}

static void drw_callbacks_post_scene_2D(DRWContext &draw_ctx, View2D &v2d)
{
  const bool do_annotations = draw_show_annotation();
  const bool do_draw_gizmos = (draw_ctx.space_data->spacetype != SPACE_IMAGE);

  /* State has been reset at the end `draw_ctx.engines_draw_scene()`. */

  DRW_submission_start();
  if (draw_ctx.evil_C) {
    DefaultFramebufferList *dfbl = DRW_context_get()->viewport_framebuffer_list_get();

    GPU_framebuffer_bind(dfbl->overlay_fb);

    GPU_depth_test(GPU_DEPTH_NONE);
    GPU_matrix_push_projection();

    wmOrtho2(v2d.cur.xmin, v2d.cur.xmax, v2d.cur.ymin, v2d.cur.ymax);

    if (do_annotations) {
      ED_annotation_draw_view2d(draw_ctx.evil_C, true);
    }

    GPU_depth_test(GPU_DEPTH_NONE);

    ED_region_draw_cb_draw(draw_ctx.evil_C, draw_ctx.region, REGION_DRAW_POST_VIEW);

    GPU_matrix_pop_projection();
    /* Callback can be nasty and do whatever they want with the state.
     * Don't trust them! */
    draw::command::StateSet::set();

    GPU_depth_test(GPU_DEPTH_NONE);

    if (do_annotations) {
      ED_annotation_draw_view2d(draw_ctx.evil_C, false);
    }
  }

  ED_region_pixelspace(draw_ctx.region);

  if (do_draw_gizmos) {
    GPU_depth_test(GPU_DEPTH_NONE);
    DRW_draw_gizmo_2d(draw_ctx.evil_C, draw_ctx.region);
  }

  DRW_submission_end();

  draw::command::StateSet::set();
}

DRWTextStore *DRW_text_cache_ensure()
{
  DRWContext &draw_ctx = drw_get();
  BLI_assert(draw_ctx.text_store_p);
  if (*draw_ctx.text_store_p == nullptr) {
    *draw_ctx.text_store_p = DRW_text_cache_create();
  }
  return *draw_ctx.text_store_p;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Main Draw Loops (DRW_draw)
 * \{ */

/**
 * Used for both regular and off-screen drawing.
 * The global `DRWContext` needs to be set before calling this function.
 */
static void drw_draw_render_loop_3d(DRWContext &draw_ctx, RenderEngineType *engine_type)
{
  using namespace blender::draw;
  Depsgraph *depsgraph = draw_ctx.depsgraph;
  View3D *v3d = draw_ctx.v3d;

  /* Check if scene needs to perform the populate loop */
  const bool internal_engine = (engine_type->flag & RE_INTERNAL) != 0;
  const bool draw_type_render = v3d->shading.type == OB_RENDER;
  const bool overlays_on = (v3d->flag2 & V3D_HIDE_OVERLAYS) == 0;
  const bool gpencil_engine_needed = DRW_render_check_grease_pencil(depsgraph, v3d);
  const bool do_populate_loop = internal_engine || overlays_on || !draw_type_render ||
                                gpencil_engine_needed;

  auto should_draw_object = [&](Object &ob, const DupliObject *dupli) -> DrawFilter {
    return draw_filter_from_viewport_object_for_draw(draw_ctx, ob, dupli);
  };

  const double sync_start_time = BLI_time_now_seconds();
  draw_ctx.performance_sync_begin(sync_start_time);
  draw_ctx.enable_engines(gpencil_engine_needed, engine_type);
  draw_ctx.engines_data_validate();
  draw_ctx.performance_capture_enable();
  draw_ctx.engines_init_and_sync([&](DupliCacheManager &duplis, ExtractionGraph &extraction) {
    /* Only iterate over objects for internal engines or when overlays are enabled */
    if (do_populate_loop) {
      foreach_obref_in_scene(draw_ctx, should_draw_object, [&](ObjectRef &ob_ref) {
        drw_engines_cache_populate(ob_ref, duplis, extraction);
      });
    }
  });
  draw_ctx.performance_sync_end();

  const double submission_start = BLI_time_now_seconds();
  const bool capture = draw_ctx.performance_capture_valid();
  double phase_start = capture ? submission_start : 0.0;

  /* No frame-buffer allowed before drawing. */
  BLI_assert(GPU_framebuffer_active_get() == GPU_framebuffer_back_get());
  GPU_framebuffer_bind(draw_ctx.default_framebuffer());
  GPU_framebuffer_clear_depth_stencil(draw_ctx.default_framebuffer(), 1.0f, 0xFF);
  const double framebuffer_end = capture ? BLI_time_now_seconds() : 0.0;
  const double framebuffer_ms = capture ? (framebuffer_end - phase_start) * 1000.0 : 0.0;

  if (capture) {
    phase_start = framebuffer_end;
  }
  drw_callbacks_pre_scene(draw_ctx);
  const double callbacks_pre_end = capture ? BLI_time_now_seconds() : 0.0;
  const double callbacks_pre_ms = capture ? (callbacks_pre_end - phase_start) * 1000.0 : 0.0;

  if (capture) {
    phase_start = callbacks_pre_end;
  }
  draw_ctx.engines_draw_scene();
  const double engine_draw_end = capture ? BLI_time_now_seconds() : 0.0;
  const double engine_draw_ms = capture ? (engine_draw_end - phase_start) * 1000.0 : 0.0;

  if (capture) {
    phase_start = engine_draw_end;
  }
  drw_callbacks_post_scene(draw_ctx);
  const double callbacks_post_end = capture ? BLI_time_now_seconds() : 0.0;
  const double callbacks_post_ms = capture ? (callbacks_post_end - phase_start) * 1000.0 : 0.0;

  if (capture) {
    phase_start = callbacks_post_end;
  }
  if (WM_draw_region_get_bound_viewport(draw_ctx.region)) {
    /* Don't unbind the frame-buffer yet in this case and let
     * GPU_viewport_unbind do it, so that we can still do further
     * drawing of action zones on top. */
  }
  else {
    GPU_framebuffer_restore();
  }
  const double framebuffer_restore_end = capture ? BLI_time_now_seconds() : 0.0;
  const double framebuffer_restore_ms = capture ?
                                            (framebuffer_restore_end - phase_start) * 1000.0 :
                                            0.0;
  const double submission_end = capture ? framebuffer_restore_end : BLI_time_now_seconds();
  const double submission_total_ms = (submission_end - submission_start) * 1000.0;
  draw_ctx.performance_submission_end(submission_total_ms,
                                      framebuffer_ms,
                                      callbacks_pre_ms,
                                      engine_draw_ms,
                                      callbacks_post_ms,
                                      framebuffer_restore_ms);
}

static void drw_draw_render_loop_2d(DRWContext &draw_ctx)
{
  Depsgraph *depsgraph = draw_ctx.depsgraph;
  ARegion *region = draw_ctx.region;

  /* TODO(jbakker): Only populate when editor needs to draw object.
   * for the image editor this is when showing UVs. */
  const bool do_populate_loop = (draw_ctx.space_data->spacetype == SPACE_IMAGE);

  draw_ctx.enable_engines();
  draw_ctx.engines_data_validate();
  draw_ctx.engines_init_and_sync([&](DupliCacheManager &duplis, ExtractionGraph &extraction) {
    /* Only iterate over objects when overlay uses object data. */
    if (do_populate_loop) {
      DEGObjectIterSettings deg_iter_settings = {nullptr};
      deg_iter_settings.depsgraph = depsgraph;
      deg_iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
      DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {
        draw::ObjectRef ob_ref(ob,
                               data_.dupli_object_current ? data_.dupli_parent : nullptr,
                               data_.dupli_object_current);
        drw_engines_cache_populate(ob_ref, duplis, extraction);
      }
      DEG_OBJECT_ITER_END;
    }
  });

  /* No frame-buffer allowed before drawing. */
  BLI_assert(GPU_framebuffer_active_get() == GPU_framebuffer_back_get());
  GPU_framebuffer_bind(draw_ctx.default_framebuffer());
  GPU_framebuffer_clear_depth_stencil(draw_ctx.default_framebuffer(), 1.0f, 0xFF);

  drw_callbacks_pre_scene_2D(draw_ctx);
  draw_ctx.engines_draw_scene();
  drw_callbacks_post_scene_2D(draw_ctx, region->v2d);

  if (WM_draw_region_get_bound_viewport(region)) {
    /* Don't unbind the frame-buffer yet in this case and let
     * GPU_viewport_unbind do it, so that we can still do further
     * drawing of action zones on top. */
  }
  else {
    GPU_framebuffer_restore();
  }
}

void DRW_draw_view(const bContext *C)
{
  Depsgraph *depsgraph = CTX_data_expect_evaluated_depsgraph(C);
  ARegion *region = CTX_wm_region(C);
  View3D *v3d = CTX_wm_view3d(C);
  GPUViewport *viewport = WM_draw_region_get_bound_viewport(region);

  DRWContext draw_ctx(DRWContext::VIEWPORT, depsgraph, viewport, C);
  draw_ctx.acquire_data();

  if (draw_ctx.v3d) {
    Scene *scene = DEG_get_evaluated_scene(depsgraph);
    RenderEngineType *engine_type = ED_view3d_engine_type(scene, draw_ctx.v3d->shading.type);

    draw_ctx.options.draw_background = (scene->r.alphamode == R_ADDSKY) ||
                                       (draw_ctx.v3d->shading.type != OB_RENDER);

    drw_draw_render_loop_3d(draw_ctx, engine_type);
  }
  else {
    drw_draw_render_loop_2d(draw_ctx);
  }
  if (v3d) {
    v3d->runtime.last_sync_time = draw_ctx.last_sync_time();
    v3d->runtime.last_submission_time = draw_ctx.last_submission_time();
  }
  draw_ctx.release_data();
}

void DRW_draw_render_loop_offscreen(Depsgraph *depsgraph,
                                    RenderEngineType *engine_type,
                                    ARegion *region,
                                    View3D *v3d,
                                    bContext *context,
                                    const bool is_image_render,
                                    const bool draw_background,
                                    const bool do_color_management,
                                    GPUOffScreen *ofs,
                                    GPUViewport *viewport)
{
  const bool is_xr_surface = ((v3d->flag & V3D_XR_SESSION_SURFACE) != 0);

  /* Create temporary viewport if needed or update the existing viewport. */
  GPUViewport *render_viewport = viewport;
  if (viewport == nullptr) {
    render_viewport = GPU_viewport_create();
  }

  GPU_viewport_bind_from_offscreen(render_viewport, ofs, is_xr_surface);

  /* Just here to avoid an assert but shouldn't be required in practice. */
  GPU_framebuffer_restore();

  /* TODO(fclem): We might want to differentiate between render preview and offscreen render in the
   * future. The later can do progressive rendering. */
  BLI_assert(is_xr_surface == !is_image_render);
  UNUSED_VARS_NDEBUG(is_image_render);
  DRWContext::Mode mode = is_xr_surface ? DRWContext::VIEWPORT_XR : DRWContext::VIEWPORT_RENDER;

  DRWContext draw_ctx(mode, depsgraph, render_viewport, context, region, v3d);
  draw_ctx.acquire_data();
  draw_ctx.options.draw_background = draw_background;

  drw_draw_render_loop_3d(draw_ctx, engine_type);

  draw_ctx.release_data();

  if (draw_background) {
    /* HACK(@fclem): In this case we need to make sure the final alpha is 1.
     * We use the blend mode to ensure that. A better way to fix that would
     * be to do that in the color-management shader. */
    GPU_offscreen_bind(ofs, false);
    GPU_clear_color(0.0f, 0.0f, 0.0f, 1.0f);
    /* Pre-multiply alpha over black background. */
    GPU_blend(GPU_BLEND_ALPHA_PREMULT);
  }

  GPU_matrix_identity_set();
  GPU_matrix_identity_projection_set();
  const bool do_overlays = (v3d->flag2 & V3D_HIDE_OVERLAYS) == 0 ||
                           ELEM(v3d->shading.type, OB_WIRE, OB_SOLID) ||
                           (ELEM(v3d->shading.type, OB_MATERIAL) &&
                            (v3d->shading.flag & V3D_SHADING_SCENE_WORLD) == 0) ||
                           (ELEM(v3d->shading.type, OB_RENDER) &&
                            (v3d->shading.flag & V3D_SHADING_SCENE_WORLD_RENDER) == 0);
  GPU_viewport_unbind_from_offscreen(render_viewport, ofs, do_color_management, do_overlays);

  if (draw_background) {
    /* Reset default. */
    GPU_blend(GPU_BLEND_NONE);
  }

  /* Free temporary viewport. */
  if (viewport == nullptr) {
    GPU_viewport_free(render_viewport);
  }
}

static bool depsgraph_contains_visible_grease_pencil_geometry(
    Depsgraph *depsgraph, const bool skip_grease_pencil_objects)
{
  using namespace blender::bke;
  bool found = false;
  DEG_foreach_ID(depsgraph, [&](const ID *id) {
    const ID *id_eval = DEG_get_evaluated_id(depsgraph, id);
    if (found) {
      return;
    }
    if (id_eval->id_type() == ID_OB) {
      const Object *ob = reinterpret_cast<const Object *>(id_eval);
      if (skip_grease_pencil_objects && ob->type == OB_GREASE_PENCIL) {
        return;
      }
      const bool is_self_visible = BKE_object_visibility(ob, DAG_EVAL_RENDER) & OB_VISIBLE_SELF;
      const bool contains_grease_pencil_geometry =
          ob->runtime->contained_geometry_types &
          uint16_t(1 << size_t(GeometryComponent::Type::GreasePencil));
      if (is_self_visible && contains_grease_pencil_geometry) {
        found = true;
      }
    }
  });
  return found;
}

bool DRW_render_check_grease_pencil(Depsgraph *depsgraph, View3D *v3d)
{
  if (v3d && gpencil_object_is_excluded(v3d)) {
    /* Grease pencil generated by other object types follows the visibility of their type,
     * the grease pencil objects themselves are hidden by the per object filter. */
    return depsgraph_contains_visible_grease_pencil_geometry(depsgraph, true);
  }

  if (gpencil_any_exists(depsgraph)) {
    return true;
  }

  return depsgraph_contains_visible_grease_pencil_geometry(depsgraph, false);
}

void DRW_render_gpencil(RenderEngine *engine, Depsgraph *depsgraph)
{
  using namespace blender::draw;
  /* This function should only be called if there are grease pencil objects,
   * especially important to avoid failing in background renders without GPU context. */
  BLI_assert(DRW_render_check_grease_pencil(depsgraph));

  Scene *scene = DEG_get_evaluated_scene(depsgraph);
  ViewLayer *view_layer = DEG_get_evaluated_view_layer(depsgraph);
  RenderResult *render_result = RE_engine_get_result(engine);
  RenderLayer *render_layer = RE_GetRenderLayer(render_result, view_layer->name);
  if (render_layer == nullptr) {
    return;
  }

  Render *render = engine->re;

  DRW_render_context_enable(render);

  DRWContext draw_ctx(DRWContext::RENDER, depsgraph, {engine->resolution_x, engine->resolution_y});
  draw_ctx.acquire_data();
  draw_ctx.options.draw_background = scene->r.alphamode == R_ADDSKY;

  /* Main rendering. */
  rctf view_rect;
  rcti render_rect;
  RE_GetViewPlane(render, &view_rect, &render_rect);
  if (BLI_rcti_is_empty(&render_rect)) {
    BLI_rcti_init(&render_rect, 0, draw_ctx.size[0], 0, draw_ctx.size[1]);
  }

  for (RenderView *render_view = render_result->views.first(); render_view != nullptr;
       render_view = render_view->next)
  {
    RE_SetActiveRenderView(render, render_view->name);
    gpencil::Engine::render_to_image(engine, render_layer, render_rect);
  }

  command::StateSet::set();

  GPU_depth_test(GPU_DEPTH_NONE);

  gpu::TexturePool::get().reset(true);

  draw_ctx.release_data();

  /* Restore Drawing area. */
  GPU_framebuffer_restore();

  DRW_render_context_disable(render);
}

void DRW_render_to_image(
    RenderEngine *engine,
    Depsgraph *depsgraph,
    std::function<void(RenderEngine *, RenderLayer *, const rcti)> render_view_cb,
    std::function<void(RenderResult *)> store_metadata_cb)
{
  using namespace blender::draw;
  Scene *scene = DEG_get_evaluated_scene(depsgraph);
  ViewLayer *view_layer = DEG_get_evaluated_view_layer(depsgraph);
  Render *render = engine->re;

  /* IMPORTANT: We don't support immediate mode in render mode!
   * This shall remain in effect until immediate mode supports
   * multiple threads. */

  /* Begin GPU workload Boundary */
  ScopedEeveeEngineTiming draw_setup(*render, bke::EeveeEngineStage::DrawSetup);
  GPU_render_begin();

  DRWContext draw_ctx(DRWContext::RENDER, depsgraph, {engine->resolution_x, engine->resolution_y});
  draw_ctx.acquire_data();
  draw_ctx.options.draw_background = scene->r.alphamode == R_ADDSKY;

  /* Main rendering. */
  rctf view_rect;
  rcti render_rect;
  RE_GetViewPlane(render, &view_rect, &render_rect);
  if (BLI_rcti_is_empty(&render_rect)) {
    BLI_rcti_init(&render_rect, 0, draw_ctx.size[0], 0, draw_ctx.size[1]);
  }

  /* Reset state before drawing */
  command::StateSet::set();

  /* set default viewport */
  GPU_viewport(0, 0, draw_ctx.size[0], draw_ctx.size[1]);

  /* Init render result. */
  draw_setup.finish();
  ScopedEeveeEngineTiming result_setup(*render, bke::EeveeEngineStage::ResultSetup);
  RenderResult *render_result = RE_engine_begin_result(engine,
                                                       0,
                                                       0,
                                                       draw_ctx.size[0],
                                                       draw_ctx.size[1],
                                                       view_layer->name,
                                                       /*RR_ALL_VIEWS*/ nullptr);
  RenderLayer *render_layer = render_result->layers.first();
  result_setup.finish();
  for (RenderView *render_view = render_result->views.first(); render_view != nullptr;
       render_view = render_view->next)
  {
    RE_SetActiveRenderView(render, render_view->name);
    render_view_cb(engine, render_layer, render_rect);
  }

  ScopedEeveeEngineTiming result_merge(*render, bke::EeveeEngineStage::ResultMerge);
  RE_engine_end_result(engine, render_result, false, false, false);

  store_metadata_cb(RE_engine_get_result(engine));
  result_merge.finish();

  ScopedEeveeEngineTiming cleanup(*render, bke::EeveeEngineStage::Cleanup);
  GPU_framebuffer_restore();

  gpu::TexturePool::get().reset(true);

  draw_ctx.release_data();
  DRW_cache_free_old_subdiv();

  /* End GPU workload Boundary */
  GPU_render_end();
}

void DRW_render_object_iter(
    RenderEngine *engine,
    Depsgraph *depsgraph,
    std::function<void(draw::ObjectRef &, RenderEngine *, Depsgraph *)> callback)
{
  using namespace blender::draw;

  DRWContext &draw_ctx = drw_get();

  /* Without a viewport there are no viewport settings to hide objects, draw everything. */
  auto should_draw_object_all = [](Object & /*ob*/, const DupliObject * /*dupli*/) -> DrawFilter {
    return DrawFilter::Draw;
  };
  auto should_draw_object_viewport = [&](Object &ob, const DupliObject *dupli) -> DrawFilter {
    return draw_filter_from_viewport_object_for_draw(draw_ctx, ob, dupli);
  };
  FunctionRef<DrawFilter(Object &, const DupliObject *)> should_draw_object =
      should_draw_object_viewport;
  if (draw_ctx.v3d == nullptr) {
    should_draw_object = should_draw_object_all;
  }

  draw_ctx.sync([&](DupliCacheManager &duplis, ExtractionGraph &extraction) {
    foreach_obref_in_scene(draw_ctx, should_draw_object, [&](ObjectRef &ob_ref) {
      if (ob_ref.is_dupli() == false) {
        draw::drw_batch_cache_validate(ob_ref.object);
      }
      else {
        duplis.try_add(ob_ref);
      }
      callback(ob_ref, engine, depsgraph);
      if (ob_ref.is_dupli() == false) {
        draw::drw_batch_cache_generate_requested(ob_ref.object, *extraction.graph);
      }
      /* Batch generation for duplis happens after iter_callback. */
    });
  });
}

void DRW_custom_pipeline_begin(DRWContext &draw_ctx, Depsgraph * /*depsgraph*/)
{
  draw_ctx.acquire_data();
  draw_ctx.data->modules_begin_sync();
}

void DRW_custom_pipeline_end(DRWContext &draw_ctx)
{
  GPU_framebuffer_restore();

  /* The use of custom pipeline in other thread using the same
   * resources as the main thread (viewport) may lead to data
   * races and undefined behavior on certain drivers. Using
   * GPU_finish to sync seems to fix the issue. (see #62997) */
  GPUBackendType type = GPU_backend_get_type();
  if (type == GPU_BACKEND_OPENGL) {
    GPU_finish();
  }

  gpu::TexturePool::get().reset(true);
  draw_ctx.release_data();
}

void DRW_cache_restart()
{
  using namespace blender::draw;
  DRWContext &draw_ctx = drw_get();
  draw_ctx.data->modules_exit();
  draw_ctx.acquire_data();
  draw_ctx.data->modules_begin_sync();
}

void DRW_render_set_time(RenderEngine *engine, Depsgraph *depsgraph, int frame, float subframe)
{
  DRWContext &draw_ctx = drw_get();
  RE_engine_frame_set(engine, frame, subframe);
  draw_ctx.scene = DEG_get_evaluated_scene(depsgraph);
  draw_ctx.view_layer = DEG_get_evaluated_view_layer(depsgraph);
}

static struct DRWSelectBuffer {
  gpu::FrameBuffer *framebuffer_depth_only;
  gpu::Texture *texture_depth;
} g_select_buffer = {nullptr};

static void draw_select_framebuffer_depth_only_setup(const int size[2])
{
  if (g_select_buffer.framebuffer_depth_only == nullptr) {
    g_select_buffer.framebuffer_depth_only = GPU_framebuffer_create("framebuffer_depth_only");
  }

  if ((g_select_buffer.texture_depth != nullptr) &&
      ((GPU_texture_width(g_select_buffer.texture_depth) != size[0]) ||
       (GPU_texture_height(g_select_buffer.texture_depth) != size[1])))
  {
    GPU_texture_free(g_select_buffer.texture_depth);
    g_select_buffer.texture_depth = nullptr;
  }

  if (g_select_buffer.texture_depth == nullptr) {
    eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT;
    g_select_buffer.texture_depth = GPU_texture_create_2d(
        "select_depth", size[0], size[1], 1, gpu::TextureFormat::SFLOAT_32_DEPTH, usage, nullptr);

    GPU_framebuffer_texture_attach(
        g_select_buffer.framebuffer_depth_only, g_select_buffer.texture_depth, 0, 0);

    GPU_framebuffer_check_valid(g_select_buffer.framebuffer_depth_only, nullptr);
  }
}

void DRW_draw_select_loop(Depsgraph *depsgraph,
                          ARegion *region,
                          View3D *v3d,
                          bool draw_surface,
                          bool /*use_nearest*/,
                          const bool do_material_sub_selection,
                          const rcti *rect,
                          DRW_SelectPassFn select_pass_fn,
                          void *select_pass_user_data,
                          DRW_ObjectFilterFn object_filter_fn,
                          void *object_filter_user_data)
{
  using namespace blender::draw;
  const int viewport_size[2] = {BLI_rcti_size_x(rect), BLI_rcti_size_y(rect)};

  const bool use_gpencil = !draw_surface && DRW_render_check_grease_pencil(depsgraph, v3d);

  DRWContext::Mode mode = do_material_sub_selection ? DRWContext::SELECT_OBJECT_MATERIAL :
                                                      DRWContext::SELECT_OBJECT;

  DRWContext draw_ctx(mode, depsgraph, viewport_size, nullptr, region, v3d);
  draw_ctx.acquire_data();
  draw_ctx.enable_engines(use_gpencil);
  draw_ctx.engines_data_validate();
  draw_ctx.engines_init_and_sync([&](DupliCacheManager &duplis, ExtractionGraph &extraction) {
    auto should_draw_object = [&](Object &ob, const DupliObject *dupli) -> DrawFilter {
      return draw_filter_from_viewport_object_for_select(
          draw_ctx, ob, dupli, object_filter_fn, object_filter_user_data);
    };

    foreach_obref_in_scene(draw_ctx, should_draw_object, [&](ObjectRef &ob_ref) {
      drw_engines_cache_populate(ob_ref, duplis, extraction);
    });
  });

  /* Setup frame-buffer. */
  draw_select_framebuffer_depth_only_setup(viewport_size);
  GPU_framebuffer_bind(g_select_buffer.framebuffer_depth_only);
  GPU_framebuffer_clear_depth(g_select_buffer.framebuffer_depth_only, 1.0f);

  /* WORKAROUND: Needed for Select-Next for keeping the same code-flow as Overlay-Next. */
  /* TODO(pragma37): Some engines retrieve the depth texture before this point (See #132922).
   * Check with @fclem. */
  BLI_assert(DRW_context_get()->viewport_texture_list_get()->depth == nullptr);
  DRW_context_get()->viewport_texture_list_get()->depth = g_select_buffer.texture_depth;

  drw_callbacks_pre_scene(draw_ctx);
  /* Only 1-2 passes. */
  while (true) {
    if (!select_pass_fn(DRW_SELECT_PASS_PRE, select_pass_user_data)) {
      break;
    }
    draw_ctx.engines_draw_scene();
    if (!select_pass_fn(DRW_SELECT_PASS_POST, select_pass_user_data)) {
      break;
    }
  }

  /* WORKAROUND: Do not leave ownership to the viewport list. */
  DRW_context_get()->viewport_texture_list_get()->depth = nullptr;

  draw_ctx.release_data();

  GPU_framebuffer_restore();
}

void DRW_draw_depth_loop(Depsgraph *depsgraph,
                         ARegion *region,
                         View3D *v3d,
                         GPUViewport *viewport,
                         const bool use_gpencil,
                         const bool use_only_selected,
                         const bool use_only_active_object)
{
  using namespace blender::draw;

  DRWContext draw_ctx(use_only_active_object ? DRWContext::DEPTH_ACTIVE_OBJECT : DRWContext::DEPTH,
                      depsgraph,
                      viewport,
                      nullptr,
                      region,
                      v3d);
  draw_ctx.acquire_data();
  draw_ctx.enable_engines(use_gpencil);
  draw_ctx.engines_init_and_sync([&](DupliCacheManager &duplis, ExtractionGraph &extraction) {
    auto should_draw_object = [&](Object &ob, const DupliObject *dupli) -> DrawFilter {
      if (const DrawFilter filter = draw_filter_from_viewport_object_for_draw(draw_ctx, ob, dupli);
          filter != DrawFilter::Draw)
      {
        return filter;
      }
      if (use_only_selected && !(ob.base_flag & BASE_SELECTED)) {
        return DrawFilter::Skip;
      }
      return DrawFilter::Draw;
    };

    if (use_only_active_object) {
      draw::ObjectRef ob_ref(draw_ctx.obact);
      drw_engines_cache_populate(ob_ref, duplis, extraction);
    }
    else {
      foreach_obref_in_scene(draw_ctx, should_draw_object, [&](ObjectRef &ob_ref) {
        drw_engines_cache_populate(ob_ref, duplis, extraction);
      });
    }
  });

  /* Setup frame-buffer. */
  gpu::Texture *depth_tx = GPU_viewport_depth_texture(viewport);
  gpu::FrameBuffer *depth_fb = nullptr;
  GPU_framebuffer_ensure_config(&depth_fb,
                                {
                                    GPU_ATTACHMENT_TEXTURE(depth_tx),
                                    GPU_ATTACHMENT_NONE,
                                });
  GPU_framebuffer_bind(depth_fb);
  GPU_framebuffer_clear_depth(depth_fb, 1.0f);

  draw_ctx.engines_draw_scene();

  /* TODO: Reading depth for operators should be done here. */

  GPU_framebuffer_restore();
  GPU_framebuffer_free(depth_fb);

  draw_ctx.release_data();
}

void DRW_draw_select_id(Depsgraph *depsgraph, ARegion *region, View3D *v3d)
{
  SELECTID_Context *sel_ctx = DRW_select_engine_context_get();
  GPUViewport *viewport = WM_draw_region_get_viewport(region);
  if (!viewport) {
    /* Selection engine requires a viewport.
     * TODO(@germano): This should be done internally in the engine. */
    sel_ctx->max_index_drawn_len = 1;
    return;
  }

  using namespace blender::draw;

  /* Make sure select engine gets the correct vertex size. */
  ui::theme::theme_set(SPACE_VIEW3D, RGN_TYPE_WINDOW);

  DRWContext draw_ctx(DRWContext::SELECT_EDIT_MESH, depsgraph, viewport, nullptr, region, v3d);
  draw_ctx.acquire_data();
  draw_ctx.enable_engines();
  draw_ctx.engines_init_and_sync([&](DupliCacheManager &duplis, ExtractionGraph &extraction) {
    for (Object *obj_eval : sel_ctx->objects) {
      draw::ObjectRef ob_ref(obj_eval);
      drw_engines_cache_populate(ob_ref, duplis, extraction);
    }

    if (RETOPOLOGY_ENABLED(v3d) && !XRAY_ENABLED(v3d)) {
      auto should_draw_object = [&](Object &ob, const DupliObject *dupli) -> DrawFilter {
        if (const DrawFilter filter = draw_filter_from_viewport_object_for_draw(
                draw_ctx, ob, dupli);
            filter != DrawFilter::Draw)
        {
          return filter;
        }
        if (ob.type != OB_MESH) {
          /* The iterator has evaluated meshes for all solid objects.
           * It also has non-mesh objects however, which are not supported here. */
          return DrawFilter::Skip;
        }
        if (DRW_object_is_in_edit_mode(&ob)) {
          /* Only background (non-edit) objects are used for occlusion. */
          return DrawFilter::Skip;
        }
        return DrawFilter::Draw;
      };

      foreach_obref_in_scene(draw_ctx, should_draw_object, [&](ObjectRef &ob_ref) {
        drw_engines_cache_populate(ob_ref, duplis, extraction);
      });
    }
  });

  draw_ctx.engines_draw_scene();

  draw_ctx.release_data();
}

bool DRW_draw_in_progress()
{
  return DRWContext::is_active();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Draw Manager State
 * \{ */

const DRWContext *DRW_context_get()
{
  return &drw_get();
}

bool DRWContext::is_playback() const
{
  if (this->evil_C == nullptr || this->depsgraph == nullptr) {
    return false;
  }

  /* Playback is owned by the screen that owns the animation timer, which can be a different
   * window from the viewport being drawn. Match the timer's input Scene instead of restricting
   * the query to the current screen; otherwise a second window of the same Scene falls back to
   * non-playback sampling and loses its playback peak attribution. */
  wmWindowManager *wm = CTX_wm_manager(this->evil_C);
  Scene *input_scene = DEG_get_input_scene(this->depsgraph);
  if (wm == nullptr || input_scene == nullptr) {
    return false;
  }

  for (wmWindow &window : wm->windows) {
    bScreen *screen = WM_window_get_active_screen(&window);
    if (screen == nullptr || screen->scrubbing) {
      continue;
    }
    Scene *playing_scene = ED_screen_find_playing_scene(screen, false);
    if (playing_scene == input_scene) {
      return true;
    }
  }
  return false;
}

bool DRWContext::is_navigating() const
{
  return (rv3d) && (rv3d->rflag & (RV3D_NAVIGATING | RV3D_PAINTING));
}

bool DRWContext::is_painting() const
{
  return (rv3d) && (rv3d->rflag & (RV3D_PAINTING));
}

bool DRWContext::is_transforming() const
{
  return (G.moving & (G_TRANSFORM_OBJ | G_TRANSFORM_EDIT)) != 0;
}

bool DRWContext::is_viewport_compositor_used() const
{
  if (!this->v3d || !this->rv3d) {
    return false;
  }

  return bke::compositor::is_viewport_compositor_enabled(*this->v3d, *this->rv3d) &&
         bke::compositor::is_enabled(*this->scene, bke::compositor::ExecutionMode::Preview);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name DRW_engines
 * \{ */

void DRW_engines_register()
{
  RE_engines_register(&DRW_engine_viewport_eevee_type);
  RE_engines_register(&DRW_engine_viewport_workbench_type);
}

void DRW_engines_free()
{
  eevee::Engine::free_static();
  workbench::Engine::free_static();
  draw::gpencil::Engine::free_static();
  image_engine::Engine::free_static();
  draw::overlay::Engine::free_static();
  draw::edit_select::Engine::free_static();
#ifdef WITH_DRAW_DEBUG
  draw::edit_select_debug::Engine::free_static();
#endif
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name DRW_module
 * \{ */

void DRW_module_init()
{
  using namespace blender::draw;
  /* setup callbacks */
  BKE_curve_batch_cache_dirty_tag_cb = DRW_curve_batch_cache_dirty_tag;
  BKE_curve_batch_cache_free_cb = DRW_curve_batch_cache_free;

  BKE_mesh_batch_cache_dirty_tag_cb = DRW_mesh_batch_cache_dirty_tag;
  BKE_mesh_batch_cache_free_cb = DRW_mesh_batch_cache_free;

  BKE_lattice_batch_cache_dirty_tag_cb = DRW_lattice_batch_cache_dirty_tag;
  BKE_lattice_batch_cache_free_cb = DRW_lattice_batch_cache_free;

  BKE_particle_batch_cache_dirty_tag_cb = DRW_particle_batch_cache_dirty_tag;
  BKE_particle_batch_cache_free_cb = DRW_particle_batch_cache_free;

  BKE_curves_batch_cache_dirty_tag_cb = DRW_curves_batch_cache_dirty_tag;
  BKE_curves_batch_cache_free_cb = DRW_curves_batch_cache_free;

  BKE_pointcloud_batch_cache_dirty_tag_cb = DRW_pointcloud_batch_cache_dirty_tag;
  BKE_pointcloud_batch_cache_free_cb = DRW_pointcloud_batch_cache_free;

  BKE_gsplat_batch_cache_dirty_tag_cb = DRW_gsplat_batch_cache_dirty_tag;
  BKE_gsplat_batch_cache_free_cb = DRW_gsplat_batch_cache_free;

  BKE_volume_batch_cache_dirty_tag_cb = DRW_volume_batch_cache_dirty_tag;
  BKE_volume_batch_cache_free_cb = DRW_volume_batch_cache_free;

  BKE_grease_pencil_batch_cache_dirty_tag_cb = DRW_grease_pencil_batch_cache_dirty_tag;
  BKE_grease_pencil_batch_cache_free_cb = DRW_grease_pencil_batch_cache_free;

  BKE_subsurf_modifier_free_gpu_cache_cb = DRW_subdiv_cache_free;
}

void DRW_module_exit()
{
  GPU_TEXTURE_FREE_SAFE(g_select_buffer.texture_depth);
  GPU_FRAMEBUFFER_FREE_SAFE(g_select_buffer.framebuffer_depth_only);

  DRW_shaders_free();
}

/** \} */

}  // namespace blender
