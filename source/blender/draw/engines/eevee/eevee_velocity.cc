/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * The velocity pass outputs motion vectors to use for either
 * temporal re-projection or motion blur.
 *
 * It is the module that tracks the objects between frames updates.
 */

#include <algorithm>
#include <limits>

#include "ANIM_animdata.hh"
#include "BKE_duplilist.hh"
#include "BKE_key.hh"
#include "BKE_mesh.hh"
#include "BKE_modifier.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"
#include "BKE_subdiv_modifier.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_time.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_anim_types.h"
#include "DNA_curve_types.h"
#include "DNA_modifier_types.h"
#include "DNA_node_types.h"
#include "DNA_particle_types.h"
#include "DNA_rigidbody_types.h"

#include "DRW_engine.hh"
#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include "draw_cache.hh"
#include "draw_cache_impl.hh"

#include "eevee_instance.hh"
#include "eevee_geometry_lines_graph.hh"
// #include "eevee_renderpasses.hh"
#include "eevee_shader.hh"
#include "eevee_velocity.hh"
#include "eevee_velocity_shared.hh"

#include "draw_common.hh"

namespace blender::eevee {

static ObjectKey velocity_object_key(const ObjectRef &object, int instance)
{
  const draw::InstanceBatch *batch = object.instance_batch();
  return ObjectKey(object, instance, batch ? batch->motion_history(instance) : 0);
}

/* Keep allocation decisions local to velocity. In particular, a snapshot buffer must not shrink
 * on every small topology change, and its history must never be discarded before consumption. */
static bool velocity_buffer_should_shrink(const int64_t used,
                                           const int64_t capacity,
                                           uint32_t &low_usage_count)
{
  if (used >= capacity / 4 + int64_t(capacity % 4 != 0)) {
    low_usage_count = 0;
    return false;
  }
  return ++low_usage_count >= 120;
}

static int64_t velocity_buffer_capacity(const int64_t used,
                                        const int64_t capacity,
                                        const int64_t minimum,
                                        const int64_t maximum,
                                        uint32_t &low_usage_count,
                                        const int64_t max_growth = std::numeric_limits<int64_t>::max())
{
  BLI_assert(used >= 0 && used <= maximum && minimum > 0 && minimum <= maximum && max_growth > 0);
  const int64_t required = std::max(used, minimum);
  if (required <= capacity && !velocity_buffer_should_shrink(used, capacity, low_usage_count)) {
    return capacity;
  }
  low_usage_count = 0;
  int64_t target = minimum;
  while (target < required) {
    /* Bound the increment before adding it, including for non-power-of-two device limits. */
    target += std::min({target, max_growth, maximum - target});
  }
  return target;
}

template<typename T>
static uint64_t velocity_buffer_upload(draw::StorageArrayBuffer<T, 16> &buffer, const int64_t used)
{
  /* Vulkan also uses this prefix as the descriptor range. Keep a valid, initialized dummy
   * element when there is no history, and include every slot referenced by history indices. */
  if (used == 0) {
    buffer[0] = T{};
  }
  const int64_t upload_size = GPU_backend_get_type() == GPU_BACKEND_VULKAN ?
                                  std::max<int64_t>(used, 1) :
                                  buffer.size();
  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    GPU_storagebuf_usage_size_set(buffer, uint64_t(upload_size) * sizeof(T));
  }
  buffer.push_update();
  return uint64_t(upload_size) * sizeof(T);
}

/* -------------------------------------------------------------------- */
/** \name VelocityModule
 *
 * \{ */

void VelocityModule::init()
{
  geometry_line_steps_enabled_ = !inst_.is_viewport() && !inst_.is_baking() &&
      !inst_.is_dlss_guide_render && inst_.scene->eevee.use_geometry_lines &&
      inst_.scene->eevee.geometry_line_tree && !inst_.view_layer->eevee.geometry_lines_disabled &&
      (inst_.scene->r.mode & R_MBLUR) &&
      (inst_.view_layer->layflag & SCE_LAY_MOTION_BLUR) &&
      geometry_lines::compile_graph(*inst_.scene->eevee.geometry_line_tree).motion_blur;
  for (auto &steps : geometry_line_steps_) {
    steps.clear();
  }
  runtime_stats_enabled_ = inst_.telemetry.enabled();
  runtime_stats_ = {};
  if (runtime_stats_enabled_) {
    for (const VelocityGeometryBuf *buffer : geometry_steps) {
      runtime_stats_.geometry_capacity_bytes += uint64_t(buffer->capacity()) * sizeof(float4);
    }
    runtime_stats_.indirection_capacity_bytes = uint64_t(indirection_buf.size()) *
                                                sizeof(VelocityIndex);
  }
  /* Velocity initializes before motion blur. Reading postfx_enabled() here would use the
   * previous frame's state and bind PREVIOUS in place of NEXT on the first PT animation frame. */
  const bool motion_blur = inst_.motion_blur.is_requested();
  const bool user_needs_next_vector =
      (inst_.view_layer->passflag & SCE_PASS_VECTOR) != 0 || motion_blur ||
      ((inst_.filter_materials.channels.read |
        inst_.native_postfx_outputs.required_passes_get()) &
       EEVEE_RENDER_PASS_VECTOR) != 0;
  backward_only_ = inst_.is_dlss_guide_render ||
                   (!inst_.is_viewport() && !inst_.is_baking() &&
                    inst_.sequence.motion_requirement() == MotionRequirement::Previous &&
                    !user_needs_next_vector);
  if (!inst_.is_viewport() && !inst_.is_baking() &&
      (inst_.film.render_buffer_passes_get() & EEVEE_RENDER_PASS_VECTOR) &&
      !motion_blur)
  {
    const Scene *scene = inst_.scene;
    const float initial_time = scene->r.cfra + scene->r.subframe;
    const bool restored_seq_step =
        backward_only_ && inst_.sequence.try_restore_velocity_step(*this, initial_time);
    const bool can_reuse_prev_step =
        restored_seq_step || (backward_only_ && has_previous_render_step_ &&
                              (fabsf(initial_time - (last_render_step_time_ + 1.0f)) < 1e-4f));
    if (restored_seq_step) {
      step_ = STEP_CURRENT;
    }
    else if (can_reuse_prev_step) {
      /* Previous animation frame already populated STEP_CURRENT; promote it to STEP_PREVIOUS
       * in O(1) without rewinding the depsgraph to cfra - 1 or re-copying static meshes. */
      swap_steps_pair(STEP_PREVIOUS, STEP_CURRENT);
      step_ = STEP_CURRENT;
    }
    else {
      /* No motion blur and the vector pass was requested. Do the steps sync here. */
      step_sync(STEP_PREVIOUS, initial_time - 1.0f);
      /* NR and PT animation consume backward motion only; avoid evaluating and copying future geometry. */
      if (!backward_only_) {
        step_sync(STEP_NEXT, initial_time + 1.0f);
      }
      /* Let the main sync loop handle the current step. */
      inst_.set_time(initial_time);
      step_ = STEP_CURRENT;
    }
  }
  else {
    has_previous_render_step_ = false;
  }

  /* For viewport, only previous motion is supported.
   * Still bind previous step to avoid undefined behavior. */
  next_step_ = (inst_.is_viewport() || inst_.is_baking() || backward_only_) ?
                   STEP_PREVIOUS :
                   STEP_NEXT;
}

