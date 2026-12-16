/* SPDX-FileCopyrightText: 2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup draw
 *
 * `draw::Manager` is the interface between scene data and viewport engines.
 *
 * It holds per component data (`ObjectInfo`, `ObjectMatrices`, ...) indexed per `ResourceHandle`.
 *
 * \note It is currently work in progress and should replace the old global draw manager.
 */

#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_sys_types.hh"

#include "GPU_material.hh"

#include "IMB_imbuf.hh"

#include "draw_handle.hh"
#include "draw_resource.hh"
#include "draw_view.hh"

#include "RNA_access.hh"

#include <atomic>
#include <memory>

namespace blender {

struct Image;
struct ImageUser;

namespace draw {

/* Forward declarations. */

namespace detail {
template<typename T> class Pass;
}  // namespace detail

namespace command {
class DrawCommandBuf;
class DrawMultiBuf;
}  // namespace command

using PassSimple = detail::Pass<command::DrawCommandBuf>;
using PassMain = detail::Pass<command::DrawMultiBuf>;
class PassSortable;

struct StorageOnlyDraw {
  const Set<gpu::Shader *> &shaders;
  bool depth_test;
};

class Manager {
  using ObjectMatricesBuf = StorageArrayBuffer<ObjectMatrices, 128>;
  using ObjectBoundsBuf = StorageArrayBuffer<ObjectBounds, 128>;
  using ObjectInfosBuf = StorageArrayBuffer<ObjectInfos, 128>;
  using ObjectAttributeBuf = StorageArrayBuffer<ObjectAttribute, 128>;
  using LayerAttributeBuf = UniformArrayBuffer<LayerAttribute, 512>;

 public:
  struct SubmitDebugOutput {
    /** Indexed by resource id. */
    Span<uint32_t> visibility;
    /** Indexed by drawn instance. */
    Span<uint32_t> resource_id;
  };

  struct DataDebugOutput {
    /** Indexed by resource id. */
    Span<ObjectMatrices> matrices;
    /** Indexed by resource id. */
    Span<ObjectBounds> bounds;
    /** Indexed by resource id. */
    Span<ObjectInfos> infos;
  };

  struct DeferredTexture {
    /* Input to load textures from. */
    blender::Image *image = nullptr;
    blender::ImageUser *image_user = nullptr;
    bool use_tile_mapping = false;
    bool use_3d_lut_strip = false;
    bool use_cube_strip = false;
    int3 lut_dimensions = int3(0);
    GPUVolumeOptions volume_options;

    /* Loaded textures. */
    gpu::Texture *texture = nullptr;
    gpu::Texture *tile_mapping = nullptr;
  };

  /**
   * Buffers containing all object data. Referenced by resource index.
   * Exposed as public members for shader access after sync.
   */
  SwapChain<ObjectMatricesBuf, 2> matrix_buf;
  SwapChain<ObjectBoundsBuf, 2> bounds_buf;
  SwapChain<ObjectInfosBuf, 2> infos_buf;

  /**
   * Object Attributes are reference by indirection data inside ObjectInfos.
   * This is because attribute list is arbitrary.
   */
  ObjectAttributeBuf attributes_buf;

  /**
   * Table of all View Layer attributes required by shaders, used to populate the buffer below.
   */
  Map<uint32_t, GPULayerAttr> layer_attributes;

  /**
   * Buffer of layer attribute values, indexed and sorted by the hash.
   */
  LayerAttributeBuf layer_attributes_buf;

  /**
   * List of textures coming from Image data-blocks.
   * They need to be reference-counted in order to avoid being freed in another thread.
   */
  Vector<gpu::Texture *> acquired_textures;

 private:
  /**
   * List of texture that will be deferred loaded in parallel.
   * Note this uses std::unique_ptr because bind_texture uses the pointer address,
   * so it must be at a stable memory location.
   */
  Vector<std::unique_ptr<DeferredTexture>> deferred_textures_;

  /** Number of sync done by managers. Used for fingerprint. */
  static std::atomic<uint32_t> global_sync_counter_;

