/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * A film is a buffer (usually at display extent)
 * that will be able to accumulate sample in any distorted camera_type
 * using a pixel filter.
 *
 * Input needs to be jittered so that the filter converges to the right result.
 */

#include "BLI_hash_c.hh"
#include "BLI_listbase.hh"
#include "BLI_rect.hh"
#include "BLI_set.hh"

#include "DNA_camera_types.h"
#include "DNA_layer_types.h"

#include "BKE_compositor.hh"
#include "BKE_idprop.hh"
#include "BKE_main.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_scene.hh"

#include "DEG_depsgraph_query.hh"

#include "GPU_framebuffer.hh"
#include "GPU_texture.hh"

#include "DRW_render.hh"
#include "NOD_shader.h"
#include "RE_pipeline.h"

#include "draw_view_data.hh"

#include "eevee_film.hh"
#include "eevee_instance.hh"
#include "eevee_native_postfx_output.hh"

namespace blender::eevee {

static_assert(EEVEE_RENDER_PASS_PRE_FX <= (1u << EEVEE_RENDER_PASS_MAX_BIT),
              "Film pass iteration must include Pre-FX");

/* -------------------------------------------------------------------- */
/** \name Arbitrary Output Variables
 * \{ */

void Film::init_aovs(const Set<std::string> &passes_used_by_viewport_compositor)
{
  Vector<ViewLayerAOV *> aovs;

  aovs_info.display_id = -1;
  aovs_info.display_is_value = false;
  aovs_info.value_len = aovs_info.color_len = 0;
  aovs_info.sr_nearest = uint4(0);

  if (inst_.is_viewport()) {
    /* Viewport case. */
    if (inst_.v3d->shading.render_pass == EEVEE_RENDER_PASS_AOV) {
      /* AOV display, request only a single AOV. */
      ViewLayerAOV *aov = static_cast<ViewLayerAOV *>(BLI_findstring(
          &inst_.view_layer->aovs, inst_.v3d->shading.aov_name, offsetof(ViewLayerAOV, name)));

      /* AOV found in view layer. */
      if (aov && (aov->flag & AOV_CONFLICT) == 0) {
        aovs.append(aov);
        aovs_info.display_id = 0;
        aovs_info.display_is_value = (aov->type == AOV_TYPE_VALUE);
      }
    }

    /* Material NPR trees can sample AOVs in the rendered viewport, but regular material
     * dependencies are only known after Film::sync() has initialized the render buffers.
     * Keep all view-layer AOVs available here so viewport AOV Input matches final render.
     * Filter graph usage is still tracked by name, but it is not the only viewport AOV user. */
    const bool request_all_viewport_aovs = true;
    const bool request_filter_aovs = inst_.filter_materials.uses_aov();

    if (request_all_viewport_aovs || request_filter_aovs || inst_.is_viewport_compositor_used) {
      for (ViewLayerAOV &aov : inst_.view_layer->aovs) {
        if ((aov.flag & AOV_CONFLICT) != 0) {
          continue;
        }
        /* Already added as a display pass. No need to add again. */
        if (aovs.contains(&aov)) {
          continue;
        }

        if (request_all_viewport_aovs || inst_.filter_materials.uses_aov_name(aov.name) ||
            passes_used_by_viewport_compositor.contains(aov.name))
        {
          aovs.append(&aov);
        }
      }
    }
  }
  else {
    /* Render case. */
    for (ViewLayerAOV &aov : inst_.view_layer->aovs) {
      aovs.append(&aov);
    }
  }

  if (aovs.size() > AOV_MAX) {
    inst_.info_append_i18n("Error: Too many AOVs");
    return;
  }

  /* Pack color AOV hashes first, then value AOV hashes. Value hashes are placed after
   * color hashes using the final color count as base, so the two must be packed in
   * separate passes to avoid collisions when a value AOV precedes a color AOV. */
  for (ViewLayerAOV *aov : aovs) {
    if (aov->type == AOV_TYPE_VALUE) {
      aovs_info.value_len++;
    }
    else {
      aovs_info.color_len++;
    }
  }

  int color_index = 0;
  int value_index = 0;
  for (ViewLayerAOV *aov : aovs) {
    const bool is_value = (aov->type == AOV_TYPE_VALUE);
    const int index = is_value ? value_index++ : color_index++;

    /* Value hashes live after all color hashes, so the split must use the final color count. */
    const int combined_index = is_value ? aovs_info.color_len + index : index;
    aovs_info.hash[combined_index / 4][combined_index % 4] = BLI_hash_string(aov->name);
    if (aov->flag & AOV_SR_NEAREST) {
      aovs_info.sr_nearest[combined_index / 32] |= 1u << (combined_index % 32);
    }
  }

  if (!aovs.is_empty()) {
    enabled_categories_ |= PASS_CATEGORY_AOV;
  }
}

gpu::Texture *Film::get_aov_texture(ViewLayerAOV *aov)
{
  bool is_value = (aov->type == AOV_TYPE_VALUE);
  Texture &accum_tx = is_value ? value_accum_tx_ : color_accum_tx_;

  /* Find AOV index next, by searching for the matching hash. */
  uint hash = BLI_hash_string(aov->name);
  int aov_index = -1;

  /* Hashes are packed in tuples of 4, and value hashes are placed after color hashes,
   * so we iterate only the relevant range. */
  IndexRange color_range(0, aovs_info.color_len);
  IndexRange value_range(aovs_info.color_len, aovs_info.value_len);
  for (int i : (is_value ? value_range : color_range)) {
    uint candidate_hash = aovs_info.hash[i / 4][i % 4];
    if (candidate_hash == hash) {
      aov_index = i - (is_value ? aovs_info.color_len : 0);
      break;
    }
  }

  if (aov_index == -1) {
    return nullptr;
  }

  accum_tx.ensure_layer_views();

  int index = aov_index + (is_value ? data_.aov_value_id : data_.aov_color_id);
  return accum_tx.layer_view(index);
}

float *Film::read_native_postfx_output(ViewLayerNativePostFXOutput *output)
{
  gpu::Texture *pass_tx = this->get_native_postfx_output_texture(output);

  if (pass_tx == nullptr) {
    return nullptr;
  }

  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE);

  float *result = static_cast<float *>(GPU_texture_read(pass_tx, GPU_DATA_FLOAT, 0));
  int channels = 4;
  const char *chan_id = "RGBA";
  eNodeSocketDatatype socket_type = SOCK_RGBA;
  NativePostFXOutputModule::output_render_pass_info(
      *output, inst_.view_layer, channels, chan_id, socket_type);
  if (channels == 3) {
    for (const int px : IndexRange(GPU_texture_width(pass_tx) * GPU_texture_height(pass_tx))) {
      float3 tmp = *(reinterpret_cast<float3 *>(result + px * 4));
      *(reinterpret_cast<float3 *>(result) + px) = tmp;
    }
  }

  return result;
}