/* Similar to Instance::object_sync, but only syncs velocity. */
static void step_object_sync_render(Instance &inst, ObjectRef &ob_ref)
{
  Object *ob = ob_ref.object;

  const bool is_velocity_type = ELEM(ob->type, OB_CURVES, OB_MESH, OB_POINTCLOUD);
  const int ob_visibility = DRW_object_visibility_in_active_context(ob);
  const bool partsys_is_visible = (ob_visibility & OB_VISIBLE_PARTICLES) != 0 &&
                                  (ob->type == OB_MESH);
  const bool object_is_visible = DRW_object_is_renderable(ob) &&
                                 (ob_visibility & OB_VISIBLE_SELF) != 0;

  if (!is_velocity_type || (!partsys_is_visible && !object_is_visible)) {
    return;
  }

  /* NOTE: Dummy resource handle since this won't be used for drawing. */
  ResourceHandleRange resource_handle = {};

  if (partsys_is_visible) {
    auto sync_hair = [&](const HairParticleInfo &info) {
      ObjectHandle ob_handle(ob_ref, resource_handle, info.recalc_flags, info.sub_key);
      inst.velocity.step_object_sync(ob_handle, &info);
    };
    foreach_hair_particle(inst, ob_ref, sync_hair);
  };

  if (object_is_visible) {
    ObjectHandle ob_handle = inst.sync.sync_object(ob_ref, resource_handle);
    inst.velocity.step_object_sync(ob_handle);
  }
}

void VelocityModule::step_sync(eVelocityStep step, float time)
{
  if (step == STEP_NEXT && step_ == STEP_NEXT) {
    /* Replacing the end of the shutter with an earlier interval. Objects present only at
     * the original endpoint must not retain offsets into the rebuilt buffers. */
    for (VelocityObjectData &vel : velocity_map.values()) {
      vel.obj.ofs[STEP_NEXT] = -1;
      vel.geo.ofs[STEP_NEXT] = -1;
      vel.geo.len[STEP_NEXT] = -1;
      vel.obj.resource_index = uint(-1);
    }
  }
  inst_.set_time(time);
  step_ = step;
  object_steps_usage[step_] = 0;
  step_camera_sync();

  geometry_line_steps_[step].clear();
  Map<const Mesh *, GeometryLineStep> line_meshes;

  DRW_render_object_iter(
      inst_.render, inst_.depsgraph, [&](draw::ObjectRef &ob_ref, RenderEngine *, Depsgraph *) {
        step_object_sync_render(inst_, ob_ref);
        if (!geometry_line_steps_enabled_ || ob_ref.object->type != OB_MESH) {
          return;
        }
        const int visibility = DRW_object_visibility_in_active_context(ob_ref.object);
        if (!DRW_object_is_renderable(ob_ref.object) || !(visibility & OB_VISIBLE_SELF)) {
          return;
        }
        const Mesh *mesh = BKE_object_get_evaluated_mesh(ob_ref.object);
        if (mesh == nullptr) {
          return;
        }
        const GeometryLineStep &mesh_step = line_meshes.lookup_or_add_cb(mesh, [&]() {
          GeometryLineStep data;
          data.positions = std::make_shared<Vector<float3>>(mesh->vert_positions());
          data.topology = geometry_line_topology_hash(*mesh);
          data.revision = data.topology;
          const Span<float3> positions = *data.positions;
          const auto *bytes = reinterpret_cast<const unsigned char *>(positions.data());
          for (size_t i = 0; i < positions.size_in_bytes(); i++) {
            data.revision = (data.revision ^ bytes[i]) * 1099511628211ULL;
          }
          return data;
        });
        for (int instance : IndexRange(ob_ref.instances_count())) {
          GeometryLineStep data = mesh_step;
          data.object_to_world = ob_ref.object_to_world(instance);
          geometry_line_steps_[step].add_overwrite(velocity_object_key(ob_ref, instance),
                                                   std::move(data));
        }
      });

  geometry_steps_fill();
}

void VelocityModule::step_camera_sync()
{
  inst_.camera.sync();
  *camera_steps[step_] = inst_.camera.data_get();
  step_time[step_] = inst_.scene->r.cfra + inst_.scene->r.subframe;
  /* Fix undefined camera steps when rendering is starting (H-12: prefer real previous sequence
   * frame camera when deform MV is disabled instead of copying current camera). */
  if ((step_ == STEP_CURRENT) && (camera_steps[STEP_PREVIOUS]->initialized == false)) {
    CameraData prev_cam{};
    float prev_time = step_time[step_];
    if (inst_.sequence.try_restore_prev_camera_for_sequence(prev_cam, prev_time, step_time[step_]))
    {
      *camera_steps[STEP_PREVIOUS] = prev_cam;
      camera_steps[STEP_PREVIOUS]->initialized = true;
      step_time[STEP_PREVIOUS] = prev_time;
    }
    else {
      *camera_steps[STEP_PREVIOUS] = *static_cast<CameraData *>(camera_steps[step_]);
      camera_steps[STEP_PREVIOUS]->initialized = true;
      step_time[STEP_PREVIOUS] = step_time[step_];
    }
  }
}

