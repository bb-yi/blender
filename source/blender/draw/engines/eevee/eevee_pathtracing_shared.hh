/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared path tracing scene data between host and shader code.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

/* 材质行为标志位 */
#define PT_MAT_FLAG_HAS_TRANSMISSION (1u << 0u)
#define PT_MAT_FLAG_TRANSPARENT_SHADOW (1u << 1u)
#define PT_MAT_FLAG_THIN_WALLED (1u << 2u)
#define PT_MAT_FLAG_IS_FALLBACK (1u << 3u)
#define PT_MAT_FLAG_HAS_ALPHA (1u << 4u)
#define PT_MAT_FLAG_TRANSLUCENT (1u << 5u)
#define PT_MAT_FLAG_IS_HAIR (1u << 6u)
#define PT_MAT_FLAG_HAS_SSS (1u << 7u)

/* flags[8..11]: dominant_bounce (0=Auto, 1=Surface, 2=Transmission, 3=Reflection)
 * flags[12..15]: nested_priority (0..15) */
#define PT_MAT_DOMINANT_SHIFT 8u
#define PT_MAT_NESTED_SHIFT 12u
#define PT_MAT_FLAG_PSD_EXCLUDE (1u << 16u)
#define PT_MAT_FLAG_BLOCK_MV (1u << 17u)

/* PathTracingData::pad0 标志位（低位保留给 debug_flags）。 */
#define PT_DATA_FLAG_HAS_TRANSPARENT_SHADOW (1u << 6u)
#define PT_DATA_FLAG_PREV_COMPOSED_VALID (1u << 7u)
#define PT_DATA_FLAG_USE_SHARC (1u << 8u)
#define PT_DATA_FLAG_RESET_SHARC (1u << 9u)
#define PT_DATA_FLAG_DECAY_SHARC (1u << 10u)
#define PT_DATA_FLAG_USE_NEEAT (1u << 11u)
#define PT_DATA_FLAG_DLSS_RR_MODE (1u << 12u)
#define PT_DATA_FLAG_RESET_NEEAT (1u << 13u)
#define PT_DATA_FLAG_HAS_VOLUMES (1u << 14u)
#define PT_DATA_FLAG_USE_SSS (1u << 15u)
#define PT_DATA_FLAG_USE_PSR (1u << 16u)
#define PT_DATA_FLAG_DISABLE_RR (1u << 17u)
#define PT_DATA_FLAG_DENOISE_OFF (1u << 18u)
#define PT_DATA_FLAG_USE_RESTIR_GI (1u << 20u)
#define PT_DATA_FLAG_RESET_RESTIR_GI (1u << 21u)
#define PT_DATA_FLAG_USE_REGIR (1u << 22u)
#define PT_DATA_FLAG_NPR_COMPONENTS (1u << 23u)

#define PT_SHARC_CAPACITY (1u << 18u) /* 262,144 slots (~12MB VRAM) */
#define PT_REGIR_CAPACITY (1u << 14u) /* 16,384 3D ReGIR cells (~1.75MB VRAM) */

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

struct [[host_shared]] PathTracingData {
  uint2 resolution;
  uint instance_count;
  uint primitive_count;
  uint material_count;
  uint light_count;
  uint sample_index;
  uint pad0;
  float4 background;
  float4x4 prev_world_to_view;
  float4x4 prev_view_to_clip;
  float4x4 curr_world_to_view;
  float4x4 curr_view_to_clip;
  uint max_bounces;
  float clamp_direct;
  float clamp_indirect;
  uint taa_history_valid;
  float2 curr_jitter;
  float2 prev_jitter;
  float4 world_env_params;
  float4x4 world_to_env;
  float4 caustic_bounds_min;
  float4 caustic_bounds_max;
  uint sharc_capacity;
  uint mat_tex_count;
  uint light_bvh_node_count;
  uint sun_light_count;
  /* 解析光源（Sun/Point/Spot/Area）数量；[analytical, light_count) 为自发光三角形与 LightCluster。 */
  uint analytical_light_count;
  uint pt_pad1;
  uint pt_pad2;
  uint pt_pad3;
  uint4 neeat_params;          /* xy = tile_dims (16x16), z = tile_count, w = frame_jitter */
  float4 world_vol_scatter_g;  /* rgb = sigma_s, a = anisotropy g */
  float4 world_vol_absorb_em;  /* rgb = sigma_a, a = volume_count (as uint bits or float) */
  float4 world_vol_emission;   /* rgb = emission, a = max_world_dist */
  uint volume_count;
  uint vol_pad0;
  uint vol_pad1;
  uint vol_pad2;
  uint4 pt_tuning;    /* x=diffuse_bounces, y=neeat_candidates, z=caustic_grid, w=volume_steps */
  float4 pt_tuning_f; /* x=sharc_scale, y=sharc_min_roughness, z=debug_view, w=0 */
  float4 world_caustic_dir;  /* xyz = dir TO HDRI hotspot, w = enabled (1/0) */
  float4 world_caustic_flux; /* rgb = directional excess irradiance (W/m^2), a = 0 */
};

struct [[host_shared]] InstanceRecord {
  float4x4 object_to_world;
  float4x4 prev_object_to_world;
  uint primitive_offset;
  uint primitive_count;
  uint material_offset;
  uint object_id;
  uint visibility_mask;
  uint flags;
  uint pad0;
  uint pad1;
};

