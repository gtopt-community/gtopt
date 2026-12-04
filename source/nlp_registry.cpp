/**
 * @file      nlp_registry.cpp
 * @brief     Registry of runtime-loaded NLP plugins (see nlp_registry.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>

#include <dlfcn.h>
#include <gtopt/build_info.hpp>
#include <gtopt/nlp_registry.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/solver_registry.hpp>
#include <spdlog/spdlog.h>
#include <unistd.h>

namespace gtopt
{

namespace
{

using abi_fn = int (*)();
using name_fn = const char* (*)();
using names_fn = const char* const* (*)();
using create_fn = NlpBackend* (*)(const char*);

[[nodiscard]] std::filesystem::path exe_directory()
{
  std::array<char, 4096> buf {};
  const auto len = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
  if (len <= 0) {
    return {};
  }
  buf[static_cast<std::size_t>(len)] = '\0';
  return std::filesystem::path(buf.data()).parent_path();
}

/// min (x0 − 1)² + (x1 − 2)²  s.t.  x0 + x1 ≤ 2:  x* = (0.5, 1.5).
class ProbeNlp final : public NlpProblem
{
public:
  [[nodiscard]] int num_vars() const override { return 2; }
  [[nodiscard]] int num_cons() const override { return 1; }
  void bounds(std::span<double> x_l,
              std::span<double> x_u,
              std::span<double> g_l,
              std::span<double> g_u) const override
  {
    x_l[0] = x_l[1] = -10.0;
    x_u[0] = x_u[1] = 10.0;
    g_l[0] = -1e20;
    g_u[0] = 2.0;
  }
  [[nodiscard]] std::pair<std::span<const int>, std::span<const int>>
  jacobian_structure() const override
  {
    return {m_jr_, m_jc_};
  }
  [[nodiscard]] std::pair<std::span<const int>, std::span<const int>>
  hessian_structure() const override
  {
    return {m_hr_, m_hc_};
  }
  [[nodiscard]] bool eval_f(std::span<const double> x, double& f) const override
  {
    f = ((x[0] - 1.0) * (x[0] - 1.0)) + ((x[1] - 2.0) * (x[1] - 2.0));
    return true;
  }
  [[nodiscard]] bool eval_grad_f(std::span<const double> x,
                                 std::span<double> g) const override
  {
    g[0] = 2.0 * (x[0] - 1.0);
    g[1] = 2.0 * (x[1] - 2.0);
    return true;
  }
  [[nodiscard]] bool eval_g(std::span<const double> x,
                            std::span<double> g) const override
  {
    g[0] = x[0] + x[1];
    return true;
  }
  [[nodiscard]] bool eval_jac_g(std::span<const double> /*x*/,
                                std::span<double> v) const override
  {
    v[0] = v[1] = 1.0;
    return true;
  }
  [[nodiscard]] bool eval_hessian(std::span<const double> /*x*/,
                                  double sigma,
                                  std::span<const double> /*lambda*/,
                                  std::span<double> v) const override
  {
    v[0] = v[1] = 2.0 * sigma;
    return true;
  }

private:
  std::array<int, 2> m_jr_ {0, 0};
  std::array<int, 2> m_jc_ {0, 1};
  std::array<int, 2> m_hr_ {0, 1};
  std::array<int, 2> m_hc_ {0, 1};
};

}  // namespace

struct NlpRegistry::Plugin
{
  std::filesystem::path path;
  void* handle {nullptr};
  create_fn create {nullptr};
  std::vector<std::string> names;
  std::vector<std::string> probed;  ///< names whose probe passed
  std::vector<std::string> failed;  ///< names whose probe failed
  std::string version;
};

NlpRegistry& NlpRegistry::instance()
{
  static NlpRegistry registry;
  return registry;
}

NlpRegistry::NlpRegistry()
{
  // Sealed: the install's plugin directory only ($GTOPT_PLUGIN_DIR only
  // inside the install); every file is verified when it is loaded.
  if (sealed::active()) {
    const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
    const auto& trusted = sealed::running_trusted_files();
    for (const auto& dir :
         sealed::plugin_search_dirs(env != nullptr ? env : "",
                                    exe_directory(),
                                    trusted ? &*trusted : nullptr))
    {
      discover_plugins(dir);
    }
    return;
  }
  if (const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
      env != nullptr && *env != '\0')
  {
    discover_plugins(env);
  }
  if (const auto exe = exe_directory(); !exe.empty()) {
    discover_plugins(exe / ".." / "lib" / "gtopt" / "plugins");
    discover_plugins(exe / "plugins");
    discover_plugins(exe / ".." / "plugins");
    discover_plugins(exe);
  }
  discover_plugins("/usr/local/lib/gtopt/plugins");
}

// Plugins stay loaded for the process lifetime (backends may outlive a
// registry reset in tests; dlclose at exit buys nothing).
NlpRegistry::~NlpRegistry() = default;