static bool geometry_node_tree_is_shading_only(const bNodeTree *ntree,
                                                 Set<const bNodeTree *> &visited)
{
  if (ntree == nullptr || ID_MISSING(ntree)) {
    return false;
  }
  if (!visited.add(ntree)) {
    return true;
  }
  ntree->ensure_topology_cache();
  for (const bNode *node : ntree->all_nodes()) {
    if (node->is_muted()) {
      continue;
    }
    switch (node->type_legacy) {
      case NODE_GROUP_INPUT:
      case NODE_GROUP_OUTPUT:
      case NODE_REROUTE:
      case NODE_FRAME:
      case GEO_NODE_SET_SHADE_SMOOTH:
      case GEO_NODE_INPUT_MESH_EDGE_ANGLE:
      case GEO_NODE_INPUT_EDGE_SMOOTH:
      case GEO_NODE_INPUT_FACE_SMOOTH:
      case FN_NODE_COMPARE:
      case FN_NODE_BOOLEAN_MATH:
      case SH_NODE_MATH:
        break;
      case NODE_GROUP:
      case NODE_CUSTOM_GROUP: {
        const bNodeTree *child_tree = reinterpret_cast<const bNodeTree *>(node->id);
        if (!geometry_node_tree_is_shading_only(child_tree, visited)) {
          return false;
        }
        break;
      }
      default:
        return false;
    }
  }
  return true;
}

static bool nodes_modifier_is_shading_only(const ModifierData *md)
{
  if (md->type != eModifierType_Nodes) {
    return false;
  }
  const auto *nmd = reinterpret_cast<const NodesModifierData *>(md);
  if (nmd->node_group == nullptr || ID_MISSING(nmd->node_group)) {
    return false;
  }
  Set<const bNodeTree *> visited;
  return geometry_node_tree_is_shading_only(nmd->node_group, visited);
}

static bool object_modifiers_have_animation(const Object *ob)
{
  if (ob->adt != nullptr) {
    AnimData *adt = ob->adt;
    if (adt->action != nullptr) {
      for (FCurve *fcu : animrig::fcurves_for_assigned_action(adt)) {
        if (strstr(fcu->rna_path().c_str(), "modifiers[") != nullptr) {
          return true;
        }
      }
    }
    for (FCurve &fcu : adt->drivers) {
      if (strstr(fcu.rna_path().c_str(), "modifiers[") != nullptr) {
        return true;
      }
    }
  }
  return false;
}

bool VelocityModule::needs_viewport_object_velocity() const
{
  if (!inst_.is_viewport()) {
    return true;
  }
  if (inst_.is_dlss_guide_render || inst_.motion_blur.postfx_enabled() ||
      inst_.depth_of_field.enabled())
  {
    return true;
  }
  if ((inst_.film.render_buffer_passes_get() & EEVEE_RENDER_PASS_VECTOR) != 0) {
    return true;
  }
  if ((inst_.scene->eevee.flag & SCE_EEVEE_TAA_REPROJECTION) != 0 &&
      !inst_.camera.is_panoramic() && !inst_.is_viewport_image_render)
  {
    return true;
  }
  if (inst_.scene->eevee.dlss5_mode == SCE_EEVEE_DLSSNR &&
      inst_.scene->eevee.dlss5_intensity != 0.0f)
  {
    return true;
  }
  return false;
}

void VelocityModule::ensure_dummy_buffers()
{
  if (dummy_buffers_initialized_) {
    return;
  }
  object_steps[STEP_PREVIOUS]->resize(std::max<int64_t>(object_steps[STEP_PREVIOUS]->size(), 1));
  object_steps[STEP_NEXT]->resize(std::max<int64_t>(object_steps[STEP_NEXT]->size(), 1));
  velocity_buffer_upload(*object_steps[STEP_PREVIOUS], 0);
  velocity_buffer_upload(*object_steps[STEP_NEXT], 0);

  indirection_buf.resize(std::max<int64_t>(indirection_buf.size(), 1));
  indirection_buf[0] = VelocityIndex{};
  indirection_initialized_size_ = std::max<int64_t>(indirection_initialized_size_, 1);
  velocity_buffer_upload(indirection_buf, 0);

  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    const float4 dummy(0.0f);
    for (VelocityGeometryBuf *buffer : geometry_steps) {
      GPU_storagebuf_usage_size_set(*buffer, sizeof(float4));
      GPU_storagebuf_update(*buffer, &dummy);
    }
  }
  dummy_buffers_initialized_ = true;
}