gpu::Texture *Film::get_native_postfx_output_texture(ViewLayerNativePostFXOutput *output)
{
  for (const NativePostFXOutputModule::RuntimeOutput &runtime :
       inst_.native_postfx_outputs.outputs_get())
  {
    if (runtime.data != output) {
      continue;
    }

    Texture &accum_tx = runtime.storage_type == PASS_STORAGE_VALUE ? value_accum_tx_ :
                                                                     color_accum_tx_;
    const int index = runtime.storage_type == PASS_STORAGE_VALUE ?
                          data_.native_postfx_value_id + runtime.value_index :
                          data_.native_postfx_color_id + runtime.color_index;
    if (index < 0) {
      return nullptr;
    }

    accum_tx.ensure_layer_views();
    return accum_tx.layer_view(index);
  }

  return nullptr;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mist Pass
 * \{ */

void Film::sync_mist()
{
  const CameraData &cam = inst_.camera.data_get();
  const blender::World *world = inst_.scene->world;
  float mist_start = world ? world->miststa : cam.clip_near;
  float mist_distance = world ? world->mistdist : fabsf(cam.clip_far - cam.clip_near);
  int mist_type = world ? world->mistype : int(WO_MIST_LINEAR);

  switch (mist_type) {
    case WO_MIST_QUADRATIC:
      data_.mist_exponent = 2.0f;
      break;
    case WO_MIST_LINEAR:
      data_.mist_exponent = 1.0f;
      break;
    case WO_MIST_INVERSE_QUADRATIC:
      data_.mist_exponent = 0.5f;
      break;
  }

  data_.mist_scale = 1.0 / mist_distance;
  data_.mist_bias = -mist_start / mist_distance;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name FilmData
 * \{ */

inline bool operator==(const FilmData &a, const FilmData &b)
{
  return (a.extent == b.extent) && (a.offset == b.offset) &&
         (a.render_extent == b.render_extent) && (a.overscan == b.overscan) &&
         (a.filter_radius == b.filter_radius) && (a.scaling_factor == b.scaling_factor) &&
         (a.background_opacity == b.background_opacity);
}

inline bool operator!=(const FilmData &a, const FilmData &b)
{
  return !(a == b);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Film
 * \{ */

static bool film_cycles_view_layer_bool(const ViewLayer *view_layer, const char *prop_name)
{
  if (view_layer == nullptr) {
    return false;
  }
  const IDProperty *roots[2] = {view_layer->system_properties, view_layer->id_properties};
  for (const IDProperty *root : roots) {
    if (root == nullptr || root->type != IDP_GROUP) {
      continue;
    }
    const IDProperty *cycles = IDP_GetPropertyFromGroup(root, "cycles");
    if (cycles == nullptr || cycles->type != IDP_GROUP) {
      continue;
    }
    const IDProperty *prop = IDP_GetPropertyFromGroup(cycles, prop_name);
    if (prop == nullptr) {
      continue;
    }
    if (prop->type == IDP_BOOLEAN) {
      return IDP_bool_get(prop);
    }
    if (prop->type == IDP_INT) {
      return IDP_int_get(prop) != 0;
    }
  }
  return false;
}

static eViewLayerEEVEEPassType enabled_passes(const ViewLayer *view_layer)
{
  eViewLayerEEVEEPassType result = eViewLayerEEVEEPassType(view_layer->eevee.render_passes);

  /* We enforce the use of combined pass to be compliant with Cycles and EEVEE-Legacy (#122188). */
  result |= EEVEE_RENDER_PASS_COMBINED;

#define ENABLE_FROM_LEGACY(name_legacy, name_eevee) \
  SET_FLAG_FROM_TEST(result, \
                     (view_layer->passflag & SCE_PASS_##name_legacy) != 0, \
                     EEVEE_RENDER_PASS_##name_eevee);

  ENABLE_FROM_LEGACY(DEPTH, DEPTH)
  ENABLE_FROM_LEGACY(MIST, MIST)
  ENABLE_FROM_LEGACY(NORMAL, NORMAL)
  ENABLE_FROM_LEGACY(POSITION, POSITION)
  ENABLE_FROM_LEGACY(SHADOW, SHADOW)
  ENABLE_FROM_LEGACY(AO, AO)
  ENABLE_FROM_LEGACY(EMIT, EMIT)
  ENABLE_FROM_LEGACY(ENVIRONMENT, ENVIRONMENT)
  ENABLE_FROM_LEGACY(DIFFUSE_COLOR, DIFFUSE_COLOR)
  ENABLE_FROM_LEGACY(GLOSSY_COLOR, SPECULAR_COLOR)
  ENABLE_FROM_LEGACY(DIFFUSE_DIRECT, DIFFUSE_LIGHT)
  ENABLE_FROM_LEGACY(GLOSSY_DIRECT, SPECULAR_LIGHT)
  ENABLE_FROM_LEGACY(ENVIRONMENT, ENVIRONMENT)
  ENABLE_FROM_LEGACY(VECTOR, VECTOR)

#undef ENABLE_FROM_LEGACY

  SET_FLAG_FROM_TEST(result,
                     view_layer->cryptomatte_flag & VIEW_LAYER_CRYPTOMATTE_OBJECT,
                     EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT);
  SET_FLAG_FROM_TEST(result,
                     view_layer->cryptomatte_flag & VIEW_LAYER_CRYPTOMATTE_ASSET,
                     EEVEE_RENDER_PASS_CRYPTOMATTE_ASSET);
  SET_FLAG_FROM_TEST(result,
                     view_layer->cryptomatte_flag & VIEW_LAYER_CRYPTOMATTE_MATERIAL,
                     EEVEE_RENDER_PASS_CRYPTOMATTE_MATERIAL);

  SET_FLAG_FROM_TEST(result,
                     (view_layer->eevee.denoising_pass_flags & EEVEE_DENOISING_PASS_STORE) != 0,
                     EEVEE_RENDER_PASS_DENOISING_DEPTH | EEVEE_RENDER_PASS_DENOISING_NORMAL |
                         EEVEE_RENDER_PASS_DENOISING_ROUGHNESS |
                         EEVEE_RENDER_PASS_DENOISING_DIFFUSE_ALBEDO |
                         EEVEE_RENDER_PASS_DENOISING_SPECULAR_ALBEDO);

  if (film_cycles_view_layer_bool(view_layer, "use_pass_volume_direct")) {
    result |= EEVEE_RENDER_PASS_VOLUME_LIGHT;
  }
  if (film_cycles_view_layer_bool(view_layer, "denoising_store_passes")) {
    result |= EEVEE_RENDER_PASS_DENOISING_NORMAL | EEVEE_RENDER_PASS_DENOISING_DIFFUSE_ALBEDO |
              EEVEE_RENDER_PASS_DENOISING_SPECULAR_ALBEDO;
  }

  return result;
}

/* Get all pass types used by the viewport compositor from the set of all needed passes. */
static eViewLayerEEVEEPassType get_viewport_compositor_enabled_passes(
    const Set<std::string> &viewport_compositor_needed_passes, const ViewLayer *view_layer)
{
  const eViewLayerEEVEEPassType scene_enabled_passes = enabled_passes(view_layer);

  /* Go over all possible pass types, check if their possible pass names exist in the viewport
   * compositor needed passes, and if true, mark them as needed. */
  eViewLayerEEVEEPassType viewport_compositor_enabled_passes = eViewLayerEEVEEPassType(0);
  for (const int i : IndexRange(EEVEE_RENDER_PASS_MAX_BIT + 1)) {
    /* Mask by the scene enabled passes, because some pass types like EEVEE_RENDER_PASS_UNUSED_8
     * have no corresponding pass names, so they will assert later. */
    eViewLayerEEVEEPassType pass_type = eViewLayerEEVEEPassType(scene_enabled_passes & (1 << i));
    if (pass_type == 0) {
      continue;
    }

    for (const std::string &pass_name : Film::pass_to_render_pass_names(pass_type, view_layer)) {
      if (viewport_compositor_needed_passes.contains(pass_name)) {
        viewport_compositor_enabled_passes |= pass_type;
      }
    }
  }

  return viewport_compositor_enabled_passes;
}

/* Light passes are stored pre-divided by their matching Color pass, so Color must be enabled
 * whenever Light is (#161352). */
static eViewLayerEEVEEPassType with_light_pass_color_dependencies(eViewLayerEEVEEPassType passes)
{
  if (passes & EEVEE_RENDER_PASS_DIFFUSE_LIGHT) {
    passes |= EEVEE_RENDER_PASS_DIFFUSE_COLOR;
  }
  if (passes & EEVEE_RENDER_PASS_SPECULAR_LIGHT) {
    passes |= EEVEE_RENDER_PASS_SPECULAR_COLOR;
  }
  return passes;
}

void Film::init(const int2 &extent, const rcti *output_rect)
{
  inst_.geometry_lines.reset_accumulation();
  using namespace math;

  Sampling &sampling = inst_.sampling;
  Scene &scene = *inst_.scene;

  if (inst_.is_viewport()) {
    /* Update detection of viewport setting. */
    const View3DShading &shading = inst_.v3d->shading;
    int update = 0;
    update += assign_if_different(ui_render_pass_, eViewLayerEEVEEPassType(shading.render_pass));
    if (ui_render_pass_ == EEVEE_RENDER_PASS_STENCIL_VALUE) {
      if (assign_if_different(ui_stencil_preview_source_, int(shading.stencil_preview_source))) {
        update++;
        /* Do not blend labels from different stages, even during interactive reprojection. */
        discard_history();
      }
    }
    update += assign_if_different(ui_aov_name_, std::string(shading.aov_name));
    if (update) {
      inst_.sampling.reset();
    }
  }

  this->depth = DepthState{0.0f, DRW_STATE_DEPTH_GREATER_EQUAL};

  /* Compute the passes needed by the viewport compositor. */
  viewport_compositor_passes_.clear();
  viewport_compositor_enabled_passes_ = eViewLayerEEVEEPassType(0);
  if (inst_.is_viewport_compositor_used) {
    viewport_compositor_passes_ = bke::compositor::get_used_passes(
        scene, inst_.view_layer, bke::compositor::ExecutionMode::Preview);
    viewport_compositor_enabled_passes_ = get_viewport_compositor_enabled_passes(
        viewport_compositor_passes_, inst_.view_layer);
  }
  const bool pre_fx_requested =
      (inst_.view_layer->eevee.render_passes & EEVEE_RENDER_PASS_PRE_FX) &&
      viewport_compositor_passes_.contains(Instance::pre_fx_pass_name);
  if (assign_if_different(pre_fx_compositor_requested_, pre_fx_requested)) {
    inst_.sampling.reset();
  }

  enabled_categories_ = PassCategory(0);
  init_aovs(viewport_compositor_passes_);
  nr_mask_aov_ = nullptr;
  std::string mask_signature = scene.eevee.dlss5_mask_aov;
  mask_signature += scene.eevee.dlss5_mask_invert ? "!" : ":";
  for (ViewLayerAOV &aov : inst_.view_layer->aovs) {
    mask_signature += std::string(aov.name) + std::to_string(aov.type) + std::to_string(aov.flag);
    if (STREQ(aov.name, scene.eevee.dlss5_mask_aov) && aov.type == AOV_TYPE_VALUE &&
        !(aov.flag & AOV_CONFLICT))
    {
      nr_mask_aov_ = &aov;
    }
  }
  if (assign_if_different(nr_mask_signature_, mask_signature)) {
    discard_history();
    inst_.dlss5.invalidate();
    if (inst_.is_viewport()) {
      sampling.reset();
    }
  }
  if (assign_if_different(native_postfx_outputs_hash_,
                          inst_.native_postfx_outputs.outputs_hash_get()))
  {
    sampling.reset();
  }

  {
    /* Enable passes that need to be rendered. */
    eViewLayerEEVEEPassType needed_passes = eViewLayerEEVEEPassType(0);
    if (inst_.is_viewport()) {
      /* Viewport Case. */
      const eViewLayerEEVEEPassType selected_pass = eViewLayerEEVEEPassType(
          inst_.v3d->shading.render_pass);
      const eViewLayerEEVEEPassType scene_enabled_passes = enabled_passes(inst_.view_layer);
      needed_passes = viewport_compositor_enabled_passes_;
      if (pre_fx_compositor_requested_) {
        needed_passes |= EEVEE_RENDER_PASS_COMBINED;
      }

      if (selected_pass == EEVEE_RENDER_PASS_STENCIL_VALUE) {
        needed_passes |= EEVEE_RENDER_PASS_COMBINED;
      }
      else if (!ELEM(selected_pass,
                     EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT,
                     EEVEE_RENDER_PASS_CRYPTOMATTE_ASSET,
                     EEVEE_RENDER_PASS_CRYPTOMATTE_MATERIAL) ||
               (scene_enabled_passes & selected_pass))
      {
        needed_passes |= selected_pass;
      }

      if (inst_.overlays_enabled() || inst_.gpencil_engine_enabled()) {
        /* Overlays and Grease Pencil needs the depth for correct compositing.
         * Using the render pass ensure we store the center depth. */
        needed_passes |= EEVEE_RENDER_PASS_DEPTH;
      }
    }
    else {
      /* Render Case. */
      needed_passes = enabled_passes(inst_.view_layer);
    }

    if (inst_.filter_materials.uses_scene_normal()) {
      needed_passes |= EEVEE_RENDER_PASS_NORMAL;
    }
    if (inst_.filter_materials.uses_scene_depth()) {
      needed_passes |= EEVEE_RENDER_PASS_DEPTH;
    }
    if (inst_.filter_materials.uses_scene_position()) {
      needed_passes |= EEVEE_RENDER_PASS_POSITION;
    }
    if (inst_.filter_materials.needs_object_mask() ||
        (inst_.filter_materials.uses_cryptomatte_object() &&
         (inst_.view_layer->cryptomatte_flag & VIEW_LAYER_CRYPTOMATTE_OBJECT)))
    {
      needed_passes |= EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT;
    }

    needed_passes = with_light_pass_color_dependencies(needed_passes);

    /* Filter obsolete passes. */
    needed_passes &= ~(EEVEE_RENDER_PASS_UNUSED_8 | EEVEE_RENDER_PASS_UNUSED_14);

    if (!scene.eevee.use_outline) {
      needed_passes &= ~EEVEE_RENDER_PASS_OUTLINE;
    }

    if (scene.r.mode & R_MBLUR) {
      /* Disable motion vector pass if motion blur is enabled. */
      needed_passes &= ~EEVEE_RENDER_PASS_VECTOR;
    }

    if (inst_.is_viewport()) {
      if (assign_if_different(enabled_passes_, needed_passes)) {
        inst_.sampling.reset();
      }
    }
    else {
      enabled_passes_ = needed_passes;
    }
  }
  {
    data_.scaling_factor = 1;
    if (inst_.is_viewport()) {
      data_.scaling_factor = BKE_render_preview_pixel_size(&inst_.scene->r);
    }
    /* Sharpen the LODs (1.5x) to avoid TAA filtering causing over-blur (see #122941). */
    data_.texture_lod_bias = 1.0f / (data_.scaling_factor * 1.5f);
  }
  {
    rcti fallback_rect;
    if (BLI_rcti_is_empty(output_rect)) {
      BLI_rcti_init(&fallback_rect, 0, extent[0], 0, extent[1]);
      output_rect = &fallback_rect;
    }

    display_extent = extent;

    data_.extent = int2(BLI_rcti_size_x(output_rect), BLI_rcti_size_y(output_rect));
    data_.offset = int2(output_rect->xmin, output_rect->ymin);
    data_.extent_inv = 1.0f / float2(data_.extent);
    const bool was_sr = data_.sr_active;
    const float2 old_ratio = data_.sr_render_ratio;
    inst_.dlss_sr.init(data_.extent);
    data_.sr_active = inst_.dlss_sr.active();
    data_.sr_render_ratio = data_.sr_active ?
                                float2(inst_.dlss_sr.input_extent()) / float2(data_.extent) :
                                float2(0.0f);
    if (was_sr != bool(data_.sr_active) || old_ratio != data_.sr_render_ratio) {
      discard_history();
      inst_.dlss5.invalidate();
      if (inst_.is_viewport()) {
        sampling.reset();
      }
    }
    if (data_.sr_active) {
      if (inst_.is_viewport() && data_.scaling_factor > 1) {
        /* SR replaces pixel-size rendering, including its minimum sample count. */
        sampling.init(&scene, 1);
      }
      data_.scaling_factor = 1;
      /* This scales texture gradients, not mip levels. The lower render resolution already
       * increases derivatives; shrink them to retain the native-resolution texture detail. */
      data_.texture_lod_bias = math::reduce_min(data_.sr_render_ratio) / 1.5f;
    }
    data_.render_extent = divide_ceil(data_.extent, int2(data_.scaling_factor));
    if (data_.sr_active) {
      data_.render_extent = inst_.dlss_sr.input_extent();
    }
    data_.overscan = overscan_pixels_get(inst_.camera.overscan(), data_.render_extent);
    data_.render_extent += data_.overscan * 2;

    is_valid_render_extent_ = data_.render_extent.x <= GPU_max_texture_size() &&
                              data_.render_extent.y <= GPU_max_texture_size();
    if (!is_valid_render_extent_) {
      inst_.info_append_i18n(
          "Required render size ({}px) is larger than reported texture size limit ({}px).",
          max_ii(data_.render_extent.x, data_.render_extent.y),
          GPU_max_texture_size());

      data_.extent = int2(4, 4);
      data_.render_extent = int2(4, 4);
      data_.extent_inv = 1.0f / float2(data_.extent);
      data_.offset = int2(0, 0);
      data_.overscan = 0;
    }

    if (inst_.camera.is_panoramic()) {
      /* Reshape into a square so each face's pixel density stays close to the final film.
       * TODO: Remove once per projection face clipping is implemented. */
      int64_t render_pixel_count = data_.render_extent.x * int64_t(data_.render_extent.y);
      render_extent_shading_view_ = int2(ceilf(sqrtf(float(render_pixel_count))));
    }
    else {
      render_extent_shading_view_ = data_.render_extent;
    }

    data_.filter_radius = clamp_f(scene.r.gauss, 0.0f, 100.0f);
    if (sampling.sample_count() == 1) {
      /* Disable filtering if sample count is 1. */
      data_.filter_radius = 0.0f;
    }
    if (data_.scaling_factor > 1) {
      /* Fixes issue when using scaling factor and no filtering.
       * Without this, the filter becomes a dirac and samples gets only the fallback weight.
       * This results in a box blur instead of no filtering. */
      data_.filter_radius = math::max(data_.filter_radius, 0.0001f);
    }
    if (inst_.camera.is_panoramic()) {
      /* Avoid div by zero in the panoramic filter weights. */
      data_.filter_radius = math::max(data_.filter_radius, 0.0001f);
    }

    data_.cryptomatte_samples_len = inst_.view_layer->cryptomatte_levels;

    data_.background_opacity = (scene.r.alphamode == R_ALPHAPREMUL) ? 0.0f : 1.0f;
    if (inst_.is_viewport() && false /* TODO(fclem): StudioLight */) {
      data_.background_opacity = inst_.v3d->shading.studiolight_background;
    }

    const eViewLayerEEVEEPassType data_passes = EEVEE_RENDER_PASS_DEPTH |
                                                EEVEE_RENDER_PASS_NORMAL |
                                                EEVEE_RENDER_PASS_POSITION |
                                                EEVEE_RENDER_PASS_VECTOR;
    const eViewLayerEEVEEPassType color_passes_1 = EEVEE_RENDER_PASS_DIFFUSE_LIGHT |
                                                   EEVEE_RENDER_PASS_DIFFUSE_COLOR |
                                                   EEVEE_RENDER_PASS_SPECULAR_LIGHT |
                                                   EEVEE_RENDER_PASS_SPECULAR_COLOR;
    const eViewLayerEEVEEPassType color_passes_2 = EEVEE_RENDER_PASS_VOLUME_LIGHT |
                                                   EEVEE_RENDER_PASS_EMIT |
                                                   EEVEE_RENDER_PASS_ENVIRONMENT |
                                                   EEVEE_RENDER_PASS_MIST |
                                                   EEVEE_RENDER_PASS_SHADOW | EEVEE_RENDER_PASS_AO;
    const eViewLayerEEVEEPassType color_passes_3 = EEVEE_RENDER_PASS_TRANSPARENT;
    const eViewLayerEEVEEPassType denoising_passes = EEVEE_RENDER_PASS_DENOISING_DEPTH |
                                                     EEVEE_RENDER_PASS_DENOISING_NORMAL |
                                                     EEVEE_RENDER_PASS_DENOISING_ROUGHNESS |
                                                     EEVEE_RENDER_PASS_DENOISING_DIFFUSE_ALBEDO |
                                                     EEVEE_RENDER_PASS_DENOISING_SPECULAR_ALBEDO;
    const eViewLayerEEVEEPassType cryptomatte_passes = EEVEE_RENDER_PASS_CRYPTOMATTE_ASSET |
                                                       EEVEE_RENDER_PASS_CRYPTOMATTE_MATERIAL |
                                                       EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT;

    data_.exposure_scale = pow2f(scene.view_settings.exposure);
    if (enabled_passes_ & data_passes) {
      enabled_categories_ |= PASS_CATEGORY_DATA;
    }
    if (enabled_passes_ & color_passes_1) {
      enabled_categories_ |= PASS_CATEGORY_COLOR_1;
    }
    if (enabled_passes_ & color_passes_2) {
      enabled_categories_ |= PASS_CATEGORY_COLOR_2;
    }
    if (enabled_passes_ & color_passes_3) {
      enabled_categories_ |= PASS_CATEGORY_COLOR_3;
    }
    if (enabled_passes_ & cryptomatte_passes) {
      enabled_categories_ |= PASS_CATEGORY_CRYPTOMATTE;
    }
    if (enabled_passes_ & denoising_passes) {
      enabled_categories_ |= PASS_CATEGORY_DENOISE;
    }
  }
  {
    /* Set pass offsets. */

    data_.display_id = aovs_info.display_id;
    data_.display_storage_type = aovs_info.display_is_value ? PASS_STORAGE_VALUE :
                                                              PASS_STORAGE_COLOR;

    /* Combined is in a separate buffer. */
    data_.combined_id = (enabled_passes_ & EEVEE_RENDER_PASS_COMBINED) ? 0 : -1;
    /* Depth is in a separate buffer. */
    data_.depth_id = (enabled_passes_ & EEVEE_RENDER_PASS_DEPTH) ? 0 : -1;
    if (inst_.is_viewport() && inst_.v3d->shading.render_pass == EEVEE_RENDER_PASS_DEPTH) {
      data_.display_id = data_.depth_id;
      data_.display_storage_type = PASS_STORAGE_DEPTH;
    }

    data_.color_len = 0;
    data_.value_len = 0;

    int cryptomatte_id = 0;
    auto pass_index_get = [&](eViewLayerEEVEEPassType pass_type) {
      ePassStorageType storage_type = pass_storage_type(pass_type);
      int index = -1;
      if (enabled_passes_ & pass_type) {
        if (storage_type == PASS_STORAGE_COLOR) {
          index = data_.color_len++;
        }
        else if (storage_type == PASS_STORAGE_VALUE) {
          index = data_.value_len++;
        }
        else if (storage_type == PASS_STORAGE_CRYPTOMATTE) {
          index = cryptomatte_id;
          cryptomatte_id += divide_ceil_u(data_.cryptomatte_samples_len, 2u);
        }
        else if (storage_type == PASS_STORAGE_DENOISING_DEPTH) {
          index = 0;
        }

        if (inst_.is_viewport() && inst_.v3d->shading.render_pass == pass_type) {
          data_.display_id = index;
          data_.display_storage_type = storage_type;
        }
      }
      return index;
    };

    data_.mist_id = pass_index_get(EEVEE_RENDER_PASS_MIST);
    data_.normal_id = pass_index_get(EEVEE_RENDER_PASS_NORMAL);
    data_.position_id = pass_index_get(EEVEE_RENDER_PASS_POSITION);
    data_.vector_id = pass_index_get(EEVEE_RENDER_PASS_VECTOR);
    data_.diffuse_light_id = pass_index_get(EEVEE_RENDER_PASS_DIFFUSE_LIGHT);
    data_.diffuse_color_id = pass_index_get(EEVEE_RENDER_PASS_DIFFUSE_COLOR);
    data_.specular_light_id = pass_index_get(EEVEE_RENDER_PASS_SPECULAR_LIGHT);
    data_.specular_color_id = pass_index_get(EEVEE_RENDER_PASS_SPECULAR_COLOR);
    data_.volume_light_id = pass_index_get(EEVEE_RENDER_PASS_VOLUME_LIGHT);
    data_.emission_id = pass_index_get(EEVEE_RENDER_PASS_EMIT);
    data_.environment_id = pass_index_get(EEVEE_RENDER_PASS_ENVIRONMENT);
    data_.shadow_id = pass_index_get(EEVEE_RENDER_PASS_SHADOW);
    data_.ambient_occlusion_id = pass_index_get(EEVEE_RENDER_PASS_AO);
    data_.transparent_id = pass_index_get(EEVEE_RENDER_PASS_TRANSPARENT);
    outline_id_ = pass_index_get(EEVEE_RENDER_PASS_OUTLINE);

    data_.denoising_depth_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_DEPTH);
    data_.denoising_normal_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_NORMAL);
    data_.denoising_roughness_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_ROUGHNESS);
    data_.denoising_diffuse_albedo_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_DIFFUSE_ALBEDO);
    data_.denoising_specular_albedo_id = pass_index_get(
        EEVEE_RENDER_PASS_DENOISING_SPECULAR_ALBEDO);

    data_.aov_color_id = data_.color_len;
    data_.aov_value_id = data_.value_len;

    if (inst_.is_viewport() && inst_.v3d->shading.render_pass == EEVEE_RENDER_PASS_AOV &&
        aovs_info.display_id >= 0)
    {
      data_.display_id = aovs_info.display_id +
                         (aovs_info.display_is_value ? data_.aov_value_id : data_.aov_color_id);
      data_.display_storage_type = aovs_info.display_is_value ? PASS_STORAGE_VALUE :
                                                                PASS_STORAGE_COLOR;
    }

    /* Material and filter nodes sample the current RenderBuffers, not Film history.
     * Keep the raw AOV slots intact even when Combined needs no accumulated layers. */
    const bool accumulate_aovs = !inst_.is_viewport() ||
                                 inst_.v3d->shading.render_pass != EEVEE_RENDER_PASS_COMBINED ||
                                 inst_.is_viewport_compositor_used || nr_mask_aov_ ||
                                 data_.sr_active;
    data_.aov_color_len = accumulate_aovs ? aovs_info.color_len : 0;
    data_.aov_value_len = accumulate_aovs ? aovs_info.value_len : 0;

    data_.color_len += data_.aov_color_len;
    data_.value_len += data_.aov_value_len;

    data_.native_postfx_color_id = data_.color_len;
    data_.native_postfx_value_id = data_.value_len;
    data_.native_postfx_color_len = inst_.native_postfx_outputs.color_len_get();
    data_.native_postfx_value_len = inst_.native_postfx_outputs.value_len_get();
    if (data_.native_postfx_color_len > 0 || data_.native_postfx_value_len > 0) {
      enabled_categories_ |= PASS_CATEGORY_NATIVE_POSTFX;
    }
    data_.color_len += data_.native_postfx_color_len;
    data_.value_len += data_.native_postfx_value_len;

    /* Decide from immutable frame settings, not last frame's effect-module state. */
    const blender::Camera *camera_data = inst_.camera_eval_object &&
                                                 inst_.camera_eval_object->type == OB_CAMERA ?
                                             reinterpret_cast<const blender::Camera *>(
                                                 inst_.camera_eval_object->data) :
                                             nullptr;
    const bool camera_dof = camera_data && (camera_data->dof.flag & CAM_DOF_ENABLED);
    const bool motion_fx = inst_.motion_blur.is_requested();
    const bool later_filters =
        inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_DEPTH_OF_FIELD) ||
        inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE);
    const bool nr_requested = scene.eevee.dlss5_mode == SCE_EEVEE_DLSSNR &&
                              scene.eevee.dlss5_intensity != 0.0f;
    /* Line composition occurs after Film. Keep a stage layer when lines are
     * requested so Pre-FX includes their raw samples, without camera effects.
     * Do not inspect the line module's state from the previous frame here. */
    const bool geometry_lines_requested = scene.eevee.use_geometry_lines &&
                                          scene.eevee.geometry_line_tree &&
                                          !inst_.view_layer->eevee.geometry_lines_disabled;
    const bool alias = (enabled_passes_ & EEVEE_RENDER_PASS_PRE_FX) && !camera_dof && !motion_fx &&
                       !later_filters && !data_.sr_active && !nr_requested &&
                       !geometry_lines_requested && !inst_.is_dlss_guide_render &&
                       (!inst_.is_viewport() ||
                        ui_render_pass_ != EEVEE_RENDER_PASS_STENCIL_VALUE);
    if (assign_if_different(pre_fx_alias_combined_, alias)) {
      sampling.reset();
    }
    data_.pre_fx_id = -1;
    if ((enabled_passes_ & EEVEE_RENDER_PASS_PRE_FX) && !pre_fx_alias_combined_ &&
        !inst_.is_dlss_guide_render)
    {
      data_.pre_fx_id = data_.color_len++;
      enabled_categories_ |= PASS_CATEGORY_PRE_FX;
    }

    data_.cryptomatte_object_id = pass_index_get(EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT);
    data_.cryptomatte_asset_id = pass_index_get(EEVEE_RENDER_PASS_CRYPTOMATTE_ASSET);
    data_.cryptomatte_material_id = pass_index_get(EEVEE_RENDER_PASS_CRYPTOMATTE_MATERIAL);
  }
  /* Guides use Film metadata for camera/material setup, but never accumulate an image. */
  if (inst_.is_dlss_guide_render) {
    return;
  }
  update_accumulation_policy();
  {
    int2 weight_extent = (data_.sr_active || inst_.camera.is_panoramic() ||
                          (data_.scaling_factor > 1)) ?
                             data_.extent :
                             int2(1);

    gpu::TextureFormat color_format = gpu::TextureFormat::SFLOAT_16_16_16_16;
    gpu::TextureFormat float_format = gpu::TextureFormat::SFLOAT_16;
    gpu::TextureFormat weight_format = gpu::TextureFormat::SFLOAT_32;
    gpu::TextureFormat depth_format = gpu::TextureFormat::SFLOAT_32;
    gpu::TextureFormat cryptomatte_format = gpu::TextureFormat::SFLOAT_32_32_32_32;

    int reset = 0;
    reset += depth_tx_.ensure_2d(depth_format, data_.extent);
    reset += combined_tx_.current().ensure_2d(color_format, data_.extent);
    reset += combined_tx_.next().ensure_2d(color_format, data_.extent);
    if (pt_linear_fp32_) {
      reset += combined_linear_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32, data_.extent);
    }
    else {
      combined_linear_tx_.free();
    }
    reset += combined_output_tx_.ensure_2d(color_format, data_.extent);
    reset += dummy_outline_tx_.ensure_2d(color_format, int2(1));
    if (!pre_fx_needs_capture()) {
      pre_fx_input_tx_.free();
    }
    /* Two layers, one for nearest sample weight and one for weight accumulation. */
    reset += weight_tx_.current().ensure_2d_array(weight_format, weight_extent, 2);
    reset += weight_tx_.next().ensure_2d_array(weight_format, weight_extent, 2);
    reset += color_accum_tx_.ensure_2d_array(color_format,
                                             (data_.color_len > 0) ? data_.extent : int2(1),
                                             (data_.color_len > 0) ? data_.color_len : 1);
    reset += value_accum_tx_.ensure_2d_array(float_format,
                                             (data_.value_len > 0) ? data_.extent : int2(1),
                                             (data_.value_len > 0) ? data_.value_len : 1);
    /* Divided by two as two cryptomatte samples fit in pixel (RG, BA). */
    int cryptomatte_array_len = cryptomatte_layer_len_get() *
                                divide_ceil_u(data_.cryptomatte_samples_len, 2u);
    reset += cryptomatte_tx_.ensure_2d_array(cryptomatte_format,
                                             (cryptomatte_array_len > 0) ? data_.extent : int2(1),
                                             (cryptomatte_array_len > 0) ? cryptomatte_array_len :
                                                                           1);
    reset += denoising_depth_tx_.ensure_2d(
        depth_format,
        (enabled_passes_ & EEVEE_RENDER_PASS_DENOISING_DEPTH) ? data_.extent : int2(1));

    if (reset > 0) {
      discard_history();
      use_reprojection_ = false;

      /* Avoid NaN in uninitialized texture memory making history blending dangerous. */
      color_accum_tx_.clear(float4(0.0f));
      value_accum_tx_.clear(float4(0.0f));
      combined_tx_.current().clear(float4(0.0f));
      if (pt_linear_fp32_) {
        combined_linear_tx_.clear(float4(0.0f));
      }
      combined_output_tx_.clear(float4(0.0f));
      dummy_outline_tx_.clear(float4(0.0f));
      weight_tx_.current().clear(float4(0.0f));
      depth_tx_.clear(float4(0.0f));
      cryptomatte_tx_.clear(float4(0.0f));
      denoising_depth_tx_.clear(float4(0.0f));
    }
  }
}

void Film::update_accumulation_policy()
{
  const bool pt_reproject = inst_.is_viewport() && !inst_.is_image_render &&
                            inst_.path_tracing.realtime_1spp() &&
                            (inst_.scene->eevee.flag & SCE_EEVEE_TAA_REPROJECTION) != 0;
  use_reprojection_ = (inst_.sampling.interactive_mode() || pt_reproject) &&
                      !inst_.camera.is_panoramic();

  if (inst_.is_viewport()) {
    /* Bypass history for scene-content updates even during interactive reprojection. */
    if (inst_.discard_viewport_history()) {
      use_reprojection_ = false;
      discard_history();
    }
    /* Just bypass the reprojection and reset the accumulation. */
    else if (!use_reprojection_ && inst_.sampling.is_reset()) {
      use_reprojection_ = false;
      discard_history();
    }
  }

  const bool is_pt = inst_.path_tracing.enabled();
  const bool pt_debug = inst_.path_tracing.debug_view_active() ||
                        inst_.path_tracing.validation_overlay_active();
  if (pt_debug) {
    accumulation_mode_ = FILM_ACCUM_CURRENT_SAMPLE;
  }
  else if (use_reprojection_) {
    accumulation_mode_ = FILM_ACCUM_TEMPORAL_REPROJECTION;
  }
  else if (is_pt && !inst_.is_image_render && inst_.path_tracing.realtime_1spp()) {
    accumulation_mode_ = FILM_ACCUM_CURRENT_SAMPLE;
  }
  else if (is_pt) {
    accumulation_mode_ = FILM_ACCUM_LINEAR;
  }
  else {
    accumulation_mode_ = FILM_ACCUM_RASTER;
  }

  pt_linear_fp32_ = is_pt && !data_.sr_active &&
                    ELEM(accumulation_mode_, FILM_ACCUM_LINEAR, FILM_ACCUM_CURRENT_SAMPLE);

  if (prev_accumulation_mode_ != accumulation_mode_) {
    /* Never inherit Karis/TAA history into linear PT accumulation or vice versa. */
    discard_history();
    prev_accumulation_mode_ = accumulation_mode_;
  }
  data_.accumulation_mode = uint32_t(accumulation_mode_);
}

void Film::sync_passes()
{
  if (pt_linear_fp32_) {
    if (combined_linear_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32, data_.extent)) {
      combined_linear_tx_.clear(float4(0.0f));
      discard_history();
    }
  }
  else {
    combined_linear_tx_.free();
  }
  /* We use a fragment shader for viewport because we need to output the depth.
   *
   * Compute shader is also used to work around Metal/Intel iGPU issues concerning
   * read write support for array textures. In this case the copy_ps_ is used to
   * copy the right color/value to the framebuffer.
   *
   * It is also disabled for Windows on ARM as certain GPU/Driver combinations will cause a driver
   * compiler crash. There is no way to detect up front when this is the case.
   *
   * See #153463
   */
  /* The fragment shader path below is only safe to call once per frame, so force the
   * compute path for panoramic to avoid a race between accumulate calls. */
  use_compute_ = pt_linear_fp32_ || !inst_.is_viewport() || inst_.camera.is_panoramic() ||
                 GPU_type_matches(GPU_DEVICE_INTEL, GPU_OS_MAC, GPU_DRIVER_ANY) ||
                 GPU_type_matches_ex(
                     GPU_DEVICE_QUALCOMM, GPU_OS_WIN, GPU_DRIVER_ANY, GPU_BACKEND_VULKAN);

  eShaderType shader = inst_.camera.is_panoramic() ?
                           (pt_linear_fp32_ ? FILM_COMP_LINEAR_PANORAMIC : FILM_COMP_PANORAMIC) :
                           (use_compute_ ? (pt_linear_fp32_ ? FILM_COMP_LINEAR : FILM_COMP) :
                                           FILM_FRAG);

  /* TODO(fclem): Shader variation for scaled resolution. */

  gpu::Shader *sh = inst_.shaders.static_shader_get(shader);
  accumulate_ps_.init();
  init_pass(accumulate_ps_, sh);
  /* Sync with rendering passes. */
  accumulate_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  if (use_compute_) {
    accumulate_ps_.dispatch(int3(math::divide_ceil(data_.extent, int2(FILM_GROUP_SIZE)), 1));
  }
  else {
    accumulate_ps_.push_constant("display_only", &display_only_);
    accumulate_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  copy_ps_.init();
  if (use_compute_ && inst_.is_viewport()) {
    init_pass(copy_ps_, inst_.shaders.static_shader_get(FILM_COPY));
    copy_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    copy_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
}

void Film::sync()
{
  if (inst_.is_dlss_guide_render) {
    return;
  }
  update_accumulation_policy();
  pre_fx_sample_tx_ = dummy_outline_tx_.gpu_texture();
  nr_mask_id_ = -1;
  if (nr_mask_aov_) {
    const uint hash = BLI_hash_string(nr_mask_aov_->name);
    for (int i = 0; i < aovs_info.value_len; i++) {
      const int slot = aovs_info.color_len + i;
      if (aovs_info.hash[slot / 4][slot % 4] == hash) {
        nr_mask_id_ = data_.aov_value_id + i;
        break;
      }
    }
  }
  sync_passes();

  const int cryptomatte_layer_count = cryptomatte_layer_len_get();
  const bool is_cryptomatte_pass_enabled = cryptomatte_layer_count > 0;
  const bool do_cryptomatte_sorting = !inst_.is_viewport() || inst_.is_viewport_compositor_used;
  cryptomatte_post_ps_.init();
  if (is_cryptomatte_pass_enabled && do_cryptomatte_sorting) {
    cryptomatte_post_ps_.state_set(DRW_STATE_NO_DRAW);
    cryptomatte_post_ps_.shader_set(inst_.shaders.static_shader_get(FILM_CRYPTOMATTE_POST));
    cryptomatte_post_ps_.bind_image("cryptomatte_img", &cryptomatte_tx_);
    cryptomatte_post_ps_.bind_resources(inst_.uniform_data);
    cryptomatte_post_ps_.push_constant("cryptomatte_layer_len", cryptomatte_layer_count);
    cryptomatte_post_ps_.push_constant("cryptomatte_samples_per_layer",
                                       inst_.view_layer->cryptomatte_levels);
    int2 dispatch_size = math::divide_ceil(int2(cryptomatte_tx_.size()), int2(FILM_GROUP_SIZE));
    cryptomatte_post_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
    cryptomatte_post_ps_.dispatch(int3(UNPACK2(dispatch_size), 1));
  }
}

void Film::init_pass(PassSimple &pass, gpu::Shader *sh)
{
  GPUSamplerState filter = {GPU_SAMPLER_FILTERING_LINEAR};
  RenderBuffers &rbuffers = inst_.render_buffers;
  VelocityModule &velocity = inst_.velocity;

  pass.specialize_constant(sh, "enabled_categories", uint(enabled_categories_));
  pass.specialize_constant(sh, "samples_len", &data_.samples_len);
  pass.specialize_constant(sh, "use_reprojection", &use_reprojection_);
  pass.specialize_constant(sh, "scaling_factor", data_.scaling_factor);
  pass.specialize_constant(sh, "combined_id", &data_.combined_id);
  pass.specialize_constant(sh, "display_id", &data_.display_id);
  pass.specialize_constant(sh, "normal_id", &data_.normal_id);
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_ALWAYS);
  pass.shader_set(sh);
  /* For viewport, only previous motion is supported.
   * Still bind previous step to avoid undefined behavior. */
  eVelocityStep step_next = inst_.is_viewport() ? STEP_PREVIOUS : STEP_NEXT;

  pass.bind_resources(inst_.uniform_data);
  pass.bind_ubo("camera_prev", &(*velocity.camera_steps[STEP_PREVIOUS]));
  pass.bind_ubo("camera_curr", &(*velocity.camera_steps[STEP_CURRENT]));
  pass.bind_ubo("camera_next", &(*velocity.camera_steps[step_next]));
  pass.bind_texture("depth_tx", &rbuffers.depth_tx);
  pass.bind_texture("combined_tx", &combined_final_tx_, filter);
  pass.bind_texture("vector_tx", &rbuffers.vector_tx);
  auto &motion = rbuffers.extension_motion;
  pass.bind_texture("extension_tx", &motion.input);
  pass.bind_texture("extension_prev_tx", &motion.history);
  pass.push_constant("extension_origin", &motion.origin, 1);
  pass.push_constant("extension_prev_origin", &motion.history_origin, 1);
  pass.bind_texture("rp_color_tx", &rbuffers.rp_color_tx);
  pass.bind_texture("pre_fx_tx", &pre_fx_sample_tx_);
  pass.bind_texture("rp_value_tx", &rbuffers.rp_value_tx);
  pass.bind_texture("cryptomatte_tx", &rbuffers.cryptomatte_tx);
  pass.bind_texture("in_combined_tx", &history_display_tx_, filter);
  pass.bind_texture("outline_resolved_tx", &outline_resolved_input_tx_);
  pass.push_constant("outline_id", &outline_id_, 1);
  pass.push_constant("use_outline_in_combined", &use_outline_in_combined_, 1);
  pass.push_constant("has_outline_input", &has_outline_input_, 1);
  pass.push_constant("nr_mask_id", &nr_mask_id_, 1);
  pass.push_constant("sr_offline", inst_.is_image_render);
  /* NOTE(@fclem): 16 is the max number of sampled texture in many implementations.
   * If we need more, we need to pack more of the similar passes in the same textures as arrays or
   * use image binding instead. */
  pass.bind_texture("in_weight_tx", &weight_tx_.current());
  pass.bind_image("out_weight_img", &weight_tx_.next());
  if (pt_linear_fp32_) {
    pass.bind_image("out_combined_img", &combined_linear_tx_);
  }
  else {
    pass.bind_image("out_combined_img", &combined_tx_.next());
  }
  pass.bind_image("depth_img", &depth_tx_);
  pass.bind_image("color_accum_img", &color_accum_tx_);
  pass.bind_image("value_accum_img", &value_accum_tx_);
  pass.bind_image("cryptomatte_img", &cryptomatte_tx_);
  pass.bind_image("combined_output_img", &combined_output_tx_);
  pass.bind_image("denoising_depth_img", &denoising_depth_tx_);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.sampling);
}

