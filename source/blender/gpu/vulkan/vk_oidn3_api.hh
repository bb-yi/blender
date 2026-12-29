/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#pragma once

#include "oidn3/oidn.h"

#if OIDN_VERSION_MAJOR != 3 || !defined(OIDN_DEVICE_VULKAN) || !defined(OIDN_TEXTURE) || \
    !defined(OIDN_FILTER_RT) || defined(OIDN_API_NAMESPACE) || defined(OIDN_DEVICE_SYCL)
#  error "Use the Vulkan-only OIDN 3 SDK with the RT filter and unprefixed C API"
#endif

namespace blender::gpu {

/** Never link the C symbols directly. The compositor uses the OIDN 2 ABI in the same process. */
#define OIDN3_API_SYMBOLS(F) \
  F(oidnIsVulkanDeviceSupported) \
  F(oidnNewVulkanDevice) \
  F(oidnSetDeviceBool) \
  F(oidnSetDeviceInt) \
  F(oidnGetDeviceInt) \
  F(oidnSetDeviceErrorFunction) \
  F(oidnGetDeviceError) \
  F(oidnCommitDevice) \
  F(oidnSyncDevice) \
  F(oidnReleaseDevice) \
  F(oidnNewSharedTextureFromVulkan) \
  F(oidnReleaseTexture) \
  F(oidnNewFilter) \
  F(oidnSetFilterTexture) \
  F(oidnSetFilterBool) \
  F(oidnSetFilterInt) \
  F(oidnSetFilterFloat) \
  F(oidnSetFilterFloat2) \
  F(oidnUnsetFilterParam) \
  F(oidnCommitFilter) \
  F(oidnExecuteVulkanFilterAsync) \
  F(oidnReleaseFilter)

struct OIDN3API {
#define OIDN3_DECLARE(name) decltype(&::name) name = nullptr;
  OIDN3_API_SYMBOLS(OIDN3_DECLARE)
#undef OIDN3_DECLARE
};

/** Request only after the Vulkan backend has initialized. A failed load is cached. */
const OIDN3API *oidn3_api();

}  // namespace blender::gpu