struct [[host_shared]] PrimitiveRecord {
  float4 normal;
  float4 normal0;
  float4 normal1;
  float4 normal2;
  uint material_id;
  uint object_id;
  uint geometry_index;
  uint flags;
  float area;
  uint uv_layer_offset;
  uint attribute_offset;
  uint pad0;
};

struct [[host_shared]] TriAuxRecord {
  float2 uv0;
  float2 uv1;
  float2 uv2;
  float2 pad0;
  float4 tangent; /* xyz = 局部切线(毛发/法线), w = handedness */
};

struct [[host_shared]] MaterialRecord {
  float4 base_color;     /* rgb = base color, a = alpha */
  float4 params;         /* x = roughness, y = metallic, z = transmission, w = ior */
  float4 emission;       /* rgb = emission radiance, a = diffuse_roughness */
  float4 extra_params;   /* x = coat_weight, y = coat_roughness, z = specular_ior_level, w = alpha */
  float4 specular_tint;  /* rgb = specular_tint, a = anisotropic */
  float4 coat_tint;      /* rgb = coat_tint, a = coat_ior */
  float4 sheen_params;   /* rgb = sheen_tint, a = sheen_weight */
  float4 sss_params;     /* rgb = subsurface_radius * scale, a = subsurface_weight */
  float4 film_params;    /* x = thin_film_thickness_nm, y = thin_film_ior, z = sheen_roughness, w = aniso_rot */
  float4 volume_params;  /* rgb = attenuation_color, a = attenuation_distance */
  float4 tex_tint;       /* rgb = basecolor/avg(tex) 调色乘子, a = normal_strength */
  float4 tex_uv_st;      /* xy = uv scale, zw = uv offset */
  int4 tex_indices0;     /* x = basecolor, y = roughness, z = metallic, w = normal (-1 = 无) */
  int4 tex_indices1;     /* x = emission, y = alpha, z = transmission, w = 4x4bit ORM 通道索引 */
  uint flags;
  float dispersion_inv_abbe;
  float tex_uv_rot;
  float sss_anisotropy;
};

struct [[host_shared]] SharcSlot {
  uint key_lo;
  uint key_hi;
  uint accum_r;
  uint accum_g;
  uint accum_b;
  uint accum_samples;
  uint age;
  uint pad0;
  float4 resolved; /* rgb = 平滑输出辐射度, a = 有效样本权重 (0..32) */
};

struct [[host_shared]] SharcScratchNode {
  float4 pos_pad;
  float4 local_pad;
  float4 emis_pad;
  float4 step_w_pad;
  uint4 packed_meta; /* x = norm_pk, y = demod_pk, z = valid, w = 0 */
};

struct [[host_shared]] PathTracingAux {
  float4 diff_factor;
  float4 spec_factor;
  float4 emission;
  float4 psr_throughput;
};

struct [[host_shared]] LightRecord {
  float4 position_type;
  float4 direction_power;
  float4 color_radius;
  float4 spot_flags;
  float4 area_right;
  float4 area_up;
  float4 influence_shadow;
  float4 extra_influence; /* x = volume_fac (可 > 1.0), yzw 保留 */
};

struct [[host_shared]] LightBVHNode {
  float4 bbox_min;      /* xyz = aabb min, w = total_flux */
  float4 bbox_max;      /* xyz = aabb max, w = cos_theta_e */
  float4 cone_axis;     /* xyz = 主方向/法线, w = cos_theta_o */
  uint left_or_first;   /* 内部节点: 左子节点; 叶子: light_bvh_indices 起始 */
  uint right_or_count;  /* 内部节点: 右子节点; 叶子: 光源数 */
  uint is_leaf;
  uint pad0;
};

struct [[host_shared]] NEEATTileSlot {
  uint key_lo;          /* 3D 空间哈希键低 32 位 (0 = 空槽) */
  uint key_hi;          /* 3D 空间哈希键高 32 位 */
  uint age;             /* 连续未被触达帧数 */
  uint flags;           /* bit0 = 本帧已触达; bit1 = 已填充有效蓄水池 */
  float4 cell_pos_r;    /* xyz = 单元代表世界位置, w = cell_radius */
  float4 cell_norm_pad; /* xyz = 单元代表法线, w = 保留 */
  uint4 cand_lights0;   /* 8 个蓄水池槽位灯 ID (0..3) */
  uint4 cand_lights1;   /* (4..7) */
  float4 cand_weights0; /* 对应无偏 RIS 权重 W (0..3) */
  float4 cand_weights1; /* (4..7) */
};

struct [[host_shared]] VolumeRecord {
  float4x4 world_to_local;
  float4 local_min;    /* xyz = aabb min, w = anisotropy g */
  float4 local_max;    /* xyz = aabb max, w = active */
  float4 sigma_s;      /* rgb = scattering coeff */
  float4 sigma_a;      /* rgb = absorption coeff */
  float4 emission;     /* rgb = emission */
};

struct [[host_shared]] RestirGIReservoir {
  float4 x1_dist; /* xyz = bounce-1 hit pos (or sky dir), w = dist (>0), -2 (sky), <=0 invalid */
  float4 rad_w;   /* xyz = unmodulated bounce-1 incoming radiance, w = unbiased reservoir weight W */
  float4 x0_vz;   /* xyz = primary hit pos, w = abs(viewz) */
  uint4 meta;     /* x = pack(n0), y = pack(n1), z = floatBitsToUint(M), w = pack(vol_tr) */
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