void Film::end_sync()
{
  if (inst_.is_dlss_guide_render) {
    /* Render Texture captures can still bind AOV metadata while producing guide dependencies. */
    aovs_info.push_update();
    return;
  }
  /* Keep accumulation policy and pass bindings consistent with sync() even if
   * sampling/viewport reset changed during end_sync(). */
  const bool prev_pt_linear_fp32 = pt_linear_fp32_;
  update_accumulation_policy();
  if (pt_linear_fp32_ != prev_pt_linear_fp32) {
    sync_passes();
  }

  aovs_info.push_update();

  sync_mist();

  /* Update sample table length for specialization warm up.
   * Otherwise, we will warm a specialization that is not actually used.
   * We still need to update it once per sample afterward. */
  update_sample_table();

  sample_jitter_frozen_ = false;
  inst_.manager->warm_shader_specialization(accumulate_ps_);
  inst_.manager->warm_shader_specialization(copy_ps_);
  inst_.manager->warm_shader_specialization(cryptomatte_post_ps_);
}

static bool use_trace_jitter(const Instance &inst)
{
  const PathTracingModule &pt = inst.path_tracing;
  if (pt.realtime_1spp() || pt.sequence_render_active()) {
    return true;
  }
  if (!pt.use_reconstruction()) {
    return false;
  }
  /* At native resolution, offline multisampling owns coverage, emission and AOVs. Switching
   * denoisers must preserve the film's filter and sample positions for those raster layers. */
  const int2 extent = inst.film.render_extent_get();
  return inst.is_viewport() || inst.sampling.sample_count() == 1 ||
         pt.trace_extent_get(extent) != extent;
}