  /* Local sync counter. Used for fingerprint. Must never be null. */
  uint32_t sync_counter_ = 1;

  /** Number of resource handle recorded. */
  uint resource_len_ = 0;
  /** Number of object attribute recorded. */
  uint attribute_len_ = 0;
  bool instance_buffer_reuse_enabled_ = false;
  bool compact_instances_enabled_ = false;
  StorageArrayBuffer<float4, 1, true> cluster_bounds_ = {"InstanceClusterBounds"};
  bool use_cluster_bounds_ = false;
  uint64_t compact_instance_count_ = 0;
  uint64_t instance_device_fallbacks_ = 0;
  uint64_t instance_material_fallbacks_ = 0;
  uint64_t gpu_reused_instance_count_ = 0;
  uint64_t gpu_resource_upload_bytes_ = 0;

  struct CachedInstanceRange {
    IndexRange indices;
    uint64_t version;
    ObjectBounds bounds;
    ObjectInfos info;
    float shadow_normal_offset;
    bool eligible = true;
    int attribute_offset = -1;
    uint attributes_per_instance = 0;

    bool matches(const CachedInstanceRange &previous) const;
  };

  /** Match against the last contents of each GPU resource swap-chain slot. */
  struct InstanceBufferSlot {
    Vector<CachedInstanceRange> ranges;
    int64_t capacity = 0;
  };
  std::array<InstanceBufferSlot, 2> instance_buffer_slots_;
  int instance_buffer_slot_ = 0;
  Vector<CachedInstanceRange> instance_ranges_;
  Vector<ObjectAttribute> previous_attributes_;
  int64_t previous_attribute_capacity_ = 0;

  void invalidate_instance_range(ResourceHandleRange handle);
  void record_instance_attribute_layout(ResourceHandleRange handle);
  bool extract_shared_instance_attributes(ResourceHandleRange handle,
                                          const ObjectRef &ref,
                                          Span<const GPUUniformAttr *> attributes);
  void upload_attributes();
  Vector<IndexRange> upload_resources();

  /** Unique referenced objects requested by all materials in this manager. */
  Map<uint32_t, GPUReferencedObject> referenced_objects_;
  Vector<GPULightShaderParameterRequest> light_shader_parameter_requests_;
  uint referenced_object_table_offset_ = 0;
  uint referenced_object_table_size_ = 0;

  Object *object_active = nullptr;

 public:
  Manager() {};
  ~Manager();

  void instance_cache_stats(InstanceCacheStats &stats) const;
  ResourceHandleRange instance_material_fallback(ResourceHandleRange handle);

  /**
   * Create a unique resource handle for the given object.
   * Returns the existing handle if it exists.
   */
  /* WORKAROUND: Instead of breaking const correctness everywhere, we only break it for this. */
  ResourceHandleRange unique_handle(const ObjectRef &ref);

  ResourceHandleRange unique_handle_for_sculpt(const ObjectRef &ref);

  /** Source-space placement with the decal's own identity and instance attributes. */
  ResourceHandleRange mesh_decal_handle(const ObjectRef &ref);

  /**
   * Create a new resource handle for the given object.
   */
  ResourceHandleRange resource_handle(const ObjectRef &ref, float inflate_bounds = 0.0f);
  /**
   * Create a new resource handle for the given object, but optionally override model matrix and
   * bounds.
   */
  ResourceHandleRange resource_handle(const ObjectRef &ref,
                                      const float4x4 *model_matrix,
                                      const float3 *bounds_center,
                                      const float3 *bounds_half_extent);
  /**
   * Get resource id for a loose matrix. The draw-calls for this resource handle won't be culled
   * and there won't be any associated object info / bounds. Assumes correct handedness / winding.
   */
  ResourceHandle resource_handle(const float4x4 &model_matrix);
  /**
   * Get resource id for a loose matrix with bounds. The draw-calls for this resource handle will
   * be culled but there won't be any associated object info / bounds.
   * Assumes correct handedness / winding.
   */
  ResourceHandle resource_handle(const float4x4 &model_matrix,
                                 const float3 &bounds_center,
                                 const float3 &bounds_half_extent);
  /**
   * Get resource id for particle system. The draw-calls for this resource won't be culled. The
   * associated object info will contain the info from its parent object.
   */
  ResourceHandle resource_handle_for_psys(const ObjectRef &ref, const float4x4 &model_matrix);

