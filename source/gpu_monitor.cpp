/**
 * @file      gpu_monitor.cpp
 * @brief     NVML-backed GpuMonitor implementation (runtime dlopen)
 * @date      Mon Jul 06 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Loads NVML at runtime from ``libnvidia-ml.so.1`` (the versioned SONAME the
 * driver ships — some installs omit the bare ``libnvidia-ml.so`` symlink) and
 * dlsyms just the handful of symbols needed for device count + per-device VRAM
 * / utilisation.  There is NO link-time NVML dependency and NO CUDA-toolkit
 * header dependency, so a GPU-less host or build compiles and runs unchanged:
 * a failed dlopen leaves ``device_count() == 0`` and every query returns
 * nullopt.  We deliberately mirror the discipline in ``solver_registry.cpp``
 * (dlopen the plugin, dlsym optional symbols, degrade gracefully).
 */

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <system_error>

#include <gtopt/gpu_monitor.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/sealed_mode.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <sys/stat.h>
#endif

namespace gtopt
{

namespace
{
constexpr double k_bytes_per_mib = 1024.0 * 1024.0;

// ---- Minimal NVML C ABI (we do not include the NVML headers) --------------
// Opaque device handle; NVML defines it as a pointer.
using nvmlDevice_t = void*;

// NVML's nvmlMemory_t uses `unsigned long long` in its C ABI; match it exactly.
// NOLINTNEXTLINE(google-runtime-int)
struct nvmlMemory_t
{
  unsigned long long total;  // NOLINT(google-runtime-int)
  unsigned long long free;  // NOLINT(google-runtime-int)
  unsigned long long used;  // NOLINT(google-runtime-int)
};

struct nvmlUtilization_t
{
  unsigned int gpu;
  unsigned int memory;
};

constexpr int k_nvml_success = 0;

using nvmlInit_fn = int (*)();
using nvmlShutdown_fn = int (*)();
using nvmlDeviceGetCount_fn = int (*)(unsigned int*);
using nvmlDeviceGetHandleByIndex_fn = int (*)(unsigned int, nvmlDevice_t*);
using nvmlDeviceGetMemoryInfo_fn = int (*)(nvmlDevice_t, nvmlMemory_t*);
using nvmlDeviceGetUtilizationRates_fn = int (*)(nvmlDevice_t,
                                                 nvmlUtilization_t*);
/// Canary of the hardened NVML load (audit 2026-12, P1): every real NVML
/// since the dawn of time exports nvmlSystemGetNVMLVersion.
using nvmlSystemGetNVMLVersion_fn = int (*)(char* version, unsigned int length);
}  // namespace

// ── Hardened NVML location (audit 2026-12, P1) ────────────────────────────
//
// NVML must NEVER be dlopen'd by bare soname: that resolves through
// LD_LIBRARY_PATH / LD_PRELOAD — env-controlled code injection at every
// gtopt startup, with none of the verification the solver plugins get.
// Only absolute candidates in root-owned system directories pass, and the
// loaded library must then identify itself as NVML (canary symbol +
// parseable version string).  Residual: installs that keep the driver
// libraries elsewhere (NixOS, hand-built containers) get "no GPU" from
// this monitor — advisory only, solves are unaffected.

bool nvml_version_string_sane(const std::string_view version) noexcept
{
  // What nvmlSystemGetNVMLVersion reports: 2..4 dot-separated all-decimal
  // components ("535.129.03", "12.535.129.03"), short.
  if (version.empty() || version.size() > 16) {
    return false;
  }
  int components = 1;
  bool digit_seen = false;
  for (const char c : version) {
    if (c == '.') {
      if (!digit_seen) {
        return false;  // empty component ("1..2", leading '.')
      }
      digit_seen = false;
      if (++components > 4) {
        return false;
      }
    } else if (c >= '0' && c <= '9') {
      digit_seen = true;
    } else {
      return false;
    }
  }
  return digit_seen && components >= 2;
}

std::vector<std::filesystem::path> nvml_system_candidates()
{
#if GTOPT_PLATFORM_WINDOWS
  // nvml.dll is loaded from System32 by name (dynlib.hpp: default
  // directories only, never PATH/CWD); no path candidates needed.
  return {};
#else
  constexpr std::string_view k_lib = "libnvidia-ml.so.1";
  std::vector<std::filesystem::path> out = {
      std::filesystem::path {"/usr/lib/x86_64-linux-gnu"}
          / k_lib,  // Debian/Ubuntu
      std::filesystem::path {"/usr/lib64"} / k_lib,  // RHEL/SUSE
      std::filesystem::path {"/usr/lib"} / k_lib,
      std::filesystem::path {"/lib/x86_64-linux-gnu"} / k_lib,
      std::filesystem::path {"/lib64"} / k_lib,
  };
  // CUDA forward-compat packages ship a newer NVML under
  // /usr/local/cuda*/compat.
  std::error_code ec;
  for (const auto& entry :
       std::filesystem::directory_iterator("/usr/local", ec))
  {
    const auto name = entry.path().filename().string();
    if (!name.starts_with("cuda")) {
      continue;
    }
    out.push_back(entry.path() / "compat" / std::string {k_lib});
  }
  return out;
#endif
}

std::string nvml_resolved_file_problem(const std::filesystem::path& resolved)
{
#if GTOPT_PLATFORM_WINDOWS
  std::ignore = resolved;  // see open_nvml: System32-only load by name
  return {};
#else
  struct ::stat st {};
  const auto& rs = resolved.string();
  if (::stat(rs.c_str(), &st) != 0) {
    return std::format("cannot stat {}: {}", rs, std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    return std::format("{} is not a regular file", rs);
  }
  if ((st.st_mode
       & (static_cast<mode_t>(S_IWGRP) | static_cast<mode_t>(S_IWOTH)))
      != 0)
  {
    return std::format("{} is writable by group or others", rs);
  }
  if (st.st_uid != 0) {
    return std::format("{} is owned by uid {}, not root", rs, st.st_uid);
  }
  return {};
#endif
}

std::string nvml_candidate_problem(const std::filesystem::path& path)
{
#if GTOPT_PLATFORM_WINDOWS
  std::ignore = path;  // see open_nvml: System32-only load by name
  return {};
#else
  // The candidate may be a symlink (Debian: libnvidia-ml.so.1 ->
  // libnvidia-ml.so.<driver>): resolve it and demand the target stays
  // inside the system locations before the permission/ownership gate.
  std::error_code ec;
  const auto resolved = std::filesystem::weakly_canonical(path, ec);
  if (ec) {
    return std::format("does not resolve ({})", ec.message());
  }
  const auto& rs = resolved.string();
  const bool allowed = rs.starts_with("/usr/lib/") || rs.starts_with("/lib/")
      || rs.starts_with("/usr/local/cuda/")
      || rs.starts_with("/usr/local/cuda-");
  if (!allowed) {
    return std::format(
        "resolves to {} which is outside the system library "
        "directories",
        rs);
  }
  return nvml_resolved_file_problem(resolved);
#endif
}

/// dlopen'd NVML function table + cached per-device handles (pimpl).
struct GpuMonitor::Nvml
{
  Nvml() = default;
  Nvml(const Nvml&) = delete;
  Nvml& operator=(const Nvml&) = delete;
  Nvml(Nvml&&) = delete;
  Nvml& operator=(Nvml&&) = delete;

  void* handle {nullptr};
  nvmlShutdown_fn shutdown {nullptr};
  nvmlDeviceGetMemoryInfo_fn mem_info {nullptr};
  nvmlDeviceGetUtilizationRates_fn util_rates {nullptr};
  std::vector<nvmlDevice_t> devices;

  ~Nvml()
  {
    if (shutdown != nullptr) {
      shutdown();
    }
    if (handle != nullptr) {
      platform::dynlib_close(handle);
    }
  }
};

/// dlopen NVML, initialise it and resolve the device handles.  Returns an
/// initialised Nvml table on success, or nullptr when NVML is unavailable.
std::shared_ptr<GpuMonitor::Nvml> GpuMonitor::open_nvml(int& out_count)
{
  out_count = 0;
  if (sealed::active()) {
    return nullptr;  // sealed: NVML is not a manifest-listed library
  }

  using platform::dynlib_function;
  void* handle = nullptr;
#if GTOPT_PLATFORM_WINDOWS
  // NVML ships as nvml.dll in System32 with the NVIDIA driver; the
  // platform loader searches default dirs only (never PATH/CWD).
  handle = platform::dynlib_open("nvml.dll");
#else
  // Hardened location (audit 2026-12, P1): absolute system candidates
  // only.  A bare-soname dlopen would resolve through LD_LIBRARY_PATH —
  // env-controlled code injection at every startup, unverified.
  for (const auto& candidate : nvml_system_candidates()) {
    std::error_code ec;
    if (!std::filesystem::exists(candidate, ec) || ec) {
      continue;  // quietly absent
    }
    if (const auto why = nvml_candidate_problem(candidate); !why.empty()) {
      SPDLOG_DEBUG(
          "GpuMonitor: NVML candidate {} refused: {}", candidate.string(), why);
      continue;
    }
    handle = platform::dynlib_open(candidate, platform::dynlib_now_local);
    if (handle != nullptr) {
      break;
    }
    SPDLOG_DEBUG("GpuMonitor: dlopen {} failed: {}",
                 candidate.string(),
                 platform::dynlib_last_error());
  }
#endif
  if (handle == nullptr) {
    return nullptr;  // no driver / GPU-less host — behave as before
  }

  auto tbl = std::make_shared<GpuMonitor::Nvml>();
  tbl->handle = handle;
  tbl->shutdown = dynlib_function<nvmlShutdown_fn>(handle, "nvmlShutdown");
  tbl->mem_info = dynlib_function<nvmlDeviceGetMemoryInfo_fn>(
      handle, "nvmlDeviceGetMemoryInfo");
  tbl->util_rates = dynlib_function<nvmlDeviceGetUtilizationRates_fn>(
      handle, "nvmlDeviceGetUtilizationRates");

  // Canary: whatever we loaded must identify as NVML — the version query
  // must exist and report a parseable version — before its symbols are
  // trusted with device handles.
  auto* version_fn = dynlib_function<nvmlSystemGetNVMLVersion_fn>(
      handle, "nvmlSystemGetNVMLVersion");
  std::array<char, 32> version {};
  // Bounded: the version is read up to the first NUL inside the buffer,
  // never past it (a library that fills all 32 bytes is just "not sane").
  if (version_fn == nullptr
      || version_fn(version.data(), static_cast<unsigned>(version.size()))
          != k_nvml_success
      || !nvml_version_string_sane(
          std::string_view {version.begin(), std::ranges::find(version, '\0')}))
  {
    SPDLOG_DEBUG(
        "GpuMonitor: the loaded library failed the NVML canary "
        "check (nvmlSystemGetNVMLVersion)");
    return nullptr;  // handle closed by ~Nvml
  }
  SPDLOG_DEBUG(
      "GpuMonitor: loaded NVML {}",
      std::string_view {version.begin(), std::ranges::find(version, '\0')});

  auto* init = dynlib_function<nvmlInit_fn>(handle, "nvmlInit_v2");
  auto* get_count =
      dynlib_function<nvmlDeviceGetCount_fn>(handle, "nvmlDeviceGetCount_v2");
  auto* get_handle = dynlib_function<nvmlDeviceGetHandleByIndex_fn>(
      handle, "nvmlDeviceGetHandleByIndex_v2");

  if (init == nullptr || get_count == nullptr || get_handle == nullptr
      || tbl->mem_info == nullptr)
  {
    return nullptr;  // handle closed by ~Nvml
  }
  if (init() != k_nvml_success) {
    return nullptr;
  }

  unsigned int count = 0;
  if (get_count(&count) != k_nvml_success || count == 0) {
    return nullptr;
  }
  tbl->devices.resize(count, nullptr);
  for (unsigned int i = 0; i < count; ++i) {
    nvmlDevice_t dev = nullptr;
    if (get_handle(i, &dev) == k_nvml_success) {
      tbl->devices[i] = dev;
    }
  }
  out_count = static_cast<int>(count);
  return tbl;
}

int GpuMonitor::probe_device_count() noexcept
{
  try {
    int count = 0;
    const auto tbl = open_nvml(count);  // ~Nvml shuts NVML down again
    return (tbl != nullptr) ? count : 0;
  } catch (...) {
    return 0;
  }
}

void GpuMonitor::start()
{
  if (running_.exchange(true, std::memory_order_acq_rel)) {
    return;  // already started
  }
  int count = 0;
  nvml_ = open_nvml(count);
  device_count_.store(count, std::memory_order_relaxed);
  {
    const std::scoped_lock lock(states_mutex_);
    states_.assign(static_cast<std::size_t>(count), GpuDeviceState {});
    for (int i = 0; i < count; ++i) {
      states_[static_cast<std::size_t>(i)].index = i;
    }
  }
  if (count == 0) {
    running_.store(false, std::memory_order_relaxed);
    return;  // no GPU — no sampling thread
  }
  SPDLOG_INFO("GpuMonitor: NVML loaded, {} CUDA device(s) visible", count);
  sample_once();  // seed values before the first admission decision

  monitor_thread_ = std::jthread(
      [this](const std::stop_token& stop)
      {
        while (running_.load(std::memory_order_relaxed)
               && !stop.stop_requested()) {
          std::unique_lock lock(stop_mutex_);
          if (stop_cv_.wait_for(lock,
                                monitor_interval_,
                                [&]
                                {
                                  return !running_.load(
                                             std::memory_order_relaxed)
                                      || stop.stop_requested();
                                }))
          {
            break;
          }
          lock.unlock();
          sample_once();
        }
      });
}

void GpuMonitor::stop() noexcept
{
  request_stop();
  notify_stop();
  if (monitor_thread_.joinable()) {
    monitor_thread_.join();
  }
  nvml_.reset();
}

void GpuMonitor::sample_once() noexcept
{
  const auto tbl = nvml_;
  if (!tbl) {
    return;
  }
  const int count = device_count_.load(std::memory_order_relaxed);
  for (int i = 0; i < count; ++i) {
    nvmlDevice_t dev = tbl->devices[static_cast<std::size_t>(i)];
    if (dev == nullptr) {
      continue;
    }
    GpuDeviceState st;
    st.index = i;
    nvmlMemory_t mem {};
    if (tbl->mem_info(dev, &mem) == k_nvml_success) {
      st.vram_total_mib = static_cast<double>(mem.total) / k_bytes_per_mib;
      st.vram_free_mib = static_cast<double>(mem.free) / k_bytes_per_mib;
    }
    if (tbl->util_rates != nullptr) {
      nvmlUtilization_t util {};
      if (tbl->util_rates(dev, &util) == k_nvml_success) {
        st.util_pct = static_cast<double>(util.gpu);
      }
    }
    const std::scoped_lock lock(states_mutex_);
    if (static_cast<std::size_t>(i) < states_.size()) {
      states_[static_cast<std::size_t>(i)] = st;
    }
  }
}

std::optional<GpuDeviceState> GpuMonitor::device(int index) const noexcept
{
  const std::scoped_lock lock(states_mutex_);
  if (index < 0 || static_cast<std::size_t>(index) >= states_.size()) {
    return std::nullopt;
  }
  return states_[static_cast<std::size_t>(index)];
}

std::optional<int> GpuMonitor::least_loaded_device() const noexcept
{
  const std::scoped_lock lock(states_mutex_);
  if (states_.empty()) {
    return std::nullopt;
  }
  int best = 0;
  double best_free = -1.0;
  for (std::size_t i = 0; i < states_.size(); ++i) {
    if (states_[i].vram_free_mib > best_free) {
      best_free = states_[i].vram_free_mib;
      best = static_cast<int>(i);
    }
  }
  return best;
}

}  // namespace gtopt