/* OIDN3 reconstructs in linear HDR space onto display pixel centers with natural ~1px AA.
 * Bypass Film's spatial filter for OIDN3 so combined_tx is accumulated 1:1 without double-blur,
 * while keeping DLSS-RR on Film's linear Blackman-Harris filter (matching Cycles's pixel filter
 * and avoiding DLSS-RR's perceptual dark-edge halos) and preserving exact raster filtering for
 * transparent film and NPR/split passes. */
static bool use_direct_pt_reconstruction(const Instance &inst)
{
  return inst.path_tracing.use_direct_reconstruction();
}

float2 Film::freeze_sample_jitter()
{
  sample_jitter_frozen_ = false;
  frozen_sample_jitter_ = pixel_jitter_get();
  sample_jitter_frozen_ = true;
  return frozen_sample_jitter_;
}

void Film::clear_frozen_sample_jitter()
{
  sample_jitter_frozen_ = false;
}

float2 Film::pixel_jitter_get() const
{
  if (sample_jitter_frozen_) {
    return frozen_sample_jitter_;
  }
  if (use_trace_jitter(inst_)) {
    return inst_.path_tracing.trace_jitter_get();
  }
  if (inst_.sequence.screen_sequence_active() && !inst_.camera.is_panoramic() &&
      !data_.sr_active && data_.scaling_factor == 1 &&
      !inst_.sampling.use_custom_pixel_jitter_sample())
  {
    const int count = int(inst_.sampling.kept_sample_count());
    const int index = int(inst_.sampling.sample_index()) - int(inst_.sampling.discard_count()) - 1;
    const int per_step = int(inst_.sampling.samples_per_shutter_step());
    if (count > 1 && index >= 0 && index < count) {
      return SequenceRenderModule::balanced_jitter_get(index, count, per_step, true, true);
    }
    if (count == 1) {
      return SequenceRenderModule::balanced_jitter_get(
          int(inst_.sampling.rng_sample_index() % 8), 8, 1, true, true);
    }
  }
  if (data_.sr_active) {
    return inst_.sampling.rng_2d_get(SAMPLING_FILTER_U) - 0.5f;
  }
  const bool has_time_dependent_shading = inst_.materials.has_time_dependent_materials() ||
                                          inst_.world.uses_scene_time() ||
                                          inst_.filter_materials.uses_scene_time() ||
                                          inst_.lights.has_time_dependent_light_shaders();
  if (inst_.is_viewport() && (inst_.discard_viewport_history() || has_time_dependent_shading) &&
      inst_.sampling.interactive_mode() && !inst_.sampling.use_custom_pixel_jitter_sample())
  {
    /* Without reprojection history, sub-pixel jitter is exposed as whole-image motion. Keep the
     * jitter deterministic for time-dependent shading too: an extra redraw of the same timeline
     * frame can temporarily re-enable history while playback is still invalidating it. */
    return float2(0.0f);
  }

  float2 jitter = inst_.sampling.rng_2d_get(SAMPLING_FILTER_U);

  if (!use_box_filter && data_.filter_radius < M_SQRT1_2 && !inst_.camera.is_panoramic() &&
      !inst_.sampling.use_custom_pixel_jitter_sample())
  {
    /* For filter size less than a pixel, change sampling strategy and use a uniform disk
     * distribution covering the filter shape. This avoids putting samples in areas without any
     * weights. */
    /* TODO(fclem): Importance sampling could be a better option here. */
    /* NOTE: We bias the disk to encompass most of the energy of the filter to avoid energy issues
     * with motion blur at low sample. */
    const float bias = 0.5f;
    jitter = Sampling::sample_disk(jitter) * bias * data_.filter_radius;
  }
  else {
    /* Jitter the size of a whole pixel. [-0.5..0.5] */
    jitter -= 0.5f;
  }

  if (data_.scaling_factor > 1) {
    /* In this case, the jitter sequence is the same for the number of film pixel a render pixel
     * covers. This allows to add a manual offset to the different film pixels to ensure they get
     * appropriate coverage instead of waiting that random sampling covers all the area. This
     * ensures a much faster convergence. */
    const int scale = data_.scaling_factor;
    const int render_pixel_per_final_pixel = square_i(scale);
    /* TODO(fclem): Random in Z-order curve. */
    /* Works great for the scaling factor we have. */
    int prime = (render_pixel_per_final_pixel / 2) - 1;
    /* For now just randomize in scan-lines using a prime number. */
    uint64_t index = (inst_.sampling.sample_index() * prime) % render_pixel_per_final_pixel;
    int2 pixel_co = int2(index % scale, index / scale);
    /* The jitter is applied on render target pixels. Make it proportional to film pixel. */
    jitter /= float(scale);
    /* Offset from the render pixel center to the center of film pixel. */
    jitter += ((float2(pixel_co) + 0.5f) / scale) - 0.5f;
  }
  return jitter;
}

