/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

[[node]]
void node_filter_pass_info(out float3 resolution, out float3 uv, out float3 pixel, out float3 pixel_size)
{
  resolution = uv = pixel = pixel_size = float3(0.0f);
#if defined(MAT_FILTER) && defined(GPU_FRAGMENT_SHADER)
  resolution.xy = float2(filter_graph_output_extent());
  pixel_size.xy = 1.0f / max(resolution.xy, float2(1.0f));
  uv.xy = gl_FragCoord.xy * pixel_size.xy;
  pixel.xy = floor(gl_FragCoord.xy);
#endif
}

[[node]]
void node_render_info([[resource_table]] KernelGlobals &kg, ShadingData &sd, out float3 frag_coord,
                      out float width,
                      out float height,
                      out float3 resolution,
                      out float current_sample,
                      out float total_samples,
                      out float3 buffer_uv)
{
#ifdef MAT_FILTER
  float2 render_extent = float2(filter_graph_output_extent());
#else
  float2 render_extent = float2(eevee_uniform_data_get().film.extent);
#endif
  width = render_extent.x;
  height = render_extent.y;
  resolution = float3(width, height, 0.0f);
#ifdef GPU_FRAGMENT_SHADER
  float2 extent = max(float2(width, height), float2(1.0f));
  float2 uv = gl_FragCoord.xy / extent;
  frag_coord = float3(uv * eevee_uniform_data_get().camera.uv_scale + eevee_uniform_data_get().camera.uv_bias,
                      gl_FragCoord.z);
#  if defined(MAT_DEFERRED_NPR)
  float2 buffer_extent = float2(npr_image_extent());
#  elif defined(MAT_FILTER)
  float2 buffer_extent = extent;
#  elif defined(MAT_BAKE_COLOR)
  float2 buffer_extent = float2(textureSize(bake_primitive_tx, 0));
#  else
  /* World and ordinary surface shading use the main render extent. */
  float2 buffer_extent = max(float2(eevee_uniform_data_get().film.render_extent), float2(1.0f));
#  endif
  buffer_uv = float3(gl_FragCoord.xy / buffer_extent, 0.0f);
#else
  frag_coord = float3(0.0f);
  buffer_uv = float3(0.0f);
#endif
  float2 samples = render_info_samples();
  current_sample = samples.x;
  total_samples = samples.y;
}