bool VelocityModule::step_object_sync(const ObjectHandle &ob_handle,
                                      HairParticleInfo const *hair_particle /*=nullptr*/)
{
  if (inst_.is_viewport() && !viewport_object_velocity_enabled_) {
    return false;
  }
  /* A still without a vector consumer has no adjacent time steps. Requesting a position
   * buffer here would still evaluate every strand and copy the entire scene at render_sync. */
  if (!inst_.is_viewport() && step_ == STEP_CURRENT && !inst_.motion_blur.postfx_enabled() &&
      !(inst_.film.render_buffer_passes_get() & EEVEE_RENDER_PASS_VECTOR))
  {
    return false;
  }
  bool has_motion = object_has_velocity(ob_handle.object) ||
                    (ob_handle.recalc & ID_RECALC_TRANSFORM);
  /* NOTE: Fragile. This will only work with 1 frame of lag since we can't record every geometry
   * just in case there might be an update the next frame. */
  bool has_deform = object_is_deform(ob_handle.object) || (ob_handle.recalc & ID_RECALC_GEOMETRY);
  /* A direct edit to strand positions has no animated modifier to request a snapshot
   * before the first stroke. Keep the raster positions, without enabling the velocity
   * shader on stationary strands. */
  const bool retain_curves = ob_handle.object->type == OB_CURVES && inst_.is_viewport() &&
                             inst_.path_tracing.enabled() && !inst_.is_viewport_image_render;

  if (!has_motion && !has_deform && !retain_curves) {
    return false;
  }

  /* While VelocityObjectData is unique for each object/instance, multiple VelocityObjectDatas
   * can point to the same offset in VelocityGeometryData, since geometry is stored local space. */
  uint64_t velocity_id = hair_particle ? uint64_t(&hair_particle->psys) :
                                         uint64_t(ob_handle.object->data);

  /* Geometry motion. */
  if (has_deform || retain_curves) {
    auto add_cb = [&]() {
      VelocityGeometryData data;
      if (hair_particle) {
        data.pos_buf = draw::hair_pos_buffer_get(
            inst_.scene, ob_handle.object, &hair_particle->psys, &hair_particle->md);
        return data;
      }
      switch (ob_handle.object->type) {
        case OB_CURVES:
          data.pos_buf = draw::curves_pos_buffer_get(ob_handle.object);
          break;
        case OB_POINTCLOUD:
          data.pos_buf = DRW_pointcloud_position_and_radius_buffer_get(ob_handle.object);
          break;
        case OB_MESH: {
          /* Position extraction expands the same local vertices in corner order. Loose
           * geometry, edit cages and GPU subdivision have additional inputs. */
          const Mesh &mesh = DRW_object_get_data_for_drawing<Mesh>(*ob_handle.object);
          if (!mesh.runtime->edit_mesh && !BKE_subsurf_modifier_has_gpu_subdiv(&mesh) &&
              mesh.corners_num > 0 && mesh.loose_edges().is_empty() && mesh.loose_verts().is_empty())
          {
            const uint64_t owner = mesh_positions_.lookup_or_add(
                MeshPositionKey{mesh.vert_positions(), mesh.corner_verts(), {}}, velocity_id);
            if (owner != velocity_id) {
              data.shared_id = owner;
              return data;
            }
          }
          data.pos_buf = DRW_cache_mesh_surface_get(ob_handle.object);
          break;
        }
        default:
          break;
      }
      return data;
    };

    const VelocityGeometryData &data = geometry_map.lookup_or_add_cb(velocity_id, add_cb);
    if (data.shared_id) {
      velocity_id = data.shared_id;
    }
    has_deform = has_deform && (data.shared_id || data.has_data());
  }

  bool any_instance_has_motion = false;
  for (int i : IndexRange(ob_handle.instances_count())) {
    /* Object motion. */
    /* FIXME(fclem) As we are using original objects pointers, there is a chance the previous
     * object key matches a totally different object if the scene was changed by user or python
     * callback. In this case, we cannot correctly match objects between updates.
     * What this means is that there will be incorrect motion vectors for these objects.
     * We live with that until we have a correct way of identifying new objects. */
    VelocityObjectData &vel = velocity_map.lookup_or_add_default(velocity_object_key(ob_handle, i));
    vel.obj.ofs[step_] = object_steps_usage[step_]++;
    if (ob_handle.res_handle.is_valid()) {
      vel.obj.resource_index = ob_handle.res_handle.sub_handle(i).index();
    }
    else {
      /* Called from `step_object_sync_render`. */
      vel.obj.resource_index = 0;
    }
    vel.id = velocity_id;
    object_steps[step_]->get_or_resize(vel.obj.ofs[step_]) = ob_handle.object_to_world(i);
    if (step_ == STEP_CURRENT) {
      /* Replace invalid steps. Can happen if object was hidden in one of those steps. */
      if (vel.obj.ofs[STEP_PREVIOUS] == -1) {
        vel.obj.ofs[STEP_PREVIOUS] = object_steps_usage[STEP_PREVIOUS]++;
        object_steps[STEP_PREVIOUS]->get_or_resize(
            vel.obj.ofs[STEP_PREVIOUS]) = ob_handle.object_to_world(i);
      }
      if (backward_only_) {
        vel.obj.ofs[STEP_NEXT] = vel.obj.ofs[STEP_PREVIOUS];
      }
      if (vel.obj.ofs[STEP_NEXT] == -1) {
        if (inst_.is_viewport()) {
          /* Just set it to 0. motion.next is not meant to be valid in the viewport. */
          vel.obj.ofs[STEP_NEXT] = 0;
        }
        else {
          vel.obj.ofs[STEP_NEXT] = object_steps_usage[STEP_NEXT]++;
          object_steps[STEP_NEXT]->get_or_resize(
              vel.obj.ofs[STEP_NEXT]) = ob_handle.object_to_world(i);
        }
      }
    }

    /* Avoid drawing object that has no motions but were tagged as such. */
    if (step_ == STEP_CURRENT && has_motion == true && has_deform == false) {
      const float4x4 &obmat_curr = (*object_steps[STEP_CURRENT])[vel.obj.ofs[STEP_CURRENT]];
      const float4x4 &obmat_prev = (*object_steps[STEP_PREVIOUS])[vel.obj.ofs[STEP_PREVIOUS]];
      if (inst_.is_viewport() || backward_only_) {
        any_instance_has_motion |= obmat_curr != obmat_prev;
      }
      else {
        const float4x4 &obmat_next = (*object_steps[STEP_NEXT])[vel.obj.ofs[STEP_NEXT]];
        any_instance_has_motion |= (obmat_curr != obmat_prev) || (obmat_curr != obmat_next);
      }
    }

#if 0
    if (!has_motion && !has_deform) {
      printf("Detected no motion on %s (%d)\n", ob_handle.object->id.name, i);
    }
    if (has_deform) {
      printf("Geometry Motion on %s (%d)\n", ob_handle.object->id.name, i);
    }
    if (has_motion) {
      printf("Object Motion on %s (%d)\n", ob_handle.object->id.name, i);
    }
#endif
  }

  return has_deform || any_instance_has_motion;
}