eViewLayerEEVEEPassType Film::enabled_passes_get() const
{
  if (inst_.is_dlss_guide_render || data_.sr_active ||
      inst_.sequence.motion_requirement() != MotionRequirement::None ||
      (inst_.is_viewport() && use_reprojection_))
  {
    /* Enable motion vector rendering but not the accumulation buffer. */
    return enabled_passes_ | EEVEE_RENDER_PASS_VECTOR;
  }
  return enabled_passes_;
}

eViewLayerEEVEEPassType Film::render_buffer_passes_get() const
{
  return enabled_passes_get() | inst_.native_postfx_outputs.required_passes_get() |
         eViewLayerEEVEEPassType(inst_.filter_materials.channels.read);
}

int Film::cryptomatte_layer_len_get() const
{
  int result = 0;
  result += data_.cryptomatte_object_id == -1 ? 0 : 1;
  result += data_.cryptomatte_asset_id == -1 ? 0 : 1;
  result += data_.cryptomatte_material_id == -1 ? 0 : 1;
  return result;
}

void Film::update_sample_table()
{
  /* PT uses a trace-resolution sequence. The final gather must match the projection that
   * produced the plate, its coverage and the NPR layers, including fractional trace scales. */
  data_.subpixel_offset = pixel_jitter_get();

  int filter_radius_ceil = ceilf(data_.filter_radius);
  float filter_radius_sqr = square_f(data_.filter_radius);

  /* Reset */
  for (FilmSample &sample : data_.samples) {
    sample.texel = int2(0, 0);
    sample.weight = 0.0f;
  }

  data_.samples_len = 0;
  if (inst_.camera.is_panoramic()) {
    /* Samples are jittered and weighted on the GPU (see `panoramic_sample_get`). */
    data_.samples_len = FILM_PANORAMIC_SAMPLE_LEN;
  }
  else if (data_.sr_active) {
    /* Fractional SR ratios need per-output-pixel bilinear weights on the GPU. */
    data_.samples_len = 4;
    data_.samples_weight_total = 1.0f;
  }
  else if (data_.scaling_factor > 1) {
    /* For this case there might be no valid samples for some pixels.
     * Still visit all four neighbors to have the best weight available.
     * Note that weight is computed on the GPU as it is different for each sample. */
    /* TODO(fclem): Make it work for filters larger than then scaling_factor. */
    for (int y = 0; y <= 1; y++) {
      for (int x = 0; x <= 1; x++) {
        FilmSample &sample = data_.samples[data_.samples_len];
        sample.texel = int2(x, y);
        sample.weight = -1.0f; /* Computed on GPU. */
        data_.samples_len++;
      }
    }
    data_.samples_weight_total = -1.0f; /* Computed on GPU. */
  }
  else if (use_direct_pt_reconstruction(inst_)) {
    /* Reconstructed OIDN3 plates are already centered on display pixels in linear HDR. */
    data_.samples[0].texel = int2(0, 0);
    data_.samples[0].weight = 1.0f;
    data_.samples_weight_total = 1.0f;
    data_.samples_len = 1;
  }
  else if ((use_trace_jitter(inst_) &&
            (inst_.is_viewport() || inst_.sampling.kept_sample_count() < 4 ||
             inst_.path_tracing.realtime_1spp() || data_.filter_radius < 0.01f)) ||
           inst_.sequence.screen_sequence_taa_active())
  {
    const float2 offset = data_.subpixel_offset;
    const int2 base = int2(math::floor(offset));
    const float2 f = offset - float2(base);
    for (int i = 0; i < 4; i++) {
      FilmSample &sample = data_.samples[i];
      sample.texel = base + int2(i & 1, i >> 1);
      sample.weight = ((i & 1) ? f.x : 1.0f - f.x) * ((i & 2) ? f.y : 1.0f - f.y);
    }
    const int nearest = int(f.x > 0.5f) + 2 * int(f.y > 0.5f);
    std::swap(data_.samples[0], data_.samples[nearest]);
    data_.samples_weight_total = 1.0f;
    data_.samples_len = 4;
  }
  else if (use_box_filter || data_.filter_radius < 0.01f) {
    /* Disable gather filtering. */
    data_.samples[0].texel = int2(0, 0);
    data_.samples[0].weight = 1.0f;
    data_.samples_weight_total = 1.0f;
    data_.samples_len = 1;
  }
  /* NOTE: Threshold determined by hand until we don't hit the assert below. */
  else if (data_.filter_radius < 2.20f) {
    /* Small filter Size. */
    int closest_index = 0;
    float closest_distance = FLT_MAX;
    data_.samples_weight_total = 0.0f;
    /* TODO(fclem): For optimization, could try Z-tile ordering. */
    for (int y = -filter_radius_ceil; y <= filter_radius_ceil; y++) {
      for (int x = -filter_radius_ceil; x <= filter_radius_ceil; x++) {
        float2 pixel_offset = float2(x, y) - data_.subpixel_offset;
        float distance_sqr = math::length_squared(pixel_offset);
        if (distance_sqr < filter_radius_sqr) {
          if (data_.samples_len >= FILM_PRECOMP_SAMPLE_MAX) {
            BLI_assert_msg(0, "Precomputed sample table is too small.");
            break;
          }
          FilmSample &sample = data_.samples[data_.samples_len];
          sample.texel = int2(x, y);
          sample.weight = film_filter_weight(data_.filter_radius, distance_sqr);
          data_.samples_weight_total += sample.weight;

          if (distance_sqr < closest_distance) {
            closest_distance = distance_sqr;
            closest_index = data_.samples_len;
          }
          data_.samples_len++;
        }
      }
    }
    /* Put the closest one in first position. */
    if (closest_index != 0) {
      std::swap(data_.samples[closest_index], data_.samples[0]);
    }
    /* Guard against tiny filter_radius (e.g. 0.1 with RGSS4 offsets at 0.395 px) leaving zero
     * taps inside the disk, which would zero out Combined and divide by zero in other passes. */
    if (data_.samples_len == 0 || data_.samples_weight_total <= 1e-8f) {
      const float2 offset = data_.subpixel_offset;
      const int2 base = int2(math::floor(offset));
      const float2 f = offset - float2(base);
      for (int i = 0; i < 4; i++) {
        FilmSample &sample = data_.samples[i];
        sample.texel = base + int2(i & 1, i >> 1);
        sample.weight = ((i & 1) ? f.x : 1.0f - f.x) * ((i & 2) ? f.y : 1.0f - f.y);
      }
      const int nearest = int(f.x > 0.5f) + 2 * int(f.y > 0.5f);
      std::swap(data_.samples[0], data_.samples[nearest]);
      data_.samples_weight_total = 1.0f;
      data_.samples_len = 4;
    }
    /* Avoid querying a different shader specialization for this case.
     * This can happen with the default settings. */
    if (data_.samples_len <= 9) {
      data_.samples_len = 9;
    }
  }
  else {
    /* Large Filter Size. */
    MutableSpan<FilmSample> sample_table(data_.samples, FILM_PRECOMP_SAMPLE_MAX);
    /* To avoid hitting driver TDR and slowing rendering too much we use random sampling. */
    /* TODO(fclem): This case needs more work. We could distribute the samples better to avoid
     * loading the same pixel twice. */
    data_.samples_len = sample_table.size();
    data_.samples_weight_total = 0.0f;

    int i = 0;
    for (FilmSample &sample : sample_table) {
      /* TODO(fclem): Own RNG. */
      float2 random_2d = inst_.sampling.rng_2d_get(SAMPLING_SSS_U);
      /* This randomization makes sure we converge to the right result but also makes nearest
       * neighbor filtering not converging rapidly. */
      random_2d.x = (random_2d.x + i) / float(FILM_PRECOMP_SAMPLE_MAX);

      float2 pixel_offset = math::floor(Sampling::sample_spiral(random_2d) * data_.filter_radius);
      sample.texel = int2(pixel_offset);

      float distance_sqr = math::length_squared(pixel_offset - data_.subpixel_offset);
      sample.weight = film_filter_weight(data_.filter_radius, distance_sqr);
      data_.samples_weight_total += sample.weight;
      i++;
    }
    if (data_.samples_weight_total <= 1e-8f) {
      data_.samples[0].texel = int2(math::round(data_.subpixel_offset));
      data_.samples[0].weight = 1.0f;
      data_.samples_weight_total = 1.0f;
      data_.samples_len = 1;
    }
  }

  /* Round to specific amount of sample to avoid variation in sample count to cause stutter on
   * startup because of shader specialization. */
  if (data_.samples_len == 1) {
    data_.samples_len = 1;
  }
  else if (data_.samples_len <= 4) {
    data_.samples_len = 4;
  }
  else if (data_.samples_len <= 9) {
    data_.samples_len = 9;
  }
  else if (data_.samples_len <= 16) {
    data_.samples_len = 16;
  }
  else {
    BLI_assert_unreachable();
  }
}

