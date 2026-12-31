/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * The velocity pass outputs motion vectors to use for either
 * temporal re-projection or motion blur.
 *
 * It is the module that tracks the objects data between frames updates.
 */

#pragma once

#include <variant>
#include <memory>

#include "BLI_map.hh"

#include "DRW_gpu_wrapper.hh"

#include "GPU_batch.hh"

#include "eevee_camera_shared.hh"
#include "eevee_defines.hh"
#include "eevee_sync.hh"
#include "eevee_velocity_shared.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name VelocityModule
 *
 * \{ */

using CameraDataBuf = draw::UniformBuffer<CameraData>;
using VelocityGeometryBuf = draw::StorageScratchBuffer<float4, 16>;
using VelocityIndexBuf = draw::StorageArrayBuffer<VelocityIndex, 16>;
using VelocityObjectBuf = draw::StorageArrayBuffer<float4x4, 16>;

/** Container for scene velocity data. */
class VelocityModule {
 public:
  struct RuntimeStats {
    uint64_t snapshot_vertices = 0;
    uint64_t snapshot_copy_bytes = 0;
    uint64_t geometry_reallocations = 0;
    uint64_t geometry_shrinks = 0;
    uint64_t indirection_reallocations = 0;
    uint64_t indirection_shrinks = 0;
    uint64_t upload_bytes = 0;
    uint64_t geometry_capacity_bytes = 0;
    uint64_t indirection_capacity_bytes = 0;
    double snapshot_cpu_ms = 0.0;
  };

  struct VelocityObjectData : public VelocityIndex {
    /** ID key to retrieve the corresponding #VelocityGeometryData after copy. */
    uint64_t id;
  };
  struct VelocityGeometryData {
    /** VertBuf not yet ready to be copied to the #VelocityGeometryBuf. */
    std::variant<std::monostate, gpu::Batch *, gpu::VertBuf *> pos_buf;
    /** An identical evaluated mesh already owns the position stream for this step. */
    uint64_t shared_id = 0;
    /* Offset in the #VelocityGeometryBuf to the start of the data. In vertex. */
    int ofs = 0;
    /* Length of the vertex buffer. In vertex. */
    int len = 0;

    gpu::VertBuf *pos_buf_get() const
    {
      if (std::holds_alternative<gpu::VertBuf *>(this->pos_buf)) {
        return std::get<gpu::VertBuf *>(this->pos_buf);
      }
      if (std::holds_alternative<gpu::Batch *>(this->pos_buf)) {
        gpu::VertBuf *buf = std::get<gpu::Batch *>(this->pos_buf)->verts_(1);
        if (!buf) {
          return nullptr;
        }
        BLI_assert(STREQ(buf->format.names, "pos"));
        return buf;
      }
      return nullptr;
    }

    /* Returns true if the data is or **will** be available after the end of sync. */
    bool has_data() const
    {
      if (std::holds_alternative<gpu::VertBuf *>(this->pos_buf)) {
        return true;
      }
      if (std::holds_alternative<gpu::Batch *>(this->pos_buf)) {
        return true;
      }
      return false;
    }
  };

  /** CPU vertex identity follows the evaluated mesh vertices, rather than the raster mesh's
   * corner-expanded vertex buffer. Only retained when final geometry lines request motion blur. */
  struct GeometryLineStep {
    std::shared_ptr<const Vector<float3>> positions;
    float4x4 object_to_world;
    uint64_t topology = 0;
    uint64_t revision = 0;
  };
  /**
   * The map contains indirection indices to the obmat and geometry in each step buffer.
   * Note that each object component gets its own resource id so one component correspond to one
   * geometry offset.
   */
  Map<ObjectKey, VelocityObjectData> velocity_map;
  /** Contains all objects matrices for each time step. */
  std::array<VelocityObjectBuf *, 3> object_steps;
  /** Contains all Geometry steps from deforming objects for each time step. */
  std::array<VelocityGeometryBuf *, 3> geometry_steps;
  /** Number of occupied slot in each `object_steps`. */
  int3 object_steps_usage = int3(0);
  /** Buffer of all #VelocityIndex used in this frame. Indexed by draw manager resource id. */
  VelocityIndexBuf indirection_buf;
  /** Frame time at which each steps were evaluated. */
  float3 step_time;

  /**
   * Copies of camera data. One for previous and one for next time step.
   */
  std::array<CameraDataBuf *, 3> camera_steps;

 private:
  Instance &inst_;

  /** Pending copies and their borrowed evaluated mesh keys live for one sync only. */
  Map<uint64_t, VelocityGeometryData> geometry_map;
  Map<MeshPositionKey, uint64_t> mesh_positions_;

  /** Step being synced. */
  eVelocityStep step_ = STEP_CURRENT;
  /** Step referenced as next step. */
  eVelocityStep next_step_ = STEP_NEXT;

  /* These counters follow the physical buffers when the history steps rotate. */
  std::array<uint32_t, 3> geometry_low_usage_count_ = {};
  uint32_t indirection_low_usage_count_ = 0;
  int64_t indirection_initialized_size_ = 0;
  RuntimeStats runtime_stats_;
  bool runtime_stats_enabled_ = false;
  bool geometry_line_steps_enabled_ = false;
  bool backward_only_ = false;
  bool has_previous_render_step_ = false;
  float last_render_step_time_ = 0.0f;
  bool viewport_object_velocity_enabled_ = true;
  uint64_t viewport_geometry_update_ = 0;
  int64_t viewport_geometry_length_ = 0;
  bool dummy_buffers_initialized_ = false;
  std::array<Map<ObjectKey, GeometryLineStep>, 3> geometry_line_steps_;

 public:
  void discard_pending_geometry()
  {
    mesh_positions_.clear();
    geometry_map.clear();
  }

  VelocityModule(Instance &inst) : inst_(inst)
  {
    for (VelocityObjectBuf *&step_buf : object_steps) {
      step_buf = new VelocityObjectBuf();
    }
    for (VelocityGeometryBuf *&step_buf : geometry_steps) {
      step_buf = new VelocityGeometryBuf();
    }
    for (CameraDataBuf *&step_buf : camera_steps) {
      step_buf = new CameraDataBuf();
    }
  };

  ~VelocityModule()
  {
    for (VelocityObjectBuf *step_buf : object_steps) {
      delete step_buf;
    }
    for (VelocityGeometryBuf *step_buf : geometry_steps) {
      delete step_buf;
    }
    for (CameraDataBuf *step_buf : camera_steps) {
      delete step_buf;
    }
  }

  void init();

  const RuntimeStats &runtime_stats_get() const
  {
    return runtime_stats_;
  }

  void step_camera_sync();
  void step_sync(eVelocityStep step, float time);

  /* Gather motion data. Returns true if the object **can** have motion. */
  bool step_object_sync(const ObjectHandle &ob_handle,
                        HairParticleInfo const *hair_particle = nullptr);

  /**
   * In Render, moves the next frame data to previous frame data. Nullify next frame data.
   * In Viewport, the current frame data will be used as previous frame data in the next frame.
   */
  void step_swap();

  void begin_sync();
  /** This is the end of the current frame sync. Not the step_sync. */
  void end_sync();

  template<typename PassType> void bind_resources(PassType &pass, bool material_shadow = false)
  {
    /* Storage Buffer. */
    const int base = material_shadow ? MATERIAL_SHADOW_VELOCITY_FIRST_SLOT : 0;
    pass.bind_ssbo(base + VELOCITY_OBJ_PREV_BUF_SLOT, &(*object_steps[STEP_PREVIOUS]));
    pass.bind_ssbo(base + VELOCITY_OBJ_NEXT_BUF_SLOT, &(*object_steps[next_step_]));
    pass.bind_ssbo(base + VELOCITY_GEO_PREV_BUF_SLOT, &(*geometry_steps[STEP_PREVIOUS]));
    pass.bind_ssbo(base + VELOCITY_GEO_NEXT_BUF_SLOT, &(*geometry_steps[next_step_]));
    pass.bind_ssbo(material_shadow ? MATERIAL_SHADOW_VELOCITY_INDEX_SLOT : VELOCITY_INDIRECTION_BUF_SLOT,
                   &indirection_buf);
    /* Uniform Buffer. */
    pass.bind_ubo(VELOCITY_CAMERA_PREV_BUF, &(*camera_steps[STEP_PREVIOUS]));
    pass.bind_ubo(VELOCITY_CAMERA_CURR_BUF, &(*camera_steps[STEP_CURRENT]));
    pass.bind_ubo(VELOCITY_CAMERA_NEXT_BUF, &(*camera_steps[next_step_]));
  }

  /** Compare the evaluated shutter endpoints before the first sample is rendered. */
  bool shutter_has_transform_motion() const;
  bool camera_has_motion() const;
  bool camera_changed_projection() const;

  static uint64_t geometry_line_topology_hash(const Mesh &mesh);
  const GeometryLineStep *geometry_line_step_get(const ObjectRef &object,
                                                int instance,
                                                eVelocityStep step,
                                                uint64_t topology,
                                                int vertex_count) const;

  /* Returns frame time difference between two steps. */
  float step_time_delta_get(eVelocityStep start, eVelocityStep end) const;
  bool object_is_deform(const Object *ob);

  /* Perform VelocityGeometryData offset computation and copy into the geometry step buffer.
   * Should be called after all the vertex buffers have been updated by batch cache extraction. */
  void geometry_steps_fill();

  bool export_current_step_for_sequence(struct VelocityPersistentStep &dst);
  bool import_previous_step_from_sequence(struct VelocityPersistentStep &src);

 private:
  void swap_steps_pair(eVelocityStep step_a, eVelocityStep step_b, bool reuse_geometry = false);
  bool needs_viewport_object_velocity() const;
  void ensure_dummy_buffers();
  bool object_has_velocity(const Object *ob);
};

struct VelocityPersistentStep {
  CameraData camera{};
  float step_time = 0.0f;
  std::unique_ptr<VelocityObjectBuf> object_buf;
  int object_usage = 0;
  std::unique_ptr<VelocityGeometryBuf> geometry_buf;
  Map<ObjectKey, VelocityModule::VelocityObjectData> velocity_map;
  bool valid = false;
};

/** \} */

}  // namespace blender::eevee