void VelocityModule::geometry_steps_fill()
{
  mesh_positions_.clear();
  /* Offline blur reads PREVIOUS and NEXT only. CURRENT is rasterized directly and
   * only its length is needed to reject topology changes. Keep the actual copy for
   * backward-only animation where CURRENT becomes the next frame's history. */
  const bool length_only = step_ == STEP_CURRENT && !inst_.is_viewport() && !backward_only_;
  const double start_time = runtime_stats_enabled_ ? BLI_time_now_seconds() : 0.0;
  /* Offsets/lengths are signed shader integers; the copy API has unsigned byte offsets/sizes. */
  const uint64_t maximum = std::min({uint64_t(GPU_max_storage_buffer_size() / sizeof(float4)),
                                     uint64_t(std::numeric_limits<int>::max()),
                                     uint64_t(std::numeric_limits<uint>::max() / sizeof(float4))});
  uint64_t dst_ofs = 0;
  bool overflow = maximum < 16;
  for (VelocityGeometryData &geom : geometry_map.values()) {
    gpu::VertBuf *pos_buf = geom.pos_buf_get();
    if (!pos_buf) {
      continue;
    }
    const uint64_t src_len = GPU_vertbuf_get_vertex_len(pos_buf);
    if (src_len > maximum - dst_ofs) {
      overflow = true;
      break;
    }
    geom.len = int(src_len);
    geom.ofs = int(dst_ofs);
    if (!length_only) {
      dst_ofs += src_len;
    }
  }

  /* Fallback when velocity buffer could not be allocated.  */
  if (overflow) {
    inst_.info_append_i18n(
        "Error: Could not allocate velocity geometry buffer. Only object and camera velocities "
        "will be used.");
    for (VelocityObjectData &vel : velocity_map.values()) {
      vel.geo.len[step_] = -1;
      vel.geo.ofs[step_] = -1;
      vel.id = 0;
    }
    geometry_map.clear();
    if (runtime_stats_enabled_) {
      runtime_stats_.snapshot_cpu_ms += (BLI_time_now_seconds() - start_time) * 1000.0;
    }
    return;
  }
  const int64_t old_capacity = geometry_steps[step_]->capacity();
  if (inst_.is_viewport()) {
    viewport_geometry_length_ = int64_t(dst_ofs);
  }
  /* Keep doubling small snapshots. Above 64 MiB, bound the unused tail per shutter step
   * on allocation, even when several large deformed meshes cross a power of two. */
  constexpr int64_t max_growth = (64 * 1024 * 1024) / sizeof(float4);
  const int64_t capacity = velocity_buffer_capacity(int64_t(dst_ofs),
                                                    old_capacity,
                                                    16,
                                                    int64_t(maximum),
                                                    geometry_low_usage_count_[step_],
                                                    max_growth);
  /* The current step is filled from scratch. Other steps retain their own snapshots. */
  geometry_steps[step_]->set_capacity(capacity);
  if (runtime_stats_enabled_) {
    runtime_stats_.geometry_reallocations += capacity != old_capacity;
    runtime_stats_.geometry_shrinks += capacity < old_capacity;
    runtime_stats_.geometry_capacity_bytes = uint64_t(geometry_steps[0]->capacity() +
                                                      geometry_steps[1]->capacity() +
                                                      geometry_steps[2]->capacity()) *
                                             sizeof(float4);
    runtime_stats_.snapshot_vertices += dst_ofs;
    runtime_stats_.snapshot_copy_bytes += dst_ofs * sizeof(float4);
  }

  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    GPU_storagebuf_usage_size_set(*geometry_steps[step_],
                                  std::max<uint64_t>(dst_ofs, 1) * sizeof(float4));
    if (dst_ofs == 0) {
      /* No shader will read this slot, but a zero-sized Vulkan descriptor is invalid. */
      const float4 dummy(0.0f);
      GPU_storagebuf_update(*geometry_steps[step_], &dummy);
      if (runtime_stats_enabled_) {
        runtime_stats_.upload_bytes += sizeof(dummy);
      }
    }
  }

  DRW_submission_start();

  PassSimple copy_ps("Velocity Copy Pass");
  copy_ps.init();
  copy_ps.state_set(DRW_STATE_NO_DRAW);
  copy_ps.shader_set(inst_.shaders.static_shader_get(VERTEX_COPY));
  copy_ps.bind_ssbo("out_buf", *geometry_steps[step_]);

  for (VelocityGeometryData &geom : geometry_map.values()) {
    gpu::VertBuf *pos_buf = geom.pos_buf_get();
    if (length_only || !pos_buf || geom.len == 0) {
      continue;
    }
    const GPUVertFormat *format = GPU_vertbuf_get_format(pos_buf);
    if (format->stride == 16) {
      GPU_storagebuf_copy_sub_from_vertbuf(*geometry_steps[step_],
                                           pos_buf,
                                           geom.ofs * sizeof(float4),
                                           0,
                                           geom.len * sizeof(float4));
    }
    else {
      BLI_assert(format->stride % 4 == 0);
      copy_ps.bind_ssbo("in_buf", pos_buf);
      copy_ps.push_constant("start_offset", geom.ofs);
      copy_ps.push_constant("vertex_stride", int(format->stride / 4));
      copy_ps.push_constant("vertex_count", geom.len);
      const int group_len_x = int(divide_ceil_u(geom.len, VERTEX_COPY_GROUP_SIZE));
      copy_ps.dispatch(int3(std::min(group_len_x, GPU_max_work_group_count(0)), 1, 1));
    }
  }

  copy_ps.barrier(GPU_BARRIER_SHADER_STORAGE);
  inst_.manager->submit(copy_ps);

  DRW_submission_end();

  /* Copy back the #VelocityGeometryIndex into #VelocityObjectData which are
   * indexed using persistent keys (unlike geometries which are indexed by volatile ID). */
  for (VelocityObjectData &vel : velocity_map.values()) {
    const VelocityGeometryData &geom = geometry_map.lookup_default(vel.id, VelocityGeometryData());
    vel.geo.len[step_] = geom.len;
    vel.geo.ofs[step_] = geom.ofs;
    /* Avoid reuse. */
    vel.id = 0;
  }

  geometry_map.clear();
  if (runtime_stats_enabled_) {
    runtime_stats_.snapshot_cpu_ms += (BLI_time_now_seconds() - start_time) * 1000.0;
  }
}

void VelocityModule::swap_steps_pair(eVelocityStep step_a,
                                     eVelocityStep step_b,
                                     const bool reuse_geometry)
{
  std::swap(object_steps[step_a], object_steps[step_b]);
  if (!reuse_geometry) {
    std::swap(geometry_steps[step_a], geometry_steps[step_b]);
    std::swap(geometry_low_usage_count_[step_a], geometry_low_usage_count_[step_b]);
  }
  std::swap(camera_steps[step_a], camera_steps[step_b]);
  std::swap(step_time[step_a], step_time[step_b]);
  std::swap(object_steps_usage[step_a], object_steps_usage[step_b]);
  std::swap(geometry_line_steps_[step_a], geometry_line_steps_[step_b]);
  geometry_line_steps_[step_b].clear();

  for (VelocityObjectData &vel : velocity_map.values()) {
    vel.obj.ofs[step_a] = vel.obj.ofs[step_b];
    vel.obj.ofs[step_b] = uint(-1);
    if (!reuse_geometry) {
      vel.geo.ofs[step_a] = vel.geo.ofs[step_b];
      vel.geo.len[step_a] = vel.geo.len[step_b];
    }
    vel.geo.ofs[step_b] = uint(-1);
    vel.geo.len[step_b] = uint(-1);
  }
}

