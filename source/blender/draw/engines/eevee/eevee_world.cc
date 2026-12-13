/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "BKE_lib_id.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "DEG_depsgraph_query.hh"
#include "NOD_shader.h"

#include "eevee_instance.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name World
 *
 * \{ */

World::~World()
{
  if (default_world_ != nullptr) {
    BKE_id_free(nullptr, default_world_);
  }
}

blender::World *World::default_world_get()
{
  if (default_world_ == nullptr) {
    default_world_ = BKE_id_new_nomain<blender::World>("EEVEE default world");

    default_world_->gpumaterial.clear_no_delete();
  }
  return default_world_;
}

blender::World *World::scene_world_get()
{
  if (inst_.scene == nullptr) {
    return default_world_get();
  }
  return (inst_.scene->world != nullptr) ? inst_.scene->world : default_world_get();
}

float World::sun_threshold()
{
  /* No sun extraction during baking. Color bake reads light data from the CPU-side culling
   * buffers, while world sunlight extraction is written on the GPU. Treating the extracted world
   * sun as a regular bake light would make repeated bakes depend on stale GPU buffer contents. */
  if (inst_.is_baking() || inst_.is_color_bake) {
    return 0.0;
  }

  float sun_threshold = scene_world_get()->sun_threshold;
  if (inst_.use_studio_light()) {
    /* Do not call `lookdev_world_.intensity_get()` as it might not be initialized yet. */
    sun_threshold *= inst_.v3d->shading.studiolight_intensity;
  }
  return sun_threshold;
}

void World::sunlight_clear()
{
  for (LightData &sun : sunlight) {
    sun = {};
    sun.object_to_world = float4x4::identity();
    sun.power_factor = float4(0.0f);
    sun.color = float3(0.0f);
    sun.type = LIGHT_SUN;
    sun.tilemap_index = LIGHT_NO_SHADOW;
    sun.sun.direction = float3(0.0f, 0.0f, 1.0f);
  }
  sunlight.push_update();
}

void World::sync()
{
  bool has_update = false;
  uses_scene_time_ = false;

  WorldHandle wo_handle = {inst_.scene->world ? inst_.get_recalc_flags(*inst_.scene->world) : 0};
  /* Detect world update before overriding it. */
  has_update = wo_handle.recalc != 0;

  bool wait_ready = true;  // TODO !inst_.is_image_render;

  /* Sync volume first since its result can override the surface world. */
  sync_volume(wo_handle, wait_ready);

  blender::World *bl_world;
  if (inst_.use_studio_light()) {
    has_update |= lookdev_world_.sync(LookdevParameters(inst_.v3d));
    bl_world = lookdev_world_.world_get();
  }
  else if ((inst_.view_layer->layflag & SCE_LAY_SKY) == 0) {
    bl_world = default_world_get();
  }
  else if (has_volume_absorption_) {
    bl_world = default_world_get();
  }
  else {
    bl_world = scene_world_get();
  }

  blender::World *world_override = DEG_get_evaluated(inst_.depsgraph,
                                                     inst_.view_layer->world_override);
  if (world_override) {
    bl_world = world_override;
  }
  surface_world_ = !inst_.use_studio_light() && (inst_.view_layer->layflag & SCE_LAY_SKY) != 0 ?
                       (world_override ? world_override : inst_.scene->world) :
                       nullptr;

  bNodeTree *ntree = (bl_world->nodetree) ? bl_world->nodetree : default_world_get()->nodetree;

  {
    if (has_volume_absorption_) {
      /* Replace world by black world. */
      bl_world = default_world_get();
    }
  }

  /* We have to manually test here because we have overrides. */
  blender::World *orig_world = DEG_get_original(bl_world);
  if (assign_if_different(prev_original_world, orig_world)) {
    has_update = true;
  }

  if (has_update || sun_threshold() <= 0.0f) {
    sunlight_clear();
  }

  inst_.light_probes.sync_world(bl_world, has_update);

  if (inst_.is_viewport() && has_update) {
    /* Catch lookdev viewport properties updates. */
    inst_.sampling.reset();
  }

  GPUMaterial *gpumat = inst_.shaders.world_shader_get(
      bl_world, ntree, MAT_PIPE_DEFERRED, !wait_ready);
  inst_.render_textures.material_sync(gpumat);
  inst_.materials.expression_diagnostics_publish(gpumat);

  if (GPU_material_status(gpumat) == GPU_MAT_FAILED) {
    bl_world = default_world_get();
    ntree = bl_world->nodetree;
    gpumat = inst_.shaders.world_shader_get(bl_world, ntree, MAT_PIPE_DEFERRED, !wait_ready);
  }
  if (GPU_material_status(gpumat) == GPU_MAT_QUEUED) {
    is_ready_ = false;
    return;
  }
  is_ready_ = true;
  uses_scene_time_ |= GPU_material_is_time_dependent(gpumat);

  inst_.manager->register_material_resources(gpumat);

  float opacity = inst_.use_studio_light() ? lookdev_world_.background_opacity_get() :
                                             inst_.film.background_opacity_get();
  float background_blur = inst_.use_studio_light() ? lookdev_world_.background_blur_get() : 0.0;

  inst_.pipelines.background.sync(gpumat, opacity, background_blur);
  inst_.pipelines.world.sync(gpumat);
}

void World::sync_surface()
{
  /* The World image describes a single camera projection. Keep it out of free view,
   * studio lighting, bake and the panoramic subviews. */
  if (surface_world_ == nullptr || surface_world_->nodetree == nullptr || inst_.is_baking() ||
      inst_.is_color_bake || inst_.is_custom_matrix() || !inst_.camera.is_camera_object() ||
      inst_.camera.is_panoramic())
  {
    return;
  }

  bNodeTree *tree = surface_world_->nodetree;
  tree->ensure_topology_cache();
  const bNode *output = ntreeShaderGBufferOutputNode(tree);
  if (output == nullptr) {
    return;
  }
  const auto linked = [&](const UString identifier) {
    const bNodeSocket *socket = output->input_by_identifier(identifier);
    return socket && ntreeShaderGBufferInputHasSource(*socket);
  };
  const bool has_color = output->custom1 == SHD_GBUFFER_UNLIT ||
                         output->custom2 != SHD_GBUFFER_EXTERNAL_DISABLED;
  const bool has_depth = linked("Depth"_ustr);
  if (!has_color && !has_depth) {
    return;
  }

  blender::Material *material = output->custom1 == SHD_GBUFFER_MATERIAL && output->id ?
                                    id_cast<blender::Material *>(output->id) :
                                    nullptr;
  if (material != nullptr && material->eevee_domain == MA_EEVEE_DOMAIN_FILTER) {
    inst_.info_append_i18n("World G-buffer Output requires a surface material");
    return;
  }

  const auto get_material = [&](eMaterialPipeline pipeline, blender::Material *surface) {
    GPUMaterial *gpumat = inst_.shaders.world_surface_shader_get(
        surface_world_, tree, surface, pipeline);
    inst_.materials.expression_diagnostics_publish(gpumat);
    if (GPU_material_status(gpumat) != GPU_MAT_SUCCESS) {
      const std::string error = GPU_material_error_message(gpumat);
      inst_.info_append("World G-buffer Output: {}", error);
      return static_cast<GPUMaterial *>(nullptr);
    }
    inst_.render_textures.material_sync(gpumat);
    inst_.manager->register_material_resources(gpumat);
    return gpumat;
  };

  if (has_color && inst_.film.background_opacity_get() > 0.0f) {
    GPUMaterial *sky = get_material(MAT_PIPE_WORLD_SURFACE_SKY, nullptr);
    if (GPU_material_has_gbuffer_output(sky, GPU_GBUFFER_COLOR) ||
        GPU_material_has_external_radiance(sky))
    {
      inst_.pipelines.background.surface_sky_sync(sky);
      uses_scene_time_ |= GPU_material_is_time_dependent(sky);
    }
  }

  if (!has_depth) {
    return;
  }
  if (output->custom1 == SHD_GBUFFER_MATERIAL && !material) {
    inst_.info_append_i18n("World G-buffer Output: select a surface material in Material mode");
    return;
  }
  GPUMaterial *prepass = get_material(MAT_PIPE_PREPASS_DEFERRED_VELOCITY, material);
  if (!GPU_material_has_gbuffer_output(prepass, GPU_GBUFFER_DEPTH)) {
    return;
  }
  const bool shade_surface = material != nullptr || GPU_material_has_surface_output(prepass);
  GPUMaterial *surface = shade_surface ? get_material(MAT_PIPE_DEFERRED, material) : nullptr;
  if (shade_surface && !GPU_material_has_gbuffer_output(surface, GPU_GBUFFER_DEPTH)) {
    return;
  }
  GPUMaterial *npr = nullptr;
  if (surface && (GPU_material_flag_get(surface, GPU_MATFLAG_NPR) ||
                  GPU_material_has_external_radiance(surface)))
  {
    npr = get_material(MAT_PIPE_DEFERRED_NPR, material);
  }
  inst_.pipelines.deferred.world_surface_sync(material, prepass, surface, npr);
  uses_scene_time_ |= GPU_material_is_time_dependent(prepass) ||
                      (surface && GPU_material_is_time_dependent(surface)) ||
                      (npr && GPU_material_is_time_dependent(npr));
}

void World::sync_volume(const WorldHandle &world_handle, bool wait_ready)
{
  /* Studio lights have no volume shader. */
  blender::World *world = inst_.use_studio_light() ? nullptr : inst_.scene->world;

  GPUMaterial *gpumat = nullptr;

  /* Only the scene world nodetree can have volume shader. */
  if (world && world->nodetree) {
    gpumat = inst_.shaders.world_shader_get(
        world, world->nodetree, MAT_PIPE_VOLUME_MATERIAL, !wait_ready);
    inst_.render_textures.material_sync(gpumat);
    inst_.materials.expression_diagnostics_publish(gpumat);
  }

  bool had_volume = has_volume_;

  if (gpumat && (GPU_material_status(gpumat) == GPU_MAT_SUCCESS)) {
    inst_.manager->register_material_resources(gpumat);
    has_volume_ = GPU_material_has_volume_output(gpumat);
    has_volume_scatter_ = GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_SCATTER);
    has_volume_absorption_ = GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_ABSORPTION);
    uses_scene_time_ |= GPU_material_is_time_dependent(gpumat);
  }
  else {
    has_volume_ = has_volume_absorption_ = has_volume_scatter_ = false;
  }

  /* World volume needs to be always synced for correct clearing of parameter buffers. */
  inst_.pipelines.world_volume.sync(gpumat);

  if (has_volume_ || had_volume) {
    inst_.volume.world_sync(world_handle);
  }
}

/** \} */

}  // namespace blender::eevee