  /** Update the bounds of an already created handle. */
  void update_handle_bounds(ResourceHandleRange handle,
                            const ObjectRef &ref,
                            float inflate_bounds = 0.0f);

  /**
   * Populate additional per resource data on demand.
   * IMPORTANT: Should be called only **once** per object.
   */
  void extract_object_attributes(ResourceHandleRange handle,
                                 const ObjectRef &ref,
                                 const GPUMaterial *material);
  void extract_object_attributes(ResourceHandleRange handle,
                                 const ObjectRef &ref,
                                 Span<GPUMaterial *> materials);
  /** Reuse a request schema while reading fresh values for this object and its instances. */
  void extract_object_attributes(ResourceHandleRange handle,
                                 const ObjectRef &ref,
                                 Span<const GPUUniformAttr *> attributes);

  void extract_all_object_attributes(ResourceHandleRange handle, const ObjectRef &ref);

  /**
   * Collect necessary View Layer attributes.
   */
  /** Collect layer attributes and referenced-object requests from a material. */
  void register_material_resources(GPUMaterial *material);

  /**
   * Compute <-> Graphic queue transition is quite slow on some backend. To avoid unnecessary
   * switching, it is better to dispatch all visibility computation as soon as possible before any
   * graphic work.
   *
   * Grouping the calls to `compute_visibility()` together is also beneficial for PSO switching
   * overhead. Same thing applies to `generate_commands()`.
   *
   * IMPORTANT: Generated commands are stored inside #PassMain and overrides commands generated for
   * a previous view.
   *
   * Before:
   * \code{.cpp}
   * manager.submit(pass1, view1);
   * manager.submit(pass2, view1);
   * manager.submit(pass1, view2);
   * manager.submit(pass2, view2);
   * \endcode
   *
   * After:
   * \code{.cpp}
   * manager.compute_visibility(view1);
   * manager.compute_visibility(view2);
   *
   * manager.generate_commands(pass1, view1);
   * manager.generate_commands(pass2, view1);
   *
   * manager.submit(pass1, view1);
   * manager.submit(pass2, view1);
   *
   * manager.generate_commands(pass1, view2);
   * manager.generate_commands(pass2, view2);
   *
   * manager.submit(pass1, view2);
   * manager.submit(pass2, view2);
   * \endcode
   */

  /**
   * Compute visibility of #ResourceHandle for the given #View.
   * The commands needs to be regenerated for any change inside the #Manager or in the #View.
   * Avoids just in time computation of visibility.
   */
  void compute_visibility(View &view);
  /**
   * Same as compute_visibility but only do it if needed.
   */
  void ensure_visibility(View &view);
  /**
   * Generate commands for #ResourceHandle for the given #View and #PassMain.
   * The commands needs to be regenerated for any change inside the #Manager, the #PassMain or in
   * the #View. Avoids just in time command generation.
   *
   * IMPORTANT: Generated commands are stored inside #PassMain and overrides commands previously
   * generated for a previous view.
   */
  void generate_commands(PassMain &pass, View &view);
  void generate_commands(PassSortable &pass, View &view);
  /**
   * Generate commands on CPU. Doesn't have the GPU compute dispatch overhead.
   */
  void generate_commands(PassSimple &pass);

  /**
   * Make sure the shader specialization constants are already compiled.
   * This avoid stalling the real submission call because of specialization.
   */
  void warm_shader_specialization(PassMain &pass);
  void warm_shader_specialization(PassSimple &pass);