void VelocityModule::step_swap()
{
  if (inst_.is_viewport()) {
    if (!viewport_object_velocity_enabled_) {
      viewport_geometry_update_ = 0;
      std::swap(camera_steps[eVelocityStep::STEP_PREVIOUS],
                camera_steps[eVelocityStep::STEP_CURRENT]);
      std::swap(step_time[eVelocityStep::STEP_PREVIOUS],
                step_time[eVelocityStep::STEP_CURRENT]);
      return;
    }
    /* Camera navigation and repeated PT samples do not evaluate new geometry.
     * Keep the buffer together with its offsets, but always advance camera and
     * object transforms. A new or resized stream must be copied before reuse. */
    const uint64_t update = inst_.path_tracing.enabled() && !geometry_map.is_empty() ?
                                DEG_get_update_count(inst_.depsgraph) :
                                0;
    bool reuse_geometry = update != 0 && update == viewport_geometry_update_;
    /* A large scene can be replaced by a small static one. Keep ageing both allocations
     * so that a cached snapshot cannot pin the old scene's buffers indefinitely. */
    if (reuse_geometry) {
      for (const eVelocityStep step : {STEP_PREVIOUS, STEP_CURRENT}) {
        const int64_t capacity = geometry_steps[step]->capacity();
        if (capacity > 16 && velocity_buffer_should_shrink(
                                 viewport_geometry_length_, capacity, geometry_low_usage_count_[step]))
        {
          reuse_geometry = false;
          break;
        }
      }
    }
    if (reuse_geometry) {
      discard_pending_geometry();
    }
    else {
      geometry_steps_fill();
    }
    viewport_geometry_update_ = update;
    /* For viewport we only use the last rendered redraw as previous frame.
     * We swap current with previous step at the end of a redraw.
     * We do not support motion blur as it is rendered to avoid conflicting motions
     * for temporal reprojection. */
    swap_steps_pair(eVelocityStep::STEP_PREVIOUS, eVelocityStep::STEP_CURRENT, reuse_geometry);
  }
  else {
    /* Render case: The STEP_CURRENT is left untouched. */
    swap_steps_pair(eVelocityStep::STEP_PREVIOUS, eVelocityStep::STEP_NEXT);
  }
}

uint64_t VelocityModule::geometry_line_topology_hash(const Mesh &mesh)
{
  uint64_t hash = 14695981039346656037ULL;
  auto append = [&](const void *data, size_t size) {
    const auto *bytes = static_cast<const unsigned char *>(data);
    for (size_t i = 0; i < size; i++) {
      hash = (hash ^ bytes[i]) * 1099511628211ULL;
    }
  };
  append(&mesh.verts_num, sizeof(mesh.verts_num));
  const auto edges = mesh.edges();
  const auto corners = mesh.corner_verts();
  const auto offsets = mesh.face_offsets();
  append(edges.data(), edges.size_in_bytes());
  append(corners.data(), corners.size_in_bytes());
  append(offsets.data(), offsets.size_in_bytes());
  return hash;
}

const VelocityModule::GeometryLineStep *VelocityModule::geometry_line_step_get(
    const ObjectRef &object, int instance, eVelocityStep step, uint64_t topology, int vertex_count) const
{
  const GeometryLineStep *data = geometry_line_steps_[step].lookup_ptr(
      velocity_object_key(object, instance));
  if (data == nullptr || data->topology != topology || data->positions->size() != vertex_count) {
    return nullptr;
  }
  return data;
}

void VelocityModule::begin_sync()
{
  step_ = STEP_CURRENT;
  step_camera_sync();
  object_steps_usage[step_] = 0;
  viewport_object_velocity_enabled_ = needs_viewport_object_velocity();

  /* STEP_NEXT is not used for viewport. (See #131134) */
  BLI_assert(!inst_.is_viewport() || object_steps_usage[STEP_NEXT] == 0);
}

