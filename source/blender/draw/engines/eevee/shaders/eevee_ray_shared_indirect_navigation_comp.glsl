#include "infos/eevee_ray_shared_indirect_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_ray_shared_indirect_navigation)

#include "draw_view.bsl.hh"
#include "eevee_gbuffer_read_lib.glsl"
#include "eevee_reverse_z_lib.glsl"
#include "eevee_uniform.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"

void main()
{
  int2 texel = int2(gl_GlobalInvocationID.xy);
  int2 grid = imageSize(current_radiance_img);
  if (any(greaterThanEqual(texel, grid))) {
    return;
  }
  float4 current = imageLoad(current_radiance_img, texel);
  int scale = raytrace_buf.trace_pixel_scale;
  int2 surface_texel = texel * scale + raytrace_buf.trace_pixel_offset;
  if (any(greaterThanEqual(surface_texel, raytrace_buf.full_resolution))) {
    imageStore(next_history_img, texel, uint4(0u));
    imageStore(out_radiance_img, texel, current);
    return;
  }
  float depth = reverse_z::read(texelFetch(depth_tx, surface_texel, 0).r);
  gbuffer::Header header = gbuffer::read_header(surface_texel);
  if (depth <= 0.0f || depth >= 1.0f || header.is_empty()) {
    imageStore(next_history_img, texel, uint4(0u));
    imageStore(out_radiance_img, texel, current);
    return;
  }

  float3 normal = gbuffer::read_normal(surface_texel);
  uint object_id = header.use_object_id() ? gbuffer::read_object_id(surface_texel) : 0u;
  float3 albedo = imageLoad(current_albedo_img, texel).rgb;
  uint signature = (object_id * 0x9e3779b9u) ^ packUnorm4x8(float4(albedo, 0.0f)) ^
                   (uint(header.closure(0)) << 24u);
  float2 uv = (float2(surface_texel) + 0.5f) * raytrace_buf.full_resolution_inv;
  [[resource_table]] const draw::View &views = resource_table_get(draw::View);
  float3 position = views.get(0).point_screen_to_world(float3(uv, depth));
  float4 clip = previous_persmat * float4(position, 1.0f);
  if (history_valid && clip.w > 0.0f) {
    float3 previous_screen = clip.xyz / clip.w * 0.5f + 0.5f;
    float2 previous_texel = (previous_screen.xy * float2(raytrace_buf.full_resolution) -
                             0.5f - float2(previous_pixel_offset)) / float(scale);
    if (all(greaterThanEqual(previous_screen, float3(0.0f))) &&
        all(lessThan(previous_screen, float3(1.0f))) && distance(uv, previous_screen.xy) < 0.12f)
    {
      int2 base = int2(floor(previous_texel));
      float2 fraction = fract(previous_texel);
      float depth_tolerance = max(2.0e-6f, min(previous_screen.z, 1.0f - previous_screen.z) * 0.015f);
      float3 weighted = float3(0.0f);
      float coverage = 0.0f;
      for (int corner = 0; corner < 4; corner++) {
        int2 offset = int2(corner & 1, corner >> 1);
        int2 tap = base + offset;
        if (any(lessThan(tap, int2(0))) || any(greaterThanEqual(tap, grid))) {
          continue;
        }
        uint4 sample_data = imageLoad(previous_history_img, tap);
        if (sample_data.w == signature && sample_data.y != 0u &&
            abs(uintBitsToFloat(sample_data.y) - previous_screen.z) <= depth_tolerance &&
            dot(gbuffer::normal_unpack(unpackUnorm2x16(sample_data.z)), normal) > 0.92f)
        {
          float2 weights = mix(1.0f - fraction, fraction, float2(offset));
          float weight = weights.x * weights.y;
          weighted += rgb9e5_decode(sample_data.x) * weight;
          coverage += weight;
        }
      }
      if (coverage > 0.0f) {
        float3 low = current.rgb;
        float3 high = current.rgb;
        for (int axis = 0; axis < 4; axis++) {
          int2 step_dir = (axis < 2) ? int2(1, 0) : int2(0, 1);
          int2 tap = clamp(texel + ((axis & 1) == 0 ? step_dir : -step_dir), int2(0), grid - 1);
          float3 neighbor = imageLoad(current_radiance_img, tap).rgb;
          low = min(low, neighbor);
          high = max(high, neighbor);
        }
        float3 margin = max(high * 0.4f, float3(0.03f));
        float3 previous = clamp(weighted / coverage, low - margin, high + margin);
        current.rgb = mix(current.rgb, previous, 0.93f * min(coverage, 1.0f));
      }
    }
  }
  imageStore(next_history_img, texel, uint4(rgb9e5_encode(current.rgb), floatBitsToUint(depth),
                                           packUnorm2x16(gbuffer::normal_pack(normal)), signature));
  imageStore(out_radiance_img, texel, current);
}
