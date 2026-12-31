#pragma once
#include "GPU_texture.hh"

namespace blender::gpu {

struct DlssRrInput {
  const void *viewport_id = nullptr;
  Texture *color = nullptr;
  Texture *depth = nullptr;
  Texture *diffuse_albedo = nullptr;
  Texture *specular_albedo = nullptr;
  Texture *normal_roughness = nullptr;
  Texture *motion = nullptr;
  Texture *specular_hit_distance = nullptr;
  Texture *diffuse_hit_distance = nullptr;
  Texture *responsivity_mask = nullptr;
  Texture *output = nullptr;
  int trace_width = 0;
  int trace_height = 0;
  int out_width = 0;
  int out_height = 0;
  float camera_jitter[2] = {0.0f, 0.0f};
  /* Frame delta in milliseconds (<= 0 falls back to 16.67 ms / 60 Hz reference step). */
  float frame_time_delta_ms = 0.0f;
  bool reset_history = false;
  bool auto_exposure = true;
  float pre_exposure = 1.0f;
  int preset = 0;
  int spec_reproj_mode = 0;
  float mv_scale[2] = {1.0f, 1.0f};
  const float *world_to_view = nullptr;
  const float *view_to_clip = nullptr;
};

enum class DlssRrStatus { Pending, Ready, Unavailable };

/** Start or poll device initialization. Only final renders may wait for completion. */
DlssRrStatus dlss_rr_request(bool wait);
bool dlss_rr_denoise(const DlssRrInput &input);
bool dlss_rr_failed(const void *viewport_id);
void dlss_rr_destroy_viewport(const void *viewport_id);
void dlss_rr_shutdown();

/** Experimental temporal reconstruction with the same guide layout as RR. */
DlssRrStatus oidn3_request(bool wait);
bool oidn3_denoise(const DlssRrInput &input);
bool oidn3_failed(const void *viewport_id);
void oidn3_destroy_viewport(const void *viewport_id);
void oidn3_shutdown();

}  // namespace blender::gpu