void VelocityModule::end_sync()
{
  if (inst_.is_viewport() && !viewport_object_velocity_enabled_) {
    velocity_map.clear();
    discard_pending_geometry();
    object_steps_usage[STEP_PREVIOUS] = 0;
    object_steps_usage[STEP_CURRENT] = 0;
    camera_steps[STEP_PREVIOUS]->push_update();
    camera_steps[STEP_CURRENT]->push_update();
    ensure_dummy_buffers();
    return;
  }

  Vector<ObjectKey, 0> deleted_obj;

  uint32_t max_resource_index_ = 0u;

  for (MapItem<ObjectKey, VelocityObjectData> item : velocity_map.items()) {
    if (item.value.obj.resource_index == uint32_t(-1)) {
      deleted_obj.append(item.key);
    }
    else {
      max_resource_index_ = max_uu(max_resource_index_, item.value.obj.resource_index);
    }
  }

  for (auto &key : deleted_obj) {
    velocity_map.remove(key);
    viewport_geometry_update_ = 0;
  }

  const int64_t indirection_used = int64_t(max_resource_index_) + 1;
  const int64_t old_capacity = indirection_buf.size();
  const int64_t maximum = int64_t(std::min<uint64_t>(
      GPU_max_storage_buffer_size() / sizeof(VelocityIndex), std::numeric_limits<int64_t>::max()));
  BLI_assert(indirection_used <= maximum);
  /* If the scene's resource table itself exceeds the device limit, retain the previous exact-size
   * behavior. This must not turn the bounded power-of-two calculation into an overflow or loop. */
  const int64_t capacity = indirection_used > maximum ?
                               indirection_used :
                               velocity_buffer_capacity(indirection_used,
                                                        old_capacity,
                                                        std::min<int64_t>(128, maximum),
                                                        maximum,
                                                        indirection_low_usage_count_);
  indirection_buf.resize(capacity);
  indirection_initialized_size_ = std::min(indirection_initialized_size_, capacity);
  if (indirection_initialized_size_ < indirection_used) {
    /* Sparse resource indices may leave holes. Initialize each host slot once so the Vulkan
     * upload prefix is fully initialized without clearing the whole retained capacity each frame.
     */
    indirection_buf.as_span()
        .slice(indirection_initialized_size_, indirection_used - indirection_initialized_size_)
        .fill(VelocityIndex{});
    indirection_initialized_size_ = indirection_used;
  }
  if (runtime_stats_enabled_) {
    runtime_stats_.indirection_reallocations += capacity != old_capacity;
    runtime_stats_.indirection_shrinks += capacity < old_capacity;
    runtime_stats_.indirection_capacity_bytes = uint64_t(capacity) * sizeof(VelocityIndex);
  }

  /* Avoid uploading more data to the GPU as well as an extra level of
   * indirection on the GPU by copying back offsets the to VelocityIndex. */
  for (VelocityObjectData &vel : velocity_map.values()) {
    /* Disable deform if vertex count mismatch. */
    if (inst_.is_viewport()) {
      /* Current geometry step will be copied at the end of the frame.
       * Thus vel.geo.len[STEP_CURRENT] is not yet valid and the current length is manually
       * retrieved. */
      gpu::VertBuf *pos_buf =
          geometry_map.lookup_default(vel.id, VelocityGeometryData()).pos_buf_get();
      vel.geo.do_deform = pos_buf != nullptr &&
                          (vel.geo.len[STEP_PREVIOUS] == GPU_vertbuf_get_vertex_len(pos_buf));
      if (!vel.geo.do_deform && (pos_buf || vel.geo.len[STEP_PREVIOUS] > 0)) {
        viewport_geometry_update_ = 0;
      }
    }
    else {
      if (backward_only_) {
        /* Both next-step buffer bindings alias PREVIOUS in the backward-only path. */
        vel.geo.ofs[STEP_NEXT] = vel.geo.ofs[STEP_PREVIOUS];
        vel.geo.len[STEP_NEXT] = vel.geo.len[STEP_PREVIOUS];
      }
      vel.geo.do_deform = (vel.geo.len[STEP_CURRENT] != 0) &&
                          (vel.geo.len[STEP_CURRENT] == vel.geo.len[STEP_PREVIOUS]) &&
                          (vel.geo.len[STEP_CURRENT] == vel.geo.len[STEP_NEXT]);
    }
    indirection_buf[vel.obj.resource_index] = vel;
    /* Reset for next sync. */
    vel.obj.resource_index = uint(-1);
  }

  uint64_t upload_bytes = velocity_buffer_upload(*object_steps[STEP_PREVIOUS],
                                                 object_steps_usage[STEP_PREVIOUS]);
  if (!backward_only_) {
    upload_bytes += velocity_buffer_upload(*object_steps[STEP_NEXT],
                                           object_steps_usage[STEP_NEXT]);
  }
  camera_steps[STEP_PREVIOUS]->push_update();
  camera_steps[STEP_CURRENT]->push_update();
  if (!backward_only_) {
    camera_steps[STEP_NEXT]->push_update();
  }
  upload_bytes += velocity_buffer_upload(indirection_buf, indirection_used);
  if (runtime_stats_enabled_) {
    runtime_stats_.upload_bytes += upload_bytes;
  }
  dummy_buffers_initialized_ = true;

  if (!inst_.is_viewport() && !inst_.is_baking() && backward_only_ &&
      (inst_.film.render_buffer_passes_get() & EEVEE_RENDER_PASS_VECTOR) &&
      !inst_.motion_blur.postfx_enabled())
  {
    has_previous_render_step_ = true;
    last_render_step_time_ = step_time[STEP_CURRENT];
  }
  else if (!inst_.is_viewport()) {
    has_previous_render_step_ = false;
  }
}

bool VelocityModule::object_has_velocity(const Object *ob)
{
#if 0
  RigidBodyOb *rbo = ob->rigidbody_object;
  /* Active rigidbody objects only, as only those are affected by sim. */
  const bool has_rigidbody = (rbo && (rbo->type == RBO_TYPE_ACTIVE));
  /* For now we assume dupli objects are moving. */
  const bool is_dupli = (ob->base_flag & BASE_FROM_DUPLI) != 0;
  const bool object_moves = is_dupli || has_rigidbody || BKE_object_moves_in_time(ob, true);
#else
  UNUSED_VARS(ob);
  /* BKE_object_moves_in_time does not work in some cases.
   * Better detect non moving object after evaluation. */
  const bool object_moves = true;
#endif
  return object_moves;
}

bool VelocityModule::object_is_deform(const Object *ob)
{
  const RigidBodyOb *rbo = ob->rigidbody_object;
  /* Active rigidbody objects only, as only those are affected by sim. */
  const bool has_rigidbody = (rbo && (rbo->type == RBO_TYPE_ACTIVE));
  if (has_rigidbody && (rbo->flag & RBO_FLAG_USE_DEFORM) != 0) {
    return true;
  }

  const Object *ob_orig = DEG_get_original(ob);
  const int mode_flag = inst_.is_viewport() ? eModifierMode_Realtime : eModifierMode_Render;
  VirtualModifierData virtual_modifier_data;
  bool has_enabled_nodes_modifier = false;
  for (ModifierData *md = BKE_modifiers_get_virtual_modifierlist(const_cast<Object *>(ob_orig),
                                                                 &virtual_modifier_data);
       md != nullptr;
       md = md->next)
  {
    if (md->type == eModifierType_Nodes &&
        BKE_modifier_is_enabled(inst_.scene, md, mode_flag))
    {
      has_enabled_nodes_modifier = true;
      break;
    }
  }

  if (!has_enabled_nodes_modifier) {
    return (BKE_object_is_deform_modified(inst_.scene, const_cast<Object *>(ob)) & mode_flag) != 0;
  }

  if (BKE_key_from_object(const_cast<Object *>(ob_orig)) != nullptr) {
    return true;
  }
  if (ob_orig->type == OB_CURVES_LEGACY) {
    return (BKE_object_is_deform_modified(inst_.scene, const_cast<Object *>(ob)) & mode_flag) != 0;
  }

  const bool is_modifier_animated = object_modifiers_have_animation(ob_orig);
  for (ModifierData *md = BKE_modifiers_get_virtual_modifierlist(const_cast<Object *>(ob_orig),
                                                                 &virtual_modifier_data);
       md != nullptr;
       md = md->next)
  {
    if (!BKE_modifier_is_enabled(inst_.scene, md, mode_flag)) {
      continue;
    }
    if (md->type == eModifierType_Nodes) {
      if (!nodes_modifier_is_shading_only(md)) {
        return true;
      }
      continue;
    }
    const ModifierTypeInfo *mti = BKE_modifier_get_info(md->type);
    if (mti->type == ModifierTypeType::OnlyDeform || is_modifier_animated) {
      return true;
    }
    if (md->type == eModifierType_Array) {
      const auto *amd = reinterpret_cast<const ArrayModifierData *>(md);
      if ((amd->start_cap != nullptr && BKE_object_moves_in_time(amd->start_cap, true)) ||
          (amd->end_cap != nullptr && BKE_object_moves_in_time(amd->end_cap, true)) ||
          (amd->curve_ob != nullptr && BKE_object_moves_in_time(amd->curve_ob, true)) ||
          (amd->offset_ob != nullptr && BKE_object_moves_in_time(amd->offset_ob, true)))
      {
        return true;
      }
    }
    else if (md->type == eModifierType_Mirror) {
      const auto *mmd = reinterpret_cast<const MirrorModifierData *>(md);
      if (mmd->mirror_ob != nullptr && (BKE_object_moves_in_time(mmd->mirror_ob, true) ||
                                        BKE_object_moves_in_time(ob_orig, true)))
      {
        return true;
      }
    }
    else if (md->type == eModifierType_Screw) {
      const auto *smd = reinterpret_cast<const ScrewModifierData *>(md);
      if (smd->ob_axis != nullptr && BKE_object_moves_in_time(smd->ob_axis, true)) {
        return true;
      }
    }
    else if (md->type == eModifierType_MeshSequenceCache) {
      return true;
    }
  }

  return false;
}

