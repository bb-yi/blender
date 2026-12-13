/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_compat.hh"

[[node]]
void node_switch_matrix(bool condition, float4x4 a, float4x4 b, float4x4 &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_rotation(bool condition, float4 a, float4 b, float4 &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_bool(bool condition, bool a, bool b, bool &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_int(bool condition, int a, int b, int &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_uint(bool condition, uint a, uint b, uint &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_int2(bool condition, int2 a, int2 b, int2 &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_int3(bool condition, int3 a, int3 b, int3 &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_int4(bool condition, int4 a, int4 b, int4 &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_uint2(bool condition, uint2 a, uint2 b, uint2 &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_uint3(bool condition, uint3 a, uint3 b, uint3 &result)
{
  result = condition ? b : a;
}

[[node]]
void node_switch_uint4(bool condition, uint4 a, uint4 b, uint4 &result)
{
  result = condition ? b : a;
}