void Film::accumulate(View &view,
                      gpu::Texture *combined_final_tx,
                      gpu::Texture *outline_raw_tx,
                      gpu::Texture *outline_combined_tx)
{
  if (inst_.is_viewport()) {
    DefaultFramebufferList *dfbl = inst_.draw_ctx->viewport_framebuffer_list_get();
    DefaultTextureList *dtxl = inst_.draw_ctx->viewport_texture_list_get();
    GPU_framebuffer_bind(dfbl->default_fb);
    /* Clear when using render borders. */
    if (data_.extent != int2(GPU_texture_width(dtxl->color), GPU_texture_height(dtxl->color))) {
      GPU_framebuffer_clear_color(dfbl->default_fb, double4(0.0));
    }
    GPU_framebuffer_viewport_set(dfbl->default_fb, UNPACK2(data_.offset), UNPACK2(data_.extent));
  }

  combined_final_tx_ = combined_final_tx;
  if (data_.sr_active) {
    combined_final_tx_ = inst_.dlss_sr.process(combined_final_tx, outline_combined_tx, view);
    if (!combined_final_tx_) {
      /* Do not accumulate or publish interpolated output as an SR frame. Offline caller
       *
       * restarts this frame natively; viewport redraw reinitializes at native size. */
      inst_.dlss5.invalidate();
      if (inst_.is_viewport()) {
        inst_.sampling.reset();
        DRW_viewport_request_redraw();
      }
      return;
    }
    if (inst_.is_viewport()) {
      DefaultFramebufferList *dfbl = inst_.draw_ctx->viewport_framebuffer_list_get();
      GPU_framebuffer_bind(dfbl->default_fb);
      GPU_framebuffer_viewport_set(dfbl->default_fb, UNPACK2(data_.offset), UNPACK2(data_.extent));
    }
  }
  history_display_tx_ = pt_linear_fp32_ ? combined_output_tx_.gpu_texture() :
                                          combined_tx_.current();
  gpu::Texture *outline_input_tx = (outline_combined_tx != nullptr) ? outline_combined_tx :
                                                                      outline_raw_tx;
  outline_resolved_input_tx_ = (outline_input_tx != nullptr) ? outline_input_tx :
                                                               dummy_outline_tx_.gpu_texture();
  has_outline_input_ = outline_input_tx != nullptr;
  use_outline_in_combined_ = outline_combined_tx != nullptr;
  display_only_ = false;
  inst_.geometry_lines.accumulate(view);
  gpu::Texture *dlss_display_tx = nullptr;

  /* Explicit FilmSamplePlan: decouple consuming previous history from publishing the current
   * accepted sample. Camera moves invalidate static accumulation without dropping sample 0,
   * and never disable valid viewport temporal reprojection. */
  const bool is_debug = inst_.path_tracing.debug_view_active() ||
                        inst_.path_tracing.validation_overlay_active();
  const bool is_first_kept = inst_.sequence.is_first_kept_sequence_sample() &&
                             (!inst_.camera.is_panoramic() ||
                              inst_.path_tracing.is_first_panoramic_face());
  const FilmAccumulationMode mode = is_debug ? FILM_ACCUM_CURRENT_SAMPLE : accumulation_mode_;
  const bool is_current_only = (mode == FILM_ACCUM_CURRENT_SAMPLE);
  const bool reset_static_on_cam_move =
      inst_.is_viewport() && !inst_.camera.is_panoramic() &&
      ELEM(mode, FILM_ACCUM_LINEAR, FILM_ACCUM_RASTER) && inst_.path_tracing.camera_moved();
  const bool consume_history =
      history_valid_ && !is_current_only && !is_first_kept && !reset_static_on_cam_move;
  const bool publish_history = !is_current_only && !is_debug;
  if (data_.use_history != bool32_t(consume_history) || data_.accumulation_mode != uint32_t(mode))
  {
    data_.use_history = bool32_t(consume_history);
    data_.accumulation_mode = uint32_t(mode);
    inst_.uniform_data.push_update();
  }
  inst_.manager->submit(accumulate_ps_, view);
  const bool dlss_live_viewport = inst_.is_viewport() && !inst_.is_image_render;
  /* Viewport image renders have no offline RenderEngine. Keep their single-frame path,
   * and report the ordinary unsupported-backend status without allocating a guide instance. */
  const bool dlss_legacy_image = inst_.is_image_render && inst_.sampling.finished() &&
                                 (inst_.is_viewport() ||
                                  GPU_backend_get_type() != GPU_BACKEND_VULKAN);
  dlss5_modified_combined_output_ = false;
  if (dlss_live_viewport || dlss_legacy_image) {
    dlss_display_tx = process_dlss(view, inst_);
  }
  const bool dlss_active = dlss_display_tx != nullptr &&
                           inst_.dlss5.display_texture() == dlss_display_tx;
  if (inst_.is_image_render && dlss_active) {
    dlss5_modified_combined_output_ = true;
  }
  combined_tx_.swap();
  weight_tx_.swap();
  inst_.render_buffers.extension_motion.finish_sample(use_reprojection_);
  if (inst_.is_viewport()) {
    /* Conversion passes bind their own framebuffer. Present through the same Film
     * shader for active sampling and cached display, including borders and passes.
     * Keep native Combined intact so disabling NR never exposes a stale result. */
    DefaultFramebufferList *dfbl = inst_.draw_ctx->viewport_framebuffer_list_get();
    GPU_framebuffer_bind(dfbl->default_fb);
    GPU_framebuffer_viewport_set(dfbl->default_fb, UNPACK2(data_.offset), UNPACK2(data_.extent));
    if (dlss_active) {
      history_display_tx_ = dlss_display_tx;
      display_only_ = true;
      inst_.manager->submit(use_compute_ ? copy_ps_ : accumulate_ps_, view);
    }
    else if (use_compute_) {
      history_display_tx_ = pt_linear_fp32_ ? combined_output_tx_.gpu_texture() :
                                              combined_tx_.current();
      inst_.manager->submit(copy_ps_, view);
    }
    if (data_.display_id == -1) {
      inst_.geometry_lines.present(view);
    }
  }

  if (publish_history) {
    history_valid_ = true;
    accepted_samples_ = consume_history ? (accepted_samples_ + 1) : 1;
    data_.use_history = 1;
  }
  else {
    history_valid_ = false;
    accepted_samples_ = 0;
    data_.use_history = 0;
  }
}

