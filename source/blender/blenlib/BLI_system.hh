/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <stdio.h>

namespace blender {

/** \file
 * \ingroup bli
 */

int BLI_cpu_support_sse2();
int BLI_cpu_support_sse42();
/**
 * Write a backtrace into a file for systems which support it.
 */
void BLI_system_backtrace_with_os_info(FILE *fp, const void *os_info);
void BLI_system_backtrace(FILE *fp);

/** Get CPU brand, result is to be MEM_delete()-ed. */
char *BLI_cpu_brand_string();

/**
 * Obtain the hostname from the system.
 *
 * This simply determines the host's name, and doesn't do any DNS lookup of any
 * IP address of the machine. As such, it's only usable for identification
 * purposes, and not for reachability over a network.
 *
 * \param buffer: Character buffer to write the hostname into.
 * \param buffer_maxncpy: Size of the character buffer, including trailing '\0'.
 */
void BLI_hostname_get(char *buffer, size_t buffer_maxncpy);

/** Get maximum addressable memory in megabytes. */
size_t BLI_system_memory_max_in_megabytes();
/** Get maximum addressable memory in megabytes (clamped to #INT_MAX). */
int BLI_system_memory_max_in_megabytes_int();
/**
 * The computer's physical memory in bytes, or 0 when the system does not say. Unlike
 * #BLI_system_memory_max_in_megabytes (the address space), this is what a large allocation can use
 * before the system starts swapping.
 */
size_t BLI_system_memory_physical_bytes();
/**
 * Physical memory not in use by applications, the kernel or the memory compressor, in bytes: what a
 * new allocation can get without swapping (caches the system drops are counted as free).
 * macOS: physical - (app + wired + compressed); Linux: MemAvailable capped by cgroup limit;
 * Windows: available physical memory. 0 when the system does not say.
 */
size_t BLI_system_memory_available_bytes();
/**
 * Like #BLI_system_memory_available_bytes, but distinguishes a genuinely measured 0 bytes available
 * (returns true, `*r_bytes = 0`) from an unsupported/failed OS query (returns false).
 */
bool BLI_system_memory_available_bytes_ex(size_t *r_bytes);
/**
 * Current process physical/committed memory footprint in bytes, or 0 when the system does not say.
 */
size_t BLI_system_memory_process_bytes();

/**
 * Ensure the process can open many files simultaneously.
 * This should be called once on application startup, as it is not thread safe.
 */
void BLI_system_max_open_files_ensure();

/* For `getpid`. */
#ifdef WIN32
#  define BLI_SYSTEM_PID_H <process.h>

/**
 * \note Use `void *` for `os_info` since we really do not want to drag Windows.h
 * in to get the proper `typedef`.
 */
void BLI_windows_exception_print_message(const void *os_info);

/**
 * Displays a crash report dialog with options to open the crash log, restart the application, and
 * report a bug. This is based on the `showMessageBox` function in `GHOST_SystemWin32.cc`.
 */
void BLI_windows_exception_show_dialog(const char *filepath_crashlog,
                                       const char *filepath_relaunch,
                                       const char *gpu_name,
                                       const char *build_version);

#else
#  define BLI_SYSTEM_PID_H <unistd.h>
#endif

}  // namespace blender
