/**
 * @file      cuda_gpu_probe.hpp
 * @brief     Detect a usable NVIDIA GPU through the CUDA driver API.
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Used by the cuOpt plugin to fail with a clear "no NVIDIA GPU" message
 * instead of the cryptic `cuOptSolve failed with status 4` it gets from
 * cuOpt on a GPU-less host.  No CUDA headers: the driver library
 * (`libcuda.so.1`) is dlopen'd and the three entry points needed are
 * declared here with their minimal C signatures (`CUresult` is an `int`
 * enum, `CUDA_SUCCESS == 0`).
 *
 * The library loader is injectable (`CudaDriverLoader`) so the no-library,
 * `cuInit`-failure and zero-device paths can be unit-tested on any host.
 */

#pragma once

#include <format>
#include <optional>
#include <string>

#if __has_include(<dlfcn.h>)
#  include <dlfcn.h>
#endif

namespace gtopt
{

/// `CUresult cuInit(unsigned int Flags)`.
using cuda_init_fn = int (*)(unsigned int);
/// `CUresult cuDeviceGetCount(int* count)`.
using cuda_device_get_count_fn = int (*)(int*);
/// `CUresult cuGetErrorName(CUresult error, const char** pStr)` (optional).
using cuda_get_error_name_fn = int (*)(int, const char**);

/// How `probe_cuda_gpu` reaches the CUDA driver library.
struct CudaDriverLoader
{
  /// Open the library @p name; `nullptr` when it cannot be loaded.
  void* (*open)(const char* name) = nullptr;
  /// Resolve @p symbol in @p handle; `nullptr` when absent.
  void* (*symbol)(void* handle, const char* symbol) = nullptr;
};

/// The real loader: `dlopen(RTLD_NOW | RTLD_LOCAL)` / `dlsym`.  The handle
/// is never closed (unloading an initialised CUDA driver is unsafe, and
/// cuOpt loads the same library anyway).
[[nodiscard]] inline CudaDriverLoader default_cuda_driver_loader() noexcept
{
#if __has_include(<dlfcn.h>)
  return {
      .open = [](const char* name) -> void*
      { return ::dlopen(name, RTLD_NOW | RTLD_LOCAL); },
      .symbol = [](void* handle, const char* symbol) -> void*
      { return ::dlsym(handle, symbol); },
  };
#else
  return {
      .open = [](const char*) -> void* { return nullptr; },
      .symbol = [](void*, const char*) -> void* { return nullptr; },
  };
#endif
}

/// Name of the CUDA driver library probed.
inline constexpr const char* k_cuda_driver_library = "libcuda.so.1";

/// Check that the CUDA driver loads, initialises and sees >= 1 device.
///
/// @return `std::nullopt` when a GPU is usable, otherwise the reason, e.g.
///   "CUDA driver libcuda.so.1 not found", "cuInit failed: 100
///   (CUDA_ERROR_NO_DEVICE)" or "0 CUDA devices".
[[nodiscard]] inline std::optional<std::string> probe_cuda_gpu(
    const CudaDriverLoader& loader = default_cuda_driver_loader())
{
  void* const lib =
      loader.open != nullptr ? loader.open(k_cuda_driver_library) : nullptr;
  if (lib == nullptr) {
    return std::format("CUDA driver {} not found", k_cuda_driver_library);
  }

  const auto resolve = [&](const char* name)
  { return loader.symbol != nullptr ? loader.symbol(lib, name) : nullptr; };
  // POSIX dlsym returns an object pointer that holds a function address.
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto cu_init = reinterpret_cast<cuda_init_fn>(resolve("cuInit"));
  const auto cu_count =
      reinterpret_cast<cuda_device_get_count_fn>(resolve("cuDeviceGetCount"));
  const auto cu_error_name =
      reinterpret_cast<cuda_get_error_name_fn>(resolve("cuGetErrorName"));
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  if (cu_init == nullptr || cu_count == nullptr) {
    return std::format("CUDA driver {} lacks cuInit / cuDeviceGetCount",
                       k_cuda_driver_library);
  }
  const auto error_text = [&](int rc)
  {
    const char* name = nullptr;
    if (cu_error_name != nullptr && cu_error_name(rc, &name) == 0
        && name != nullptr)
    {
      return std::format("{} ({})", rc, name);
    }
    return std::format("{}", rc);
  };

  if (const int rc = cu_init(0); rc != 0) {
    return std::format("cuInit failed: {}", error_text(rc));
  }
  int count = 0;
  if (const int rc = cu_count(&count); rc != 0) {
    return std::format("cuDeviceGetCount failed: {}", error_text(rc));
  }
  if (count <= 0) {
    return std::format("{} CUDA devices", count < 0 ? 0 : count);
  }
  return std::nullopt;
}

/// The full user-facing message for a `probe_cuda_gpu` failure @p reason.
[[nodiscard]] inline std::string no_gpu_message(const std::string& reason)
{
  return std::format("cuOpt: no NVIDIA GPU available on this host ({})",
                     reason);
}

}  // namespace gtopt