bool Film::dlss_mask_valid()
{
  return !inst_.scene->eevee.dlss5_mask_aov[0] || (nr_mask_aov_ && get_aov_texture(nr_mask_aov_));
}

gpu::Texture *Film::process_dlss(View &view, Instance &guides)
{
  gpu::Texture *color = combined_output_tx_.gpu_texture();
  gpu::Texture *depth = guides.render_buffers.depth_tx;
  gpu::Texture *velocity = guides.render_buffers.vector_tx;
  if (!color || !depth || !velocity) {
    return nullptr;
  }
  const bool viewport = inst_.is_viewport() && !inst_.is_image_render;
  const int2 extent(GPU_texture_width(color), GPU_texture_height(color));
  const int2 guide_extent(GPU_texture_width(depth), GPU_texture_height(depth));
  const int2 guide_film_extent = guides.film.film_extent_get();
  const float2 ratio = viewport && data_.sr_active ? data_.sr_render_ratio :
                                                     float2(guide_film_extent) / float2(extent);
  ScopedTelemetrySample dlss5_sample(inst_.telemetry, TelemetryStageId::PostDLSS5);
  gpu::Texture *output = inst_.dlss5.process(
      {color,
       color,
       depth,
       velocity,
       extent,
       extent,
       guide_extent,
       guides.film.render_overscan_get(),
       guides.film.scaling_factor_get(),
       viewport ? pixel_jitter_get() : float2(0.0f),
       viewport ? inst_.dlss5_reset() :
                  (inst_.is_viewport() ||
                   (inst_.sequence.any_sequence_active() && inst_.sequence.cut_detected())),
       viewport,
       true,
       true,
       true,
       false,
       exp2f(inst_.scene->view_settings.exposure),
       nr_mask_aov_ ? get_aov_texture(nr_mask_aov_) : nullptr,
       dlss_mask_valid(),
       viewport ? (data_.sr_active ? data_.sr_render_ratio : float2(0.0f)) : ratio},
      view,
      guides.velocity);
  if (inst_.is_image_render && output && inst_.dlss5.display_texture() == output) {
    GPU_texture_copy(color, output);
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE);
    dlss5_modified_combined_output_ = true;
  }
  return output;
}

void Film::display()
{
  BLI_assert(inst_.is_viewport());

  /* Acquire dummy render buffers for correct binding. They will not be used. */
  inst_.render_buffers.acquire(int2(1));

  DefaultFramebufferList *dfbl = inst_.draw_ctx->viewport_framebuffer_list_get();
  GPU_framebuffer_bind(dfbl->default_fb);
  GPU_framebuffer_viewport_set(dfbl->default_fb, UNPACK2(data_.offset), UNPACK2(data_.extent));

  combined_final_tx_ = inst_.render_buffers.combined_tx;
  /* Cached display does not sample the stage, but still needs a valid descriptor. */
  pre_fx_sample_tx_ = dummy_outline_tx_.gpu_texture();
  gpu::Texture *dlss_display_tx = inst_.dlss5.display_texture();
  history_display_tx_ = dlss_display_tx ? dlss_display_tx : combined_output_tx_.gpu_texture();
  /* The outline result is transient and may have been released when viewport sampling
   * converged or the material graph stopped producing outline output. Refresh the optional
   * binding here as well, otherwise the display-only pass can keep a dangling texture pointer. */
  outline_resolved_input_tx_ = inst_.outline.resolved_texture_or(dummy_outline_tx_.gpu_texture());
  has_outline_input_ = inst_.outline.has_result();
  use_outline_in_combined_ = has_outline_input_ && inst_.outline.use_in_combined();

  draw::View &drw_view = draw::View::default_get();

  display_only_ = true;
  DRW_manager_get()->submit(use_compute_ ? copy_ps_ : accumulate_ps_, drw_view);
  if (data_.display_id == -1) {
    inst_.geometry_lines.present(drw_view);
  }

  inst_.render_buffers.release();

  /* IMPORTANT: Do not swap! No accumulation has happened. */
}

void Film::cryptomatte_sort()
{
  DRW_manager_get()->submit(cryptomatte_post_ps_);
}

float *Film::read_pass(eViewLayerEEVEEPassType pass_type, int layer_offset)
{
  /* DLSS writes its reconstructed result back into combined_output_tx_. Keep the
   * normal pass lookup here so render readback and viewport display share one
   * authoritative Combined texture. */
  gpu::Texture *pass_tx = this->get_pass_texture(pass_type, layer_offset);
  if (pass_type == EEVEE_RENDER_PASS_COMBINED && layer_offset == 0 && pass_tx) {
    pass_tx = inst_.geometry_lines.composite(draw::View::default_get(), pass_tx);
  }
  if (pass_tx == nullptr) {
    return nullptr;
  }

  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE);

  float *result = static_cast<float *>(GPU_texture_read(pass_tx, GPU_DATA_FLOAT, 0));

  if (result != nullptr && inst_.is_image_render && pass_type == EEVEE_RENDER_PASS_COMBINED) {
    inst_.dlss5.render_readback_complete();
    inst_.dlss_sr.readback_complete();
  }

  if (result != nullptr && pass_is_float3(pass_type)) {
    /* Convert result in place as we cannot do this conversion on GPU. */
    for (const int px : IndexRange(GPU_texture_width(pass_tx) * GPU_texture_height(pass_tx))) {
      float3 tmp = *(reinterpret_cast<float3 *>(result + px * 4));
      *(reinterpret_cast<float3 *>(result) + px) = tmp;
    }
  }

  return result;
}

gpu::Texture *Film::get_pass_texture(eViewLayerEEVEEPassType pass_type, int layer_offset)
{
  const bool return_linear_fp32 = pt_linear_fp32_ && !dlss5_modified_combined_output_ &&
                                  combined_linear_tx_.is_valid();
  if (pass_type == EEVEE_RENDER_PASS_PRE_FX && pre_fx_alias_combined_) {
    return return_linear_fp32 ? combined_linear_tx_.gpu_texture() :
                                combined_output_tx_.gpu_texture();
  }
  if (inst_.is_viewport() && pass_type == EEVEE_RENDER_PASS_COMBINED && layer_offset == 0) {
    if (gpu::Texture *output = inst_.dlss5.display_texture()) {
      return output;
    }
  }
  if (pass_type == EEVEE_RENDER_PASS_COMBINED && layer_offset == 0 && return_linear_fp32) {
    return combined_linear_tx_.gpu_texture();
  }
  ePassStorageType storage_type = pass_storage_type(pass_type);
  const bool is_value = storage_type == PASS_STORAGE_VALUE;
  const bool is_cryptomatte = storage_type == PASS_STORAGE_CRYPTOMATTE;

  Texture &accum_tx = (pass_type == EEVEE_RENDER_PASS_COMBINED) ?
                          combined_output_tx_ :
                      (pass_type == EEVEE_RENDER_PASS_DEPTH) ?
                          depth_tx_ :
                      (pass_type == EEVEE_RENDER_PASS_DENOISING_DEPTH) ?
                          denoising_depth_tx_ :
                          (is_cryptomatte ? cryptomatte_tx_ :
                                            (is_value ? value_accum_tx_ : color_accum_tx_));

  int index = pass_id_get(pass_type);
  if (index == -1) {
    return nullptr;
  }

  accum_tx.ensure_layer_views();
  return accum_tx.layer_view(index + layer_offset);
}

/* Gets the appropriate shader to write the given pass type. This is because passes of different
 * types are stored in different textures types and formats. */
