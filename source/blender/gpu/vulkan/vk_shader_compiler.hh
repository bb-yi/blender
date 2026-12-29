/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#pragma once

#include "gpu_shader_private.hh"

#include "BLI_map.hh"
#include "BLI_task_c.hh"
#include "BLI_vector.hh"

#include "shaderc/shaderc.hpp"

#include <atomic>
#include <mutex>
#include <thread>

namespace blender::gpu {
class VKShader;
class VKShaderModule;

/**
 * Vulkan shader compiler.
 *
 * Is used for both single threaded compilation by calling `VKShaderCompiler::compile_module` or
 * batch based compilation.
 */
class VKShaderCompiler : public ShaderCompiler {
 private:
  std::atomic<bool> cache_cleanup_cancel_ = false;
  std::thread cache_cleanup_thread_;

 public:
  VKShaderCompiler();
  ~VKShaderCompiler() override;
  void specialize_shader(const ShaderSpecialization &specialization) override;

  static bool compile_module(VKShader &shader,
                             shaderc_shader_kind stage,
                             VKShaderModule &shader_module);

  static void cache_dir_clear_old();

  /** Publish a complete cache entry even when several Blender processes use the same path. */
  static bool write_cache_file(const std::string &path, const char *data, std::streamsize size);
};
}  // namespace blender::gpu
