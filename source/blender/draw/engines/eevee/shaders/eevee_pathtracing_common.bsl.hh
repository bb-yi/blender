/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_bxdf_types.bsl.hh"
#include "eevee_pathtracing_shared.hh"

namespace eevee::pathtracing {

float3 pt_safe_linear_rgb(float3 c)
{
  if (any(isnan(c)) || any(isinf(c))) {
    return float3(0.0f);
  }
  return clamp(c, float3(0.0f), float3(65504.0f));
}

float3 ycocg_to_linear(float3 color)
{
  if (any(isnan(color)) || any(isinf(color))) {
    return float3(0.0f);
  }
  // 当 NRD 滤波单独钳制 Y 而导致 Co/Cg 越界产生负 RGB 时，按比例向灰度轴回拉 (Co, Cg)，
  // 保持亮度 Y 和原始色相不变，彻底杜绝暖光边缘炸出纯红 #FF0000 伪影
  const float y = clamp(color.x, 0.0f, 65504.0f);
  const float co = clamp(color.y, -65504.0f, 65504.0f);
  const float cg = clamp(color.z, -65504.0f, 65504.0f);
  const float t = y - cg;
  const float3 rgb = float3(t + co, y + cg, t - co);
  const float c_min = min(rgb.r, min(rgb.g, rgb.b));
  if (c_min < 0.0f) {
    if (y <= 1e-6f) {
      return float3(0.0f);
    }
    const float scale = clamp(y / max(y - c_min, 1e-6f), 0.0f, 1.0f);
    return pt_safe_linear_rgb(float3(y) + (rgb - float3(y)) * scale);
  }
  return pt_safe_linear_rgb(rgb);
}

/* ---- Official NVIDIA NRD 4.18 SH (SG) Resolve & ReJitter (translated from NRD.hlsli) ---- */
struct NrdSG {
  float c0;
  float2 chroma;
  float3 c1;
  float sharpness;
};

float3 nrd_safe_normalize(float3 v)
{
  const float l = dot(v, v);
  return (l > 1e-12f) ? (v * inversesqrt(l)) : float3(0.0f);
}

float4 nrd_decode_normal_roughness_101010(float3 p)
{
  const float t = p.z * 2.0f - 1.0f;
  float4 r;
  r.x = p.x - p.y;
  r.y = p.x + p.y - 1.0f;
  r.z = (t < 0.0f ? -1.0f : 1.0f) * (1.0f - abs(r.x) - abs(r.y));
  r.xyz = nrd_safe_normalize(r.xyz);
  if (dot(r.xyz, r.xyz) < 1e-6f) {
    r.xyz = float3(0.0f, 0.0f, 1.0f);
  }
  r.w = abs(t);
  return r;
}

NrdSG nrd_unpack_sh(float4 sh0, float3 sh1)
{
  NrdSG sg;
  sg.c0 = sh0.x;
  sg.chroma = sh0.yz;
  sg.c1 = sh1;
  sg.sharpness = 0.0f;
  return sg;
}

float3 nrd_sg_extract_direction(NrdSG sg)
{
  return nrd_safe_normalize(sg.c1);
}

float3 nrd_ycocg_to_linear_corrected(float y, float y0, float2 cocg)
{
  const float y_clamped = max(y, 0.0f);
  const float2 c_corr = cocg * ((y_clamped + 1e-6f) / (max(y0, 0.0f) + 1e-6f));
  return ycocg_to_linear(float3(y_clamped, c_corr));
}

float nrd_pow5(float x)
{
  const float t = clamp(1.0f - x, 0.0f, 1.0f);
  const float t2 = t * t;
  return t2 * t2 * t;
}

float nrd_distribution_term(float roughness, float noh)
{
  const float m = roughness * roughness;
  const float m2 = m * m;
  const float t = (noh * m2 - noh) * noh + 1.0f;
  const float a = m / max(t, 1e-6f);
  return (a * a) * (1.0f / 3.14159265359f);
}

float nrd_geometry_term(float roughness, float nol, float nov)
{
  const float m = roughness * roughness;
  const float m2 = m * m;
  const float a = nov * sqrt((nol - m2 * nol) * nol + m2);
  const float b = nol * sqrt((nov - m2 * nov) * nov + m2);
  return 0.5f / max(a + b, 1e-6f);
}

float nrd_diffuse_term(float roughness, float nol, float nov, float voh)
{
  const float f = 2.0f * voh * voh * roughness - 0.5f;
  const float fdv = f * nrd_pow5(nov) + 1.0f;
  const float fdl = f * nrd_pow5(nol) + 1.0f;
  return (fdv * fdl) * (1.0f / 3.14159265359f);
}

float2 nrd_compute_brdfs(float3 ld, float3 ls, float3 n, float3 v, float roughness)
{
  const float nov = abs(dot(n, v));
  const float3 hd = nrd_safe_normalize(ld + v);
  const float nol_d = clamp(dot(n, ld), 0.0f, 1.0f);
  const float voh_d = abs(dot(v, hd));
  const float diff = nrd_diffuse_term(roughness, nol_d, nov, voh_d) * nol_d;

  const float3 hs = nrd_safe_normalize(ls + v);
  const float nol_s = clamp(dot(n, ls), 0.0f, 1.0f);
  const float noh_s = clamp(dot(n, hs), 0.0f, 1.0f);
  const float spec = nrd_distribution_term(roughness, noh_s) *
                     nrd_geometry_term(roughness, nol_s, nov) * nol_s;
  return float2(diff, spec);
}

float nrd_sg_inner_product(float c0_a, float s_a, float3 d_a, float c0_b, float s_b, float3 d_b)
{
  const float um_len = length(s_a * d_a + s_b * d_b);
  const float exp_term = exp(um_len - s_a - s_b);
  const float other = 1.0f - exp(-2.0f * um_len);
  return (2.0f * 3.14159265359f * c0_a * c0_b * exp_term * other) / max(um_len, 1e-6f);
}

float3 nrd_sg_resolve_diffuse(NrdSG sg, float3 n)
{
  const float3 l = nrd_sg_extract_direction(sg);
  const float ndf_s = 1.0f;
  const float light_s = 2.0f;
  const float s_sum = light_s + ndf_s;
  const float light_c0 = sg.c0 * s_sum / (2.0f * (1.0f - exp(-2.0f * s_sum)));
  float y = nrd_sg_inner_product(1.0f, ndf_s, n, light_c0, light_s, l) * (1.0f / 3.14159265359f);
  y = max(y, sg.c0 * (1.0f / 3.14159265359f));
  return nrd_ycocg_to_linear_corrected(y, sg.c0, sg.chroma);
}

float3 nrd_sg_resolve_specular(NrdSG sg, float3 n, float3 v, float roughness)
{
  const float m = roughness * roughness;
  const float m2 = m * m;
  const float3 l = nrd_sg_extract_direction(sg);
  const float nol = clamp(dot(n, l), 0.0f, 1.0f);
  const float nov = abs(dot(n, v));
  const float proj_nov = sqrt(mix(nov * nov, 1.0f, m2));
  const float gmod = nrd_geometry_term(roughness, nol, nov);
  float y = sg.c0 * 2.0f * (nov + proj_nov) * gmod * nol;
  y = max(y, sg.c0 * (1.0f / 3.14159265359f));
  return nrd_ycocg_to_linear_corrected(y, sg.c0, sg.chroma);
}

float2 nrd_sg_rejitter(NrdSG diff_sg,
                       NrdSG spec_sg,
                       float3 v,
                       float roughness,
                       float z,
                       float ze,
                       float zw,
                       float zn,
                       float zs,
                       float3 n,
                       float3 ne,
                       float3 nw,
                       float3 nn,
                       float3 ns)
{
  const float r = max(roughness, 0.05f);
  const float3 ld = nrd_sg_extract_direction(diff_sg);
  float3 ls = nrd_sg_extract_direction(spec_sg);
  const float smc = (1.0f - exp2(-200.0f * r * r)) * sqrt(clamp(r, 0.0f, 1.0f));
  ls = nrd_safe_normalize(mix(v, ls, smc));

  const float2 brdf_c = nrd_compute_brdfs(ld, ls, n, v, r);
  const float3 navg = nrd_safe_normalize(ne + nw + nn + ns);
  const float2 brdf_a = nrd_compute_brdfs(ld, ls, navg, v, r);

  const float2 j = clamp((brdf_c + 1e-6f) / (brdf_a + 1e-6f), float2(0.5f), float2(2.0f));
  const float nov = abs(dot(n, v));
  const float z_thresh = 0.01f * abs(z) / (nov * 0.95f + 0.05f);
  float4 w = step(abs(float4(ze, zw, zn, zs) - float4(z)), float4(z_thresh));
  w *= step(float4(0.01f), float4(dot(ne, n), dot(nw, n), dot(nn, n), dot(ns, n)));
  return (dot(w, float4(1.0f)) > 3.5f) ? j : float2(1.0f);
}

float3 pt_safe_norm(float3 v, float3 fb)
{
  const float l = dot(v, v);
  return (l > 1e-12f) ? (v * inversesqrt(l)) : fb;
}

uint pt_hash(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

float pt_rand(uint x)
{
  return float(pt_hash(x)) * (1.0f / 4294967295.0f);
}

float pt_ign(uint2 p, uint frame)
{
  const float2 q = float2(p) + 5.588238f * float(frame & 63u);
  return fract(52.9829189f * fract(0.06711056f * q.x + 0.00583715f * q.y));
}

float pt_hg_phase(float cos_t, float g)
{
  const float denom = max(1.0f + g * g - 2.0f * g * cos_t, 1e-4f);
  return (1.0f - g * g) / (12.566370614f * denom * sqrt(denom));
}

float3 pt_world_env(const PathTracingData data, sampler2D world_env_tx, float3 dir)
{
  if (data.world_env_params.x > 0.5f) {
    const float3 d = pt_safe_norm((data.world_to_env * float4(dir, 0.0f)).xyz, dir);
    const float u = 0.5f - atan(d.y, d.x) * (1.0f / 6.283185307f);
    const float v = 1.0f - acos(clamp(d.z, -1.0f, 1.0f)) * (1.0f / 3.141592653f);
    return textureLod(world_env_tx, float2(u, v), 0.0f).rgb * data.world_env_params.y;
  }
  return data.background.rgb;
}

/* Blender 5.3 / OpenPBR 柯西色散公式 */
float pt_cauchy_ior(float ior_d, float inv_abbe, float lambda_um)
{
  if (inv_abbe <= 1e-6f) {
    return ior_d;
  }
  const float inv_ld2 = 1.0f / (0.5876f * 0.5876f);
  const float inv_lfc2 = 1.0f / (0.4861f * 0.4861f) - 1.0f / (0.6563f * 0.6563f);
  const float B = (ior_d - 1.0f) * inv_abbe / inv_lfc2;
  return max(1.0001f, ior_d + B * (1.0f / (lambda_um * lambda_um) - inv_ld2));
}

/* Sloan CIE 1931 连续光谱近似 -> 线性 sRGB */
float3 pt_wavelength_to_srgb(float wave_nm)
{
  const float t1x = (wave_nm - 442.0f) * ((wave_nm < 442.0f) ? 0.0624f : 0.0374f);
  const float t2x = (wave_nm - 599.8f) * ((wave_nm < 599.8f) ? 0.0264f : 0.0323f);
  const float t3x = (wave_nm - 501.1f) * ((wave_nm < 501.1f) ? 0.0490f : 0.0382f);
  const float X = 0.362f * exp(-0.5f * t1x * t1x) + 1.056f * exp(-0.5f * t2x * t2x) -
                  0.065f * exp(-0.5f * t3x * t3x);

  const float t1y = (wave_nm - 568.8f) * ((wave_nm < 568.8f) ? 0.0213f : 0.0247f);
  const float t2y = (wave_nm - 530.9f) * ((wave_nm < 530.9f) ? 0.0613f : 0.0322f);
  const float Y = 0.821f * exp(-0.5f * t1y * t1y) + 0.286f * exp(-0.5f * t2y * t2y);

  const float t1z = (wave_nm - 437.0f) * ((wave_nm < 437.0f) ? 0.0845f : 0.0278f);
  const float t2z = (wave_nm - 459.0f) * ((wave_nm < 459.0f) ? 0.0385f : 0.0725f);
  const float Z = 1.217f * exp(-0.5f * t1z * t1z) + 0.681f * exp(-0.5f * t2z * t2z);

  const float3 xyz = float3(X, Y, Z);
  return max(float3(dot(xyz, float3(3.2404542f, -1.5371385f, -0.4985314f)),
                    dot(xyz, float3(-0.9692660f, 1.8760108f, 0.0415560f)),
                    dot(xyz, float3(0.0556434f, -0.2040259f, 1.0572252f))),
             float3(0.0f));
}

/* 3 波段连续光谱 + 严格白平衡归一化（sum == (1,1,1)） */
void pt_spectral_3band(uint seed, float3 &out_w0, float3 &out_w1, float3 &out_w2, float3 &out_lam_um)
{
  const float l0 = mix(420.0f, 506.0f, pt_rand(seed ^ 47u));
  const float l1 = mix(506.0f, 593.0f, pt_rand(seed ^ 31u));
  const float l2 = mix(593.0f, 680.0f, pt_rand(seed ^ 17u));
  const float3 c0 = pt_wavelength_to_srgb(l0);
  const float3 c1 = pt_wavelength_to_srgb(l1);
  const float3 c2 = pt_wavelength_to_srgb(l2);
  const float3 cs = max(c0 + c1 + c2, float3(1e-4f));
  out_w0 = c0 / cs;
  out_w1 = c1 / cs;
  out_w2 = c2 / cs;
  out_lam_um = float3(l0, l1, l2) * 0.001f;
}

float3 pt_sample_ggx_n(float u1, float u2, float3 n, float roughness)
{
  if (roughness < 0.015f) {
    return n;
  }
  const float a = roughness * roughness;
  const float a2 = a * a;
  const float3 up = abs(n.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
  const float3 t = pt_safe_norm(cross(up, n), float3(1.0f, 0.0f, 0.0f));
  const float3 b = cross(n, t);
  const float cos_t = sqrt(max((1.0f - u1) / (1.0f + (a2 - 1.0f) * u1), 0.0f));
  const float sin_t = sqrt(max(0.0f, 1.0f - cos_t * cos_t));
  const float phi = 6.283185307f * u2;
  return pt_safe_norm(t * (sin_t * cos(phi)) + b * (sin_t * sin(phi)) + n * cos_t, n);
}

/* 双线段最近点（用于 Photon Beams 空气彩虹激光束） */
void pt_closest_segment_pair(float3 r00,
                             float3 r01,
                             float3 r10,
                             float3 r11,
                             float &out_t1,
                             float &out_t2,
                             float &out_dist,
                             float &out_sin_gamma)
{
  const float3 d1 = r01 - r00;
  const float3 d2 = r11 - r10;
  const float l1 = length(d1);
  const float l2 = length(d2);
  const float3 rd1 = d1 / max(l1, 1e-6f);
  const float3 rd2 = d2 / max(l2, 1e-6f);
  const float d1d2 = dot(rd1, rd2);
  const float det = 1.0f - d1d2 * d1d2;
  out_sin_gamma = sqrt(max(det, 0.0f));
  const float3 d3 = r00 - r10;
  const float d1de = dot(rd1, d3);
  const float d2de = dot(rd2, d3);

  float t1 = (det > 1e-6f) ? ((d1d2 * d2de - d1de) / det) : (0.5f * l1);
  float t2 = (det > 1e-6f) ? ((d2de - d1d2 * d1de) / det) :
                             clamp(dot(rd2, (r00 + t1 * rd1) - r10), 0.0f, l2);
  if (t1 < 0.0f || t1 > l1) {
    t1 = clamp(t1, 0.0f, l1);
    t2 = clamp(dot(rd2, (r00 + t1 * rd1) - r10), 0.0f, l2);
  }
  else if (t2 < 0.0f || t2 > l2) {
    t2 = clamp(t2, 0.0f, l2);
    t1 = clamp(dot(rd1, (r10 + t2 * rd2) - r00), 0.0f, l1);
  }
  out_t1 = t1;
  out_t2 = t2;
  out_dist = length((r00 + t1 * rd1) - (r10 + t2 * rd2));
}

/* 兼容极窄激光聚光灯的余弦空间平滑衰减（避免 cos_outer + 1e-4 越过 1.0）。 */
float pt_spot_attenuation(float cos_axis, float spot_size, float spot_blend)
{
  const float cos_outer = cos(spot_size * 0.5f);
  const float cos_inner = mix(cos_outer, 1.0f, saturate(1.0f - spot_blend));
  if (cos_axis < cos_outer) {
    return 0.0f;
  }
  return (cos_inner <= cos_outer + 1e-7f) ?
             1.0f :
             smoothstep(0.0f, 1.0f, (cos_axis - cos_outer) / (cos_inner - cos_outer));
}

float pt_light_custom_attenuation(float dist, float inv_sqr_influence)
{
  if (inv_sqr_influence <= 0.0f) {
    return 1.0f;
  }
  const float factor = dist * dist * inv_sqr_influence;
  const float fac = saturate(1.0f - factor * factor);
  return fac * fac;
}

}  // namespace eevee::pathtracing