  /**
   * Submit a pass for drawing. All resource reference will be dereferenced and commands will be
   * sent to GPU. Visibility and command generation **must** have already been done explicitly
   * using `compute_visibility` and `generate_commands`.
   */
  void submit_only(PassMain &pass, View &view, const StorageOnlyDraw *storage_only = nullptr);
  /**
   * Submit a pass for drawing. All resource reference will be dereferenced and commands will be
   * sent to GPU. Visibility and command generation are run JIT if needed.
   */
  void submit(PassSimple &pass, View &view);
  void submit(PassMain &pass, View &view, const StorageOnlyDraw *storage_only = nullptr);
  void submit(PassSortable &pass, View &view, const StorageOnlyDraw *storage_only = nullptr);
  /**
   * Variant without any view. Must not contain any shader using `draw_view` create info.
   */
  void submit(PassSimple &pass, bool inverted_view = false);

  /**
   * Submit a pass for drawing but read back all data buffers for inspection.
   */
  SubmitDebugOutput submit_debug(PassSimple &pass, View &view);
  SubmitDebugOutput submit_debug(PassMain &pass, View &view);

  /**
   * Check data buffers of the draw manager. Only to be used after end_sync().
   */
  DataDebugOutput data_debug();

  /**
   * Will take a reference counted texture and release it after drawing. To be used for
   * texture coming from blender Image.
   */
  void hold_texture(gpu::Texture *texture)
  {
    if (texture != nullptr) {
      acquired_textures.append(texture);
    }
  }

  /**
   * Add deferred loading texture.
   */
  DeferredTexture &add_texture_deferred(blender::Image *image,
                                        blender::ImageUser *image_user,
                                        const bool use_tile_mapping)
  {
    deferred_textures_.append(std::make_unique<DeferredTexture>());
    DeferredTexture &deferred = *deferred_textures_.last();
    deferred.image = image;
    deferred.image_user = image_user;
    deferred.use_tile_mapping = use_tile_mapping;
    return deferred;
  }

  /**
   * Return true if there are textures pending deferred loading this frame.
   */
  bool has_deferred_textures() const
  {
    return !deferred_textures_.is_empty();
  }

  int64_t deferred_texture_count() const
  {
    return deferred_textures_.size();
  }

  /**
   * Return the number of resource handles allocated.
   */
  uint resource_handle_count() const
  {
    return resource_len_;
  }

  /** TODO(fclem): The following should become private at some point. */
  void begin_sync(Object *object_active = nullptr);
  void end_sync();

  void load_deferred_textures();

  void debug_bind();
  void resource_bind();

 private:
  void sync_layer_attributes();
  void sync_referenced_objects();
  void sync_light_shader_parameters();