bool VelocityModule::shutter_has_transform_motion() const
{
  BLI_assert(step_ == STEP_NEXT && !inst_.is_viewport());
  if (*camera_steps[STEP_PREVIOUS] != *camera_steps[STEP_NEXT]) {
    return true;
  }
  for (const VelocityObjectData &vel : velocity_map.values()) {
    const int prev = vel.obj.ofs[STEP_PREVIOUS];
    const int next = vel.obj.ofs[STEP_NEXT];
    if ((prev < 0) != (next < 0) ||
        (prev >= 0 && (*object_steps[STEP_PREVIOUS])[prev] != (*object_steps[STEP_NEXT])[next]))
    {
      return true;
    }
  }
  return false;
}

bool VelocityModule::camera_has_motion() const
{
  /* Only valid after sync. */
  if (inst_.is_viewport() || backward_only_) {
    /* These paths have no next step. */
    return *camera_steps[STEP_PREVIOUS] != *camera_steps[STEP_CURRENT];
  }
  return *camera_steps[STEP_PREVIOUS] != *camera_steps[STEP_CURRENT] &&
         *camera_steps[STEP_NEXT] != *camera_steps[STEP_CURRENT];
}

bool VelocityModule::camera_changed_projection() const
{
  /* Only valid after sync. */
  if (inst_.is_viewport()) {
    return camera_steps[STEP_PREVIOUS]->type != camera_steps[STEP_CURRENT]->type;
  }
  /* Cannot happen in render mode since we set the type during the init phase. */
  return false;
}

float VelocityModule::step_time_delta_get(eVelocityStep start, eVelocityStep end) const
{
  return step_time[end] - step_time[start];
}

bool VelocityModule::export_current_step_for_sequence(VelocityPersistentStep &dst)
{
  dst.valid = false;
  if (inst_.is_viewport() || inst_.is_baking() || !backward_only_ || !has_previous_render_step_) {
    return false;
  }
  dst.camera = *camera_steps[STEP_CURRENT];
  dst.step_time = step_time[STEP_CURRENT];
  dst.object_usage = object_steps_usage[STEP_CURRENT];
  dst.object_buf.reset(object_steps[STEP_CURRENT]);
  object_steps[STEP_CURRENT] = new VelocityObjectBuf();
  dst.geometry_buf.reset(geometry_steps[STEP_CURRENT]);
  geometry_steps[STEP_CURRENT] = new VelocityGeometryBuf();
  dst.velocity_map = std::move(velocity_map);
  velocity_map.clear();
  dst.valid = true;
  return true;
}

bool VelocityModule::import_previous_step_from_sequence(VelocityPersistentStep &src)
{
  if (!src.valid || !src.object_buf || !src.geometry_buf) {
    return false;
  }
  delete object_steps[STEP_PREVIOUS];
  object_steps[STEP_PREVIOUS] = src.object_buf.release();
  delete geometry_steps[STEP_PREVIOUS];
  geometry_steps[STEP_PREVIOUS] = src.geometry_buf.release();
  *camera_steps[STEP_PREVIOUS] = src.camera;
  step_time[STEP_PREVIOUS] = src.step_time;
  object_steps_usage[STEP_PREVIOUS] = src.object_usage;
  object_steps_usage[STEP_CURRENT] = 0;
  object_steps_usage[STEP_NEXT] = 0;

  velocity_map.clear();
  for (MapItem<ObjectKey, VelocityObjectData> item : src.velocity_map.items()) {
    VelocityObjectData entry = item.value;
    entry.obj.ofs[STEP_PREVIOUS] = item.value.obj.ofs[STEP_CURRENT];
    entry.obj.ofs[STEP_CURRENT] = -1;
    entry.obj.ofs[STEP_NEXT] = -1;
    entry.obj.resource_index = uint(-1);
    entry.geo.ofs[STEP_PREVIOUS] = item.value.geo.ofs[STEP_CURRENT];
    entry.geo.len[STEP_PREVIOUS] = item.value.geo.len[STEP_CURRENT];
    entry.geo.ofs[STEP_CURRENT] = -1;
    entry.geo.len[STEP_CURRENT] = -1;
    entry.geo.ofs[STEP_NEXT] = -1;
    entry.geo.len[STEP_NEXT] = -1;
    entry.geo.do_deform = false;
    entry.id = 0;
    velocity_map.add(item.key, entry);
  }
  src.velocity_map.clear();
  src.valid = false;
  has_previous_render_step_ = true;
  last_render_step_time_ = step_time[STEP_PREVIOUS];
  return true;
}

/** \} */

}  // namespace blender::eevee