void NlpRegistry::discover_plugins(const std::filesystem::path& dir)
{
  const std::scoped_lock lock(m_mutex_);
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(dir, ec);
  const auto& d = ec ? dir : canon;
  m_searched_.push_back(d.string());
  if (!std::filesystem::is_directory(d, ec)) {
    return;
  }
  for (const auto& e : std::filesystem::directory_iterator(d, ec)) {
    const auto fn = e.path().filename().string();
    if (!e.is_regular_file() || !fn.starts_with("libgtopt_nlp_")
        || !fn.ends_with(".so"))
    {
      continue;
    }
    const auto p = std::filesystem::weakly_canonical(e.path(), ec);
    const auto& path = ec ? e.path() : p;
    const auto known = [&](const auto& q) { return q == path; };
    if (std::ranges::none_of(m_pending_, known)
        && std::ranges::none_of(
            m_plugins_, [&](const auto& pl) { return pl->path == path; }))
    {
      m_pending_.push_back(path);
    }
  }
}

bool NlpRegistry::load(const std::filesystem::path& path)
{
  const auto policy = SolverRegistry::plugin_check_policy();
  const auto refuse = [&](std::string msg)
  {
    SPDLOG_WARN("{}", msg);
    m_errors_.push_back(std::move(msg));
    return false;
  };
  // Sealed: an unlisted file is refused before any check below opens or
  // parses it (the hash is verified at dlopen).
  if (sealed::active()) {
    if (const auto why = sealed::running_listing_problem(path); !why.empty()) {
      return refuse(sealed::load_refusal("NLP plugin", path, why));
    }
  }
  if (auto why = insecure_plugin_location(path); !why.empty()) {
    return refuse(std::format(
        "NLP plugin {} {}: {}", path.string(), k_plugin_refused_marker, why));
  }
  if (const auto elf = read_elf_identity(path)) {
    const auto manifest = read_build_id_manifest(path);
    const auto d = check_plugin_build_id(
        path.string(),
        manifest ? std::optional<std::string_view> {*manifest} : std::nullopt,
        elf->build_id.empty() ? std::nullopt
                              : std::optional<std::string_view> {elf->build_id},
        policy);
    if (d.verdict == IntegrityVerdict::refuse) {
      return refuse(d.message);
    }
    if (d.verdict == IntegrityVerdict::warn) {
      SPDLOG_WARN("{}", d.message);
    }
  }
  void* h = nullptr;
  if (sealed::active()) {
    // Verified against the signed install manifest, loaded from the
    // verified descriptor (include/gtopt/sealed_loader.hpp).
    auto verified = sealed::dlopen_running(path, RTLD_NOW | RTLD_LOCAL);
    if (!verified) {
      return refuse(sealed::load_refusal("NLP plugin", path, verified.error()));
    }
    h = *verified;
  } else {
    h = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  }
  if (h == nullptr) {
    const char* err = ::dlerror();
    return refuse(std::format("NLP plugin {}: dlopen failed: {}",
                              path.string(),
                              err != nullptr ? err : "?"));
  }
  const auto sym = [&](const char* name) { return ::dlsym(h, name); };
  // dlsym returns void*; POSIX guarantees the object-to-function
  // pointer conversion, which C++ only spells as reinterpret_cast.
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  auto* abi = reinterpret_cast<abi_fn>(sym("gtopt_nlp_abi_version"));
  auto* tag = reinterpret_cast<name_fn>(sym("gtopt_plugin_build_tag"));
  auto* names = reinterpret_cast<names_fn>(sym("gtopt_nlp_names"));
  auto* create = reinterpret_cast<create_fn>(sym("gtopt_create_nlp_backend"));
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  // A refused plugin is never dlclose()d (the SolverRegistry policy,
  // solver_registry.cpp: handles stay open for the process lifetime).
  // dlopen already ran the initialisers of the plugin and its
  // dependencies, and some install process-wide hooks that point into
  // their code: UCX's libucm patches malloc / mmap (an MPI-built MUMPS
  // under Ipopt pulls it in), so unmapping it is a SIGSEGV at the next
  // hooked call.  The handle stays mapped; its entry points are unused.
  if (abi == nullptr || names == nullptr || create == nullptr) {
    return refuse(std::format("NLP plugin {}: missing gtopt_nlp_* entry points",
                              path.string()));
  }
  if (abi() != k_nlp_abi_version) {
    const int got = abi();
    return refuse(std::format("NLP plugin {} {}: ABI version {} (expected {})",
                              path.string(),
                              k_plugin_refused_marker,
                              got,
                              k_nlp_abi_version));
  }
  const char* t = tag != nullptr ? tag() : nullptr;
  const auto d = check_plugin_build_tag(
      path.string(),
      build_info().build_tag,
      t != nullptr ? std::optional<std::string_view> {t} : std::nullopt,
      policy);
  if (d.verdict == IntegrityVerdict::refuse) {
    return refuse(d.message);  // kept mapped, see above
  }
  if (d.verdict == IntegrityVerdict::warn) {
    SPDLOG_WARN("{}", d.message);
  }
  auto pl = std::make_unique<Plugin>();
  pl->path = path;
  pl->handle = h;
  pl->create = create;
  for (const char* const* n = names(); n != nullptr && *n != nullptr; ++n) {
    pl->names.emplace_back(*n);
  }
  m_plugins_.push_back(std::move(pl));
  return true;
}