static eShaderType get_write_pass_shader_type(eViewLayerEEVEEPassType pass_type)
{
  switch (pass_type) {
    case EEVEE_RENDER_PASS_COMBINED:
      return FILM_PASS_CONVERT_COMBINED;
    case EEVEE_RENDER_PASS_DEPTH:
      return FILM_PASS_CONVERT_DEPTH;
    default:
      break;
  }

  switch (Film::pass_storage_type(pass_type)) {
    case PASS_STORAGE_VALUE:
    case PASS_STORAGE_DENOISING_DEPTH:
      return FILM_PASS_CONVERT_VALUE;
    case PASS_STORAGE_COLOR:
      return FILM_PASS_CONVERT_COLOR;
    case PASS_STORAGE_CRYPTOMATTE:
      return FILM_PASS_CONVERT_CRYPTOMATTE;
    case PASS_STORAGE_DEPTH:
      return FILM_PASS_CONVERT_DEPTH;
  }

  return FILM_PASS_CONVERT_VALUE;
}

/* Gets the appropriate shader to write the given AOV pass. */
static eShaderType get_aov_write_pass_shader_type(const ViewLayerAOV *aov)
{
  switch (aov->type) {
    case AOV_TYPE_VALUE:
      return FILM_PASS_CONVERT_VALUE;
    case AOV_TYPE_COLOR:
      return FILM_PASS_CONVERT_COLOR;
  }

  return FILM_PASS_CONVERT_VALUE;
}

void Film::capture_pre_fx(View &view, gpu::Texture *input_tx, gpu::Texture *outline_tx)
{
  gpu::Texture *line_tx = inst_.geometry_lines.use_in_combined() ? inst_.geometry_lines.texture() :
                                                                   nullptr;
  /* Only two camera effects can ping-pong back into their input. A later Filter may reuse
   * its stage input, and raw outlines must be composited before Film reconstruction. */
  const bool snapshot =
      pre_fx_needs_capture() &&
      ((inst_.depth_of_field.postfx_enabled() && inst_.motion_blur.postfx_enabled()) ||
       inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_DEPTH_OF_FIELD) ||
       inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE) ||
       outline_tx != nullptr || line_tx != nullptr ||
       (inst_.is_viewport() && ui_render_pass_ == EEVEE_RENDER_PASS_STENCIL_VALUE));
  if (pre_fx_needs_capture()) {
    if (snapshot) {
      pre_fx_input_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, render_extent_get());
      PassSimple pass("Film.CapturePreFX");
      pass.init();
      pass.shader_set(inst_.shaders.static_shader_get(FILM_PRE_FX_CAPTURE));
      pass.bind_texture("input_tx", input_tx);
      pass.bind_texture("outline_tx", outline_tx ? outline_tx : input_tx);
      pass.bind_texture("line_tx", line_tx ? line_tx : input_tx);
      pass.bind_image("output_img", &pre_fx_input_tx_);
      pass.push_constant("has_outline", outline_tx != nullptr);
      pass.push_constant("has_line", line_tx != nullptr);
      pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
      pass.dispatch(math::divide_ceil(render_extent_get(), int2(FILM_GROUP_SIZE)));
      pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
      inst_.manager->submit(pass, view);
      pre_fx_sample_tx_ = pre_fx_input_tx_.gpu_texture();
    }
    else {
      /* The input stays alive through Film submission; no copy or private input texture. */
      pre_fx_sample_tx_ = input_tx;
      pre_fx_input_tx_.free();
    }
  }
  if (inst_.sampling.sample_index() == 1) {
    CLOG_INFO(&Instance::log,
              "Pre-FX resources: requested=%d split=%d snapshot=%d input=%dx%d film=%dx%d "
              "extra_image_bytes=%llu",
              (enabled_passes_ & EEVEE_RENDER_PASS_PRE_FX) != 0,
              pre_fx_needs_capture(),
              snapshot,
              snapshot ? data_.render_extent.x : 0,
              snapshot ? data_.render_extent.y : 0,
              pre_fx_needs_capture() ? data_.extent.x : 0,
              pre_fx_needs_capture() ? data_.extent.y : 0,
              pre_fx_needs_capture() ?
                  8ULL *
                      ((snapshot ? uint64_t(data_.render_extent.x) * data_.render_extent.y : 0) +
                       uint64_t(data_.extent.x) * data_.extent.y) :
                  0ULL);
  }
}

int Film::film_overscan_get() const
{
  return inst_.camera.is_panoramic() ? 0 : overscan_pixels_get(inst_.camera.overscan(), data_.extent);
}

void Film::write_viewport_compositor_passes()
{
  this->cryptomatte_sort();

  /* Write standard passes. */
  for (const int i : IndexRange(EEVEE_RENDER_PASS_MAX_BIT + 1)) {
    const eViewLayerEEVEEPassType pass_type = eViewLayerEEVEEPassType(
        viewport_compositor_enabled_passes_ & (1 << i));
    if (pass_type == 0) {
      continue;
    }

    Vector<std::string> pass_names = Film::pass_to_render_pass_names(pass_type, inst_.view_layer);
    for (const int64_t pass_offset : IndexRange(pass_names.size())) {
      gpu::Texture *pass_texture = this->get_pass_texture(pass_type, pass_offset);
      if (pass_type == EEVEE_RENDER_PASS_COMBINED && pass_texture) {
        pass_texture = inst_.geometry_lines.composite(draw::View::default_get(), pass_texture);
      }
      if (!pass_texture) {
        continue;
      }

      /* Allocate passes that spans the entire display extent, even when border rendering, then
       * copy the border region while zeroing the rest. That's because the compositor doesn't have
       * a distinction between display and data windows at the moment, so it expects passes to have
       * the extent of the viewport. Furthermore, we still do not support passes from Cycles and
       * external engines, so the viewport size assumption holds at the compositor side to support
       * all cases for now. */
      const char *pass_name = pass_names[pass_offset].c_str();
      draw::TextureFromPool &output_pass_texture = DRW_viewport_pass_texture_get(pass_name);
      output_pass_texture.acquire_2d(this->display_extent, GPU_texture_format(pass_texture));

      PassSimple write_pass_ps = {"Film.WriteViewportCompositorPass"};
      const bool is_combined_src = pass_type == EEVEE_RENDER_PASS_COMBINED ||
                                   (pass_type == EEVEE_RENDER_PASS_PRE_FX &&
                                    pre_fx_alias_combined_);
      const eShaderType write_shader_type =
          is_combined_src ?
              ((GPU_texture_format(pass_texture) == gpu::TextureFormat::SFLOAT_32_32_32_32) ?
                   FILM_PASS_CONVERT_COMBINED_32 :
                   FILM_PASS_CONVERT_COMBINED) :
              get_write_pass_shader_type(pass_type);
      write_pass_ps.shader_set(inst_.shaders.static_shader_get(write_shader_type));
      write_pass_ps.push_constant("offset", data_.offset);
      write_pass_ps.bind_texture("input_tx", pass_texture);
      write_pass_ps.bind_image("output_img", output_pass_texture);
      write_pass_ps.barrier(GPU_BARRIER_TEXTURE_FETCH);
      write_pass_ps.dispatch(math::divide_ceil(this->display_extent, int2(FILM_GROUP_SIZE)));
      inst_.manager->submit(write_pass_ps);
    }
  }

  if (inst_.view_layer->eevee.use_pass_geometry_line &&
      viewport_compositor_passes_.contains("Geometry Line"))
  {
    if (gpu::Texture *line = inst_.geometry_lines.film_pass_texture()) {
      draw::TextureFromPool &output = DRW_viewport_pass_texture_get("Geometry Line");
      output.acquire_2d(this->display_extent, GPU_texture_format(line));
      PassSimple pass("Film.WriteGeometryLine");
      pass.shader_set(inst_.shaders.static_shader_get(FILM_PASS_CONVERT_COMBINED));
      pass.push_constant("offset", data_.offset);
      pass.bind_texture("input_tx", line);
      pass.bind_image("output_img", output);
      pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
      pass.dispatch(math::divide_ceil(this->display_extent, int2(FILM_GROUP_SIZE)));
      inst_.manager->submit(pass);
    }
  }

  /* Write AOV passes. */
  for (ViewLayerAOV &aov : inst_.view_layer->aovs) {
    if ((aov.flag & AOV_CONFLICT) != 0 || !viewport_compositor_passes_.contains(aov.name)) {
      continue;
    }
    gpu::Texture *pass_texture = this->get_aov_texture(&aov);
    if (!pass_texture) {
      continue;
    }

    /* See above comment regarding the allocation extent. */
    draw::TextureFromPool &output_pass_texture = DRW_viewport_pass_texture_get(aov.name);
    output_pass_texture.acquire_2d(this->display_extent, GPU_texture_format(pass_texture));

    PassSimple write_pass_ps = {"Film.WriteViewportCompositorPass"};
    const eShaderType write_shader_type = get_aov_write_pass_shader_type(&aov);
    write_pass_ps.shader_set(inst_.shaders.static_shader_get(write_shader_type));
    write_pass_ps.push_constant("offset", data_.offset);
    write_pass_ps.bind_texture("input_tx", pass_texture);
    write_pass_ps.bind_image("output_img", output_pass_texture);
    write_pass_ps.barrier(GPU_BARRIER_TEXTURE_FETCH);
    write_pass_ps.dispatch(math::divide_ceil(this->display_extent, int2(FILM_GROUP_SIZE)));
    inst_.manager->submit(write_pass_ps);
  }

  /* Write generated native camera post-FX outputs. */
  for (ViewLayerNativePostFXOutput &output : inst_.view_layer->native_postfx_outputs) {
    if ((output.flag & VIEW_LAYER_NATIVE_POSTFX_OUTPUT_ENABLED) == 0 ||
        (output.flag & (VIEW_LAYER_NATIVE_POSTFX_OUTPUT_CONFLICT |
                        VIEW_LAYER_NATIVE_POSTFX_OUTPUT_SOURCE_INVALID)) != 0 ||
        !viewport_compositor_passes_.contains(output.name))
    {
      continue;
    }
    gpu::Texture *pass_texture = this->get_native_postfx_output_texture(&output);
    if (!pass_texture) {
      continue;
    }

    draw::TextureFromPool &output_pass_texture = DRW_viewport_pass_texture_get(output.name);
    output_pass_texture.acquire_2d(this->display_extent, GPU_texture_format(pass_texture));

    PassSimple write_pass_ps = {"Film.WriteViewportCompositorNativePostFXPass"};
    const ePassStorageType storage_type = NativePostFXOutputModule::output_storage_type(
        output, inst_.view_layer);
    const eShaderType write_shader_type = storage_type == PASS_STORAGE_VALUE ?
                                              FILM_PASS_CONVERT_VALUE :
                                              FILM_PASS_CONVERT_COLOR;
    write_pass_ps.shader_set(inst_.shaders.static_shader_get(write_shader_type));
    write_pass_ps.push_constant("offset", data_.offset);
    write_pass_ps.bind_texture("input_tx", pass_texture);
    write_pass_ps.bind_image("output_img", output_pass_texture);
    write_pass_ps.barrier(GPU_BARRIER_TEXTURE_FETCH);
    write_pass_ps.dispatch(math::divide_ceil(this->display_extent, int2(FILM_GROUP_SIZE)));
    inst_.manager->submit(write_pass_ps);
  }
}

/** \} */

}  // namespace blender::eevee