  /* Fingerprint of the manager in a certain state. Assured to not be 0.
   * Not reliable enough for general update detection. Only to be used for debugging assertion. */
  uint64_t fingerprint_get();
};

inline ResourceHandleRange Manager::unique_handle(const ObjectRef &ref)
{
  if (!ref.handle_.is_valid()) {
    /* WORKAROUND: Instead of breaking const correctness everywhere, we only break it for this. */
    const_cast<ObjectRef &>(ref).handle_ = resource_handle(ref);
  }
  return ref.handle_;
}

inline ResourceHandleRange Manager::mesh_decal_handle(const ObjectRef &ref)
{
  if (ref.object->decal_space == DECAL_SPACE_OBJECT) {
    return unique_handle(ref);
  }
  const uint first = resource_len_;
  ObjectInfos prototype{};
  prototype.sync(ref, ref.is_active(object_active), false);
  for (const int i : IndexRange(ref.instances_count())) {
    const float4x4 model = ref.mesh_decal_to_world(i);
    matrix_buf.current().get_or_resize(resource_len_).sync(model);
    bounds_buf.current().get_or_resize(resource_len_).sync();
    ObjectInfos &info = infos_buf.current().get_or_resize(resource_len_++);
    info = prototype;
    info.random = ref.random(i);
    SET_FLAG_FROM_TEST(info.flag, math::is_negative(model), eObjectInfoFlag::OBJECT_NEGATIVE_SCALE);
  }
  return ResourceHandleRange(ResourceHandle(first, false), resource_len_ - first);
}

inline ResourceHandleRange Manager::resource_handle(const ObjectRef &ref, float inflate_bounds)
{
  bool is_active_object = ref.is_active(object_active);
  bool is_active_edit_mode = object_active &&
                             (DRW_object_is_in_edit_mode(object_active) ||
                              ELEM(object_active->mode, OB_MODE_TEXTURE_PAINT, OB_MODE_SCULPT)) &&
                             ref.object->mode == object_active->mode;
  if (ref.is_range()) {
    const uint start = resource_len_;
    const uint count = ref.instances_count();
    const InstanceBatch *batch = ref.instance_batch();
    /* Keep handles dense: EEVEE and Workbench still write 16-bit object IDs. */
    resource_len_ += count;

    ObjectBounds proto_bounds{};
    proto_bounds.sync(*ref.object, inflate_bounds);

    ObjectInfos proto_info{};
    proto_info.sync(ref, is_active_object, is_active_edit_mode);

    matrix_buf.current().get_or_resize(resource_len_ - 1);
    bounds_buf.current().get_or_resize(resource_len_ - 1);
    infos_buf.current().get_or_resize(resource_len_ - 1);
    MutableSpan<ObjectMatrices> matrices = matrix_buf.current().as_span().slice(start, count);
    MutableSpan<ObjectInfos> infos = infos_buf.current().as_span().slice(start, count);
    const auto &duplis = batch ? batch->instances : *ref.duplis_;
    const bool can_cache = batch && count >= DRW_COMMAND_GROUP_SIZE;
    const bool reuse_buffers = can_cache && instance_buffer_reuse_enabled_;
    const bool compact = can_cache && compact_instances_enabled_;
    compact_instance_count_ += compact ? count : 0;
    instance_device_fallbacks_ += (can_cache && !reuse_buffers);
    MutableSpan<ObjectBounds> bounds = bounds_buf.current().as_span().slice(start, count);
    for (const int c : IndexRange((count + InstanceBatch::chunk_size - 1) / InstanceBatch::chunk_size)) {
      const IndexRange part = IndexRange(count).drop_front(c * InstanceBatch::chunk_size)
                                  .take_front(InstanceBatch::chunk_size);
      if (reuse_buffers) {
        CachedInstanceRange range{part.shift(start), batch->chunk_versions[c], proto_bounds,
                                  proto_info, ref.object->shadow_terminator_normal_offset};
        instance_ranges_.append(range);
#ifdef NDEBUG
        /* This swap-chain slot retains both the CPU staging data and the GPU resources. */
        const InstanceBufferSlot &slot = instance_buffer_slots_[instance_buffer_slot_];
        if (slot.capacity == matrix_buf.current().size()) {
          const auto prev = std::ranges::lower_bound(slot.ranges, range.indices.start(), {},
              [](const CachedInstanceRange &item) { return item.indices.start(); });
          if (prev != slot.ranges.end() && range.matches(*prev)) {
            continue;
          }
        }
#endif
      }
      bounds.slice(part).fill(proto_bounds);
      if (batch) {
        matrices.slice(part).copy_from(batch->matrices.as_span().slice(part));
      }
      for (const int i : part) {
        const DupliObject *dupli = duplis[i];
        const float4x4 model(dupli->mat);
        if (!batch) {
          matrices[i].sync(model);
        }
        ObjectInfos &info = infos[i];
        info = proto_info;
        info.random = dupli->random_id * (1.0f / float(0xFFFFFFFF));
        info.shadow_terminator_normal_offset = shadow_terminator_normal_offset_get(*ref.object, model);
      }
    }
    return ResourceHandleRange(
        ResourceHandle(start, (ref.object->transflag & OB_NEG_SCALE) != 0), count, compact);
  }
  else {
    matrix_buf.current().get_or_resize(resource_len_).sync(*ref.object);
    bounds_buf.current().get_or_resize(resource_len_).sync(*ref.object, inflate_bounds);
    infos_buf.current()
        .get_or_resize(resource_len_)
        .sync(ref, is_active_object, is_active_edit_mode);
    return ResourceHandle(resource_len_++, (ref.object->transflag & OB_NEG_SCALE) != 0);
  }
}

inline ResourceHandleRange Manager::resource_handle(const ObjectRef &ref,
                                                    const float4x4 *model_matrix,
                                                    const float3 *bounds_center,
                                                    const float3 *bounds_half_extent)
{
  BLI_assert(!ref.is_range());
  bool is_active_object = ref.is_active(object_active);
  bool is_active_edit_mode = object_active &&
                             (DRW_object_is_in_edit_mode(object_active) ||
                              ELEM(object_active->mode, OB_MODE_TEXTURE_PAINT, OB_MODE_SCULPT)) &&
                             ref.object->mode == object_active->mode;
  if (model_matrix) {
    matrix_buf.current().get_or_resize(resource_len_).sync(*model_matrix);
  }
  else {
    matrix_buf.current().get_or_resize(resource_len_).sync(*ref.object);
  }
  if (bounds_center && bounds_half_extent) {
    bounds_buf.current().get_or_resize(resource_len_).sync(*bounds_center, *bounds_half_extent);
  }
  else {
    bounds_buf.current().get_or_resize(resource_len_).sync(*ref.object);
  }
  infos_buf.current()
      .get_or_resize(resource_len_)
      .sync(ref, is_active_object, is_active_edit_mode);
  return ResourceHandle(resource_len_++, (ref.object->transflag & OB_NEG_SCALE) != 0);
}

inline ResourceHandle Manager::resource_handle(const float4x4 &model_matrix)
{
  matrix_buf.current().get_or_resize(resource_len_).sync(model_matrix);
  bounds_buf.current().get_or_resize(resource_len_).sync();
  infos_buf.current().get_or_resize(resource_len_).sync();
  return ResourceHandle(resource_len_++, false);
}

inline ResourceHandle Manager::resource_handle(const float4x4 &model_matrix,
                                               const float3 &bounds_center,
                                               const float3 &bounds_half_extent)
{
  matrix_buf.current().get_or_resize(resource_len_).sync(model_matrix);
  bounds_buf.current().get_or_resize(resource_len_).sync(bounds_center, bounds_half_extent);
  infos_buf.current().get_or_resize(resource_len_).sync();
  return ResourceHandle(resource_len_++, false);
}

inline ResourceHandle Manager::resource_handle_for_psys(const ObjectRef &ref,
                                                        const float4x4 &model_matrix)
{
  BLI_assert(!ref.is_range());
  bool is_active_object = ref.is_active(object_active);
  bool is_active_edit_mode = object_active &&
                             (DRW_object_is_in_edit_mode(object_active) ||
                              ELEM(object_active->mode, OB_MODE_TEXTURE_PAINT, OB_MODE_SCULPT)) &&
                             ref.object->mode == object_active->mode;
  matrix_buf.current().get_or_resize(resource_len_).sync(model_matrix);
  bounds_buf.current().get_or_resize(resource_len_).sync();
  infos_buf.current()
      .get_or_resize(resource_len_)
      .sync(ref, is_active_object, is_active_edit_mode);
  return ResourceHandle(resource_len_++, (ref.object->transflag & OB_NEG_SCALE) != 0);
}

inline void Manager::update_handle_bounds(ResourceHandleRange handle,
                                          const ObjectRef &ref,
                                          float inflate_bounds)
{
  ObjectBounds bounds{};
  bounds.sync(*ref.object, inflate_bounds);
  bounds_buf.current()
      .as_span()
      .slice(ResourceID(handle.id_range().start()).index(), handle.id_range().size())
      .fill(bounds);
  if (ref.instance_batch()) {
    invalidate_instance_range(handle);
  }
}

inline void Manager::extract_object_attributes(ResourceHandleRange handle,
                                               const ObjectRef &ref,
                                               const GPUMaterial *material)
{
  const GPUUniformAttrList *attr_list = GPU_material_uniform_attributes(material);

  int instance_index = 0;
  for (ResourceID resource_id : handle.id_range()) {
    ObjectInfos &infos = infos_buf.current().get_or_resize(resource_id.index());
    infos.object_attrs_offset = attribute_len_;
    infos.object_attrs_len = 0;
    if (attr_list != nullptr) {
      for (const GPUUniformAttr &attr : attr_list->list) {
        if (attributes_buf.get_or_resize(attribute_len_).sync(ref, *&attr, instance_index)) {
          infos.object_attrs_len++;
          attribute_len_++;
        }
      }
    }
    instance_index++;
  }
  if (ref.instance_batch() && attr_list && !attr_list->list.is_empty()) {
    record_instance_attribute_layout(handle);
  }
}

inline void Manager::extract_object_attributes(ResourceHandleRange handle,
                                               const ObjectRef &ref,
                                               Span<GPUMaterial *> materials)
{
  Map<uint32_t, const GPUUniformAttr *, 4> attributes;

  for (const GPUMaterial *mat : materials) {
    const GPUUniformAttrList *attr_list = GPU_material_uniform_attributes(mat);
    if (attr_list == nullptr) {
      continue;
    }
    for (const GPUUniformAttr &attr : attr_list->list) {
      attributes.add(attr.hash_code, &attr);
    }
  }

  Vector<const GPUUniformAttr *, 4> requests;
  for (const GPUUniformAttr *attribute : attributes.values()) {
    requests.append(attribute);
  }
  extract_object_attributes(handle, ref, requests.as_span());
}

inline void Manager::extract_all_object_attributes(ResourceHandleRange handle,
                                                   const ObjectRef &ref)
{
  if (ref.instance_batch()) {
    invalidate_instance_range(handle);
  }
  /* TODO: Make find_property_rgba public and call it directly. */
  Vector<const char *, 8> attrs;

  PointerRNA ob_ptr = RNA_id_pointer_create(&ref.object->id);
  if (IDProperty *group = RNA_struct_idprops(&ob_ptr, false)) {
    BLI_assert(group->type == IDP_GROUP);
    for (IDProperty &prop : group->data.group) {
      attrs.append(prop.name);
    }
  }
  PointerRNA data_ptr = RNA_id_pointer_create(ref.object->data);
  if (IDProperty *group = RNA_struct_idprops(&data_ptr, false)) {
    BLI_assert(group->type == IDP_GROUP);
    for (IDProperty &prop : group->data.group) {
      attrs.append(prop.name);
    }
  }

  int instance_index = 0;
  for (ResourceID resource_id : handle.id_range()) {
    ObjectInfos &infos = infos_buf.current().get_or_resize(resource_id.index());
    infos.object_attrs_offset = attribute_len_;
    for (const char *name : attrs) {
      if (attributes_buf.get_or_resize(attribute_len_).sync(ref, name, false, instance_index)) {
        infos.object_attrs_len++;
        attribute_len_++;
      }
    }
    instance_index++;
  }
}

inline void Manager::register_material_resources(GPUMaterial *material)
{
  for (const auto &request : GPU_material_light_shader_parameters(material)) {
    bool found = false;
    for (const auto &existing : light_shader_parameter_requests_) {
      if (existing.object_uid == request.object_uid && STREQ(existing.name, request.name)) {
        found = true;
        break;
      }
    }
    if (!found) {
      light_shader_parameter_requests_.append(request);
    }
  }
  const ListBaseT<GPULayerAttr> *attr_list = GPU_material_layer_attributes(material);

  if (attr_list != nullptr) {
    for (const GPULayerAttr &attr : *attr_list) {
      /* Since layer attributes are global to the whole render pass,
       * this only collects a table of their names. */
      layer_attributes.add(attr.hash_code, *&attr);
    }
  }

  const int referenced_object_count = GPU_material_referenced_object_count(material);
  for (int index = 0; index < referenced_object_count; index++) {
    const GPUReferencedObject *request = GPU_material_referenced_object_get(material, index);
    if (request == nullptr || request->session_uid == 0) {
      continue;
    }
    GPUReferencedObject &entry = referenced_objects_.lookup_or_add(request->session_uid, *request);
    entry.flags |= request->flags;
  }
}

}  // namespace draw

/* TODO(@fclem): This is for testing. The manager should be passed to the engine through the
 * callbacks. */
draw::Manager *DRW_manager_get();

}  // namespace blender
