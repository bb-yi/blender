/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "vk_oidn3_api.hh"

#include <bit>
#include <cstdio>
#include <optional>
#include <string>

#include "BLI_winstuff.hh"

namespace blender::gpu {

const OIDN3API *oidn3_api()
{
  static const std::optional<OIDN3API> api = []() -> std::optional<OIDN3API> {
    /* The SDK reuses the process Vulkan loader by name. Reject its optional path
     * override so it cannot select a different loader for Blender's device. */
    if (GetEnvironmentVariableW(L"OIDN_VULKAN_LIBRARY", nullptr, 0) != 0 ||
        GetModuleHandleW(L"vulkan-1.dll") == nullptr)
    {
      fprintf(stderr, "OIDN 3 requires Blender's existing Vulkan loader.\n");
      return std::nullopt;
    }
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (n == 0 || n >= path.size()) {
      return std::nullopt;
    }
    path.resize(n);
    const size_t end = path.find_last_of(L"\\/");
    if (end == std::wstring::npos) {
      return std::nullopt;
    }
    path.resize(end + 1);
    path += L"blender.shared\\oidn3\\";
    auto load = [&](const wchar_t *name) -> HMODULE {
      const std::wstring file = path + name;
      const HMODULE module = LoadLibraryExW(file.c_str(),
                                           nullptr,
                                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                               LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!module) {
        fprintf(stderr, "OIDN 3 could not load %ls (Windows error %lu).\n", name, GetLastError());
      }
      return module;
    };

    /* Preload the device with the same restricted dependency search as the API.
     * The SDK subsequently acquires it again by absolute path during its own initialization. */
    const HMODULE device = load(L"BlenderOIDN3_device_vulkan.dll");
    if (!device) {
      return std::nullopt;
    }
    const HMODULE library = load(L"BlenderOIDN3.dll");
    if (!library) {
      FreeLibrary(device);
      return std::nullopt;
    }
    OIDN3API result;
    const std::string init = "oidn_init_module_device_vulkan_v" + std::to_string(OIDN_VERSION);
    bool valid = GetProcAddress(device, init.c_str()) != nullptr;
#define OIDN3_LOAD(name) \
    result.name = std::bit_cast<decltype(result.name)>(GetProcAddress(library, #name)); \
    valid &= result.name != nullptr;
    OIDN3_API_SYMBOLS(OIDN3_LOAD)
#undef OIDN3_LOAD
    if (!valid) {
      fprintf(stderr, "OIDN 3 library and SDK versions do not match.\n");
      FreeLibrary(library);
      FreeLibrary(device);
      return std::nullopt;
    }
    /* Keep the modules loaded for the process lifetime, like the SDK's module loader.
     * Individual filters and devices are released with their Vulkan owners. */
    return result;
  }();
  return api ? &*api : nullptr;
}

}  // namespace blender::gpu