void NlpRegistry::load_pending()
{
  const auto pending = std::exchange(m_pending_, {});
  for (const auto& p : pending) {
    std::ignore = load(p);
  }
}

NlpProbeResult probe_nlp_backend(NlpBackend* (*create)(const char*),
                                 const std::string& name) noexcept
{
  NlpProbeResult res {.ok = false, .why = {}, .version = {}};
  try {
    res.why = "no backend created";
    const std::unique_ptr<NlpBackend> b {create(name.c_str())};
    if (b) {
      const ProbeNlp nlp;
      const auto r = b->solve(nlp, {}, {});
      res.ok =
          (r.status == NlpStatus::optimal || r.status == NlpStatus::acceptable)
          && r.point.x.size() == 2 && std::abs(r.point.x[0] - 0.5) < 1e-5
          && std::abs(r.point.x[1] - 1.5) < 1e-5;
      res.why = std::format(
          "probe NLP status {} ({})", static_cast<int>(r.status), r.message);
      res.version = b->version();
    }
  } catch (const std::exception& e) {
    res.ok = false;
    res.why = std::string {"the plugin threw: "} + e.what();
  } catch (...) {
    res.ok = false;
    res.why = "the plugin threw a non-standard exception";
  }
  return res;
}

bool NlpRegistry::probe(Plugin& plugin, const std::string& name)
{
  if (std::ranges::contains(plugin.probed, name)) {
    return true;
  }
  if (std::ranges::contains(plugin.failed, name)) {
    return false;
  }
  auto res = probe_nlp_backend(plugin.create, name);
  if (!res.version.empty()) {
    plugin.version = std::move(res.version);
  }
  if (res.ok) {
    plugin.probed.push_back(name);
  } else {
    plugin.failed.push_back(name);
    auto msg = std::format(
        "NLP solver '{}' ({}) {}: validation probe failed: "
        "{}",
        name,
        plugin.path.string(),
        k_plugin_refused_marker,
        res.why);
    SPDLOG_WARN("{}", msg);
    m_errors_.push_back(std::move(msg));
  }
  return res.ok;
}

std::vector<std::string> NlpRegistry::available()
{
  const std::scoped_lock lock(m_mutex_);
  load_pending();
  std::vector<std::string> out;
  for (auto& pl : m_plugins_) {
    for (const auto& n : pl->names) {
      if (probe(*pl, n) && !std::ranges::contains(out, n)) {
        out.push_back(n);
      }
    }
  }
  return out;
}

bool NlpRegistry::has(const std::string& name)
{
  return std::ranges::contains(available(), name);
}

std::unique_ptr<NlpBackend> NlpRegistry::create(const std::string& name)
{
  const std::scoped_lock lock(m_mutex_);
  load_pending();
  for (auto& pl : m_plugins_) {
    if (std::ranges::contains(pl->names, name) && probe(*pl, name)) {
      // The plugin may throw: report it as "unavailable", never let it
      // escape the registry.
      try {
        return std::unique_ptr<NlpBackend> {pl->create(name.c_str())};
      } catch (const std::exception& e) {
        m_errors_.push_back(
            std::format("NLP solver '{}' ({}): create failed: {}",
                        name,
                        pl->path.string(),
                        e.what()));
        return nullptr;
      } catch (...) {
        m_errors_.push_back(std::format(
            "NLP solver '{}' ({}): create threw a non-standard exception",
            name,
            pl->path.string()));
        return nullptr;
      }
    }
  }
  return nullptr;
}

std::vector<std::string> NlpRegistry::load_errors() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_errors_;
}

std::vector<std::string> NlpRegistry::searched_directories() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_searched_;
}

void print_nlp_solvers(std::ostream& out)
{
  auto& reg = NlpRegistry::instance();
  const auto names = reg.available();
  if (names.empty()) {
    out << "\nNo NLP solver plugins (libgtopt_nlp_*.so) found: AC-OPF uses "
           "the SLP route (ac_opf_solver = slp).\n";
  } else {
    // one bare name per line, like the LP block
    out << "\nAvailable NLP solvers (kind nlp):\n";
    for (const auto& n : names) {
      out << "  " << n << '\n';
    }
    if (auto b = reg.create(names.front())) {
      out << "  (" << b->name() << ' ' << b->version() << "; linear solvers:";
      for (const auto& ls : b->linear_solvers()) {
        out << ' ' << ls
            << (b->concurrency(ls) == NlpConcurrency::serialized
                    ? "[serialized]"
                    : "[parallel]");
      }
      out << ")\n";
    }
  }
  for (const auto& e : reg.load_errors()) {
    out << "  NLP plugin error: " << e << '\n';
  }
}

}  // namespace gtopt
