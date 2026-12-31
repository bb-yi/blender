/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "vk_shader_module.hh"
#include "vk_backend.hh"
#include "vk_shader.hh"

#include "CLG_log.h"

#include <iomanip>
#include <sstream>

static CLG_LogRef LOG = {"gpu.vulkan"};

namespace blender::gpu {
VKShaderModule::~VKShaderModule()
{
  VKDiscardPool &discard_pool = VKDiscardPool::discard_pool_get();
  if (vk_shader_module != VK_NULL_HANDLE) {
    discard_pool.discard_shader_module(vk_shader_module);
    vk_shader_module = VK_NULL_HANDLE;
  }
}

void VKShaderModule::finalize(StringRefNull name)
{
  BLI_assert(vk_shader_module == VK_NULL_HANDLE);
  if (compilation_result.GetCompilationStatus() != shaderc_compilation_status_success &&
      spirv_binary.is_empty())
  {
    return;
  }

  VkShaderModuleCreateInfo create_info = {};
  create_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  if (!spirv_binary.is_empty()) {
    create_info.codeSize = spirv_binary.size() * sizeof(uint32_t);
    create_info.pCode = spirv_binary.data();
  }
  else {
    create_info.codeSize = (compilation_result.end() - compilation_result.begin()) *
                           sizeof(uint32_t);
    create_info.pCode = compilation_result.begin();
  }

  const VKDevice &device = VKBackend::get().device;
  const VkResult result = device.functions.vkCreateShaderModule(
      device.vk_handle(), &create_info, nullptr, &vk_shader_module);
  if (result != VK_SUCCESS) {
    CLOG_ERROR(&LOG, "vkCreateShaderModule failed for '%s' (VkResult=%d)", name.c_str(), int(result));
    vk_shader_module = VK_NULL_HANDLE;
    compilation_succeeded = false;
    return;
  }
  debug::object_label(vk_shader_module, name.c_str());
}

void VKShaderModule::build_sources_hash(StringRef extra, const bool canonicalize)
{
  BLI_assert(!combined_sources.empty());
  /* Stream DJB2 directly over `combined_sources` and `extra` (matching `hash_string` in
   * BLI_hash.hh) to avoid copying large preprocessed GLSL strings into a temporary buffer.
   * When `canonicalize` is enabled (preprocessed inputs without `__LINE__`), skip blank lines
   * erased by `Shader::run_preprocessor` and `#line`/`//line`/`//ine` directives so variants
   * differing only in erased `#define` lines or line numbers share cached SPIR-V. */
  uint64_t hash = 5381;
  auto hash_char = [&](const char c) { hash = hash * 33 + c; };
  if (!canonicalize) {
    for (char c : combined_sources) {
      hash_char(c);
    }
  }
  else {
    const StringRef src(combined_sources);
    bool prev_line_continued = false;
    int64_t pos = 0;
    const int64_t size = src.size();
    while (pos < size) {
      int64_t line_end = src.find('\n', pos);
      if (line_end == StringRef::not_found) {
        line_end = size;
      }
      StringRef line = src.substr(pos, line_end - pos);
      if (!line.is_empty() && line.back() == '\r') {
        line = line.drop_suffix(1);
      }
      int64_t first_non_ws = 0;
      while (first_non_ws < line.size() &&
             (line[first_non_ws] == ' ' || line[first_non_ws] == '\t'))
      {
        first_non_ws++;
      }
      if (first_non_ws == line.size()) {
        if (prev_line_continued) {
          hash_char('\n');
          prev_line_continued = false;
        }
      }
      else {
        const StringRef trimmed = line.substr(first_non_ws);
        if (!prev_line_continued &&
            (trimmed.startswith("#line ") || trimmed.startswith("//line ") ||
             trimmed.startswith("//ine ")))
        {
          /* Skip line directive (`patch_line_directives` replaces `#l` with `//`, yielding
           * `//ine `). */
        }
        else {
          for (char c : line) {
            hash_char(c);
          }
          hash_char('\n');
          prev_line_continued = (line.back() == '\\');
        }
      }
      pos = line_end + 1;
    }
  }
  for (char c : extra) {
    hash_char(c);
  }
  std::stringstream ss;
  ss << std::setfill('0') << std::setw(sizeof(uint64_t) * 2) << std::hex << hash;
  sources_hash = ss.str();
  BLI_assert(!sources_hash.empty());
}

}  // namespace blender::gpu
