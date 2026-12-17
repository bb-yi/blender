/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#define PARALLAX_MODE_PLANE_OFFSET 0
#define PARALLAX_MODE_OCCLUSION 2
#define PARALLAX_MODE_RELIEF 3
#define PARALLAX_MODE_SECANT_RELIEF 4

float3 parallax_safe_normalize(float3 v)
{
  float length_squared = dot(v, v);
  if (length_squared <= 1.0e-35f) {
    return float3(0.0f);
  }
  return v * inversesqrt(length_squared);
}

bool parallax_view_from_tangent_direction(float3 tangent_view_direction,
                                          out float2 view_dir,
                                          out float view_z)
{
  float3 Vt = parallax_safe_normalize(tangent_view_direction);
  if (dot(Vt, Vt) <= 1.0e-12f) {
    view_dir = float2(0.0f);
    view_z = 1.0f;
    return false;
  }
  view_z = max(abs(Vt.z), 1.0e-5f);
  view_dir = Vt.xy / view_z;
  return dot(view_dir, view_dir) > 1.0e-12f;
}

bool parallax_tangent_basis(KernelGlobals &kg, ShadingData &sd, float4 tangent, out float3 T, out float3 B, out float3 N)
{
#ifdef GPU_FRAGMENT_SHADER
  if (all(equal(tangent, float4(0.0f, 0.0f, 0.0f, 1.0f)))) {
    T = float3(1.0f, 0.0f, 0.0f);
    B = float3(0.0f, 1.0f, 0.0f);
    N = sd.Ni;
    return false;
  }

#ifndef MAT_DECAL
  tangent *= (FrontFacing ? 1.0f : -1.0f);
#endif
  N = parallax_safe_normalize(sd.Ni);
  T = parallax_safe_normalize(tangent.xyz);
  T = cross(N, parallax_safe_normalize(cross(T, N)));
  B = tangent.w * parallax_safe_normalize(cross(N, T));
#ifndef MAT_DECAL
  B *= (kg.object_infos_get(sd).flag & OBJECT_NEGATIVE_SCALE) != 0 ? -1.0f : 1.0f;
#endif
  return true;
#else
  T = float3(1.0f, 0.0f, 0.0f);
  B = float3(0.0f, 1.0f, 0.0f);
  N = sd.N;
  return false;
#endif
}

bool parallax_view_data(KernelGlobals &kg, ShadingData &sd, float4 tangent, out float2 view_dir, out float view_z)
{
  float3 T;
  float3 B;
  float3 N;
  if (!parallax_tangent_basis(kg, sd, tangent, T, B, N)) {
    view_dir = float2(0.0f);
    view_z = 1.0f;
    return false;
  }

#ifdef GPU_FRAGMENT_SHADER
  float3 V = parallax_safe_normalize(kg.view_matrices_get(sd).world_incident_vector(sd.P));
  float3 Vt = float3(dot(V, T), dot(V, B), dot(V, N));
  return parallax_view_from_tangent_direction(Vt, view_dir, view_z);
#else
  view_dir = float2(0.0f);
  view_z = 1.0f;
  return false;
#endif
}

float3 parallax_base_normal(KernelGlobals &kg, ShadingData &sd, float4 tangent)
{
  float3 T;
  float3 B;
  float3 N;
  if (!parallax_tangent_basis(kg, sd, tangent, T, B, N)) {
    return sd.N;
  }
  return N;
}

float2 parallax_offset_direction(KernelGlobals &kg, ShadingData &sd, float4 tangent)
{
  float2 view_dir;
  float view_z;
  if (!parallax_view_data(kg, sd, tangent, view_dir, view_z)) {
    return float2(0.0f);
  }
  return view_dir;
}

[[node]]
void node_parallax_plane_offset(float3 uv_in,
                                float scale,
                                float4 tangent,[[resource_table]] KernelGlobals &kg, ShadingData &sd,
                                out float3 uv_out,
                                out float3 normal_out)
{
  float2 direction = parallax_offset_direction(kg, sd, tangent);
  uv_out = float3(uv_in.xy - direction * scale, uv_in.z);
  normal_out = parallax_base_normal(kg, sd, tangent);
}

void parallax_uv_gradients(float3 uv_in, out float2 uv_dx, out float2 uv_dy)
{
#ifdef GPU_FRAGMENT_SHADER
  float lod_bias = eevee_uniform_data_get().film.texture_lod_bias;
  uv_dx = gpu_dfdx(uv_in.xy) * lod_bias;
  uv_dy = gpu_dfdy(uv_in.xy) * lod_bias;
#else
  uv_dx = float2(0.0f);
  uv_dy = float2(0.0f);
#endif
}

float parallax_height_image(sampler2D height_image, float2 uv, float2 uv_dx, float2 uv_dy)
{
#ifdef GPU_FRAGMENT_SHADER
  return textureGrad(height_image, uv, uv_dx, uv_dy).r;
#else
  return texture(height_image, uv).r;
#endif
}

float parallax_steps(float minimum, float maximum, float cosine)
{
  float lo = clamp(floor(minimum + 0.5f), 1.0f, 128.0f);
  float hi = clamp(floor(maximum + 0.5f), lo, 128.0f);
  return ceil(mix(hi, lo, saturate(cosine)));
}

/* Rows of the local world-to-UV Jacobian. Use the rasterized surface even when the
 * surface shader runs after Material Output has moved the shading position. */
bool parallax_frame(KernelGlobals &kg, ShadingData &sd, float4 tangent, float3 uv,
                    bool world, out float3 U, out float3 V, out float3 N,
                    out float3 eye, out float camera_z)
{
  U = V = eye = float3(0.0f);
  N = sd.N;
  camera_z = 0.0f;
#ifdef GPU_FRAGMENT_SHADER
  eye = kg.view_matrices_get(sd).world_incident_vector(sd.P);
  if (!world) {
    return parallax_tangent_basis(kg, sd, tangent, U, V, N);
  }
  camera_z = abs(dot(eye, kg.view_matrices_get(sd).forward()));
  float3 P = sd.P;
#  ifdef MAT_DEPTH_OFFSET
  float z = kg.view_matrices_get(sd).point_world_to_view(P).z;
  P += eye * ((sd.depth_offset_base_view_z - z) / max(camera_z, 1.0e-5f));
#  endif
  float3 dx = gpu_dfdx(P);
  float3 dy = gpu_dfdy(P);
  float2 a = gpu_dfdx(uv.xy);
  float2 b = gpu_dfdy(uv.xy);
  float3 area = cross(dx, dy);
  float det = dot(area, area);
  float uv_det = a.x * b.y - a.y * b.x;
  if (det <= 1.0e-35f || abs(uv_det) <= 1.0e-7f * length(a) * length(b)) {
    return false;
  }
  N = parallax_safe_normalize(area);
  N *= dot(N, eye) < 0.0f ? -1.0f : 1.0f;
  float3 dual_x = cross(dy, area) / det;
  float3 dual_y = cross(area, dx) / det;
  U = a.x * dual_x + b.x * dual_y;
  V = a.y * dual_x + b.y * dual_y;
  return true;
#else
  return false;
#endif
}
