/**
 * @file      check_runner.hpp
 * @brief     Deterministic parallel runner of validation check families
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `run_checks(registry, ctx, opts)` executes the families of a
 * `CheckRegistry<Ctx>` and returns one `ValidationResult`:
 *
 *  - every family (and every part of a partitioned family) writes into
 *    its own private `ValidationResult`; the runner merges them in
 *    registration / part order, stamping the family name on each line.
 *    The merged result is therefore identical for every thread count;
 *  - an exclusive family is a sequence point (all earlier tasks joined,
 *    it runs alone on the calling thread, later families see its edits);
 *  - the tasks run on gtopt's `AdaptiveWorkPool` (`make_solver_work_pool`,
 *    the same pool the AC check and the SDDP passes use), never on an
 *    ad-hoc thread pool.  The pool is created only for a parallel run;
 *  - `threads = 1`, a single task, or a model smaller than
 *    `min_parallel_size` takes the serial path: the families run in
 *    order on the calling thread, exactly like the historical code.
 *
 * Thread safety contract for a check: read-only access to `ctx`, no
 * shared mutable state, every lazy cache built before `run_checks`.
 *
 * `ValidationExecutor` exposes the same pool for an index-parallel loop
 * inside one validator (e.g. the bound check's per-class scans).
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/validation/check_registry.hpp>
#include <gtopt/validation/diagnostic.hpp>

namespace gtopt
{

class AdaptiveWorkPool;

/// Model size below which validation stays serial (pool start-up and
/// task dispatch cost more than the checks).  Unit: the caller's
/// `work_size` (gtopt: elements + stage-blocks).
inline constexpr std::size_t kDefaultMinParallelSize = 2000;

/// Threads of a validation run: `0` = the pool's physical-core target,
/// `1` = serial (the historical path), `N` = at most N workers.
[[nodiscard]] int resolve_validation_threads(int threads) noexcept;

/**
 * @brief Index-parallel executor on a lazily created AdaptiveWorkPool
 *
 * `for_each_index(n, fn)` calls `fn(i)` for every i in [0, n), on the
 * pool when parallel, else in order on the calling thread.  It joins
 * every task before rethrowing the first exception.  Results must go to
 * per-index slots that the caller merges in index order.
 */
class ValidationExecutor
{
public:
  /// @param threads see `resolve_validation_threads`
  /// @param parallel_allowed false forces the serial path (size gate)
  explicit ValidationExecutor(int threads,
                              bool parallel_allowed = true,
                              std::string_view label = "Validation pool");
  ~ValidationExecutor();
  ValidationExecutor(const ValidationExecutor&) = delete;
  ValidationExecutor& operator=(const ValidationExecutor&) = delete;
  ValidationExecutor(ValidationExecutor&&) = delete;
  ValidationExecutor& operator=(ValidationExecutor&&) = delete;

  /// Worker threads a parallel loop may use (1 = serial).
  [[nodiscard]] int threads() const noexcept { return m_threads_; }
  [[nodiscard]] bool parallel() const noexcept { return m_threads_ > 1; }

  /// Run `fn(i)` for i in [0, n); @p order (optional, a permutation of
  /// [0, n)) is the submission order, e.g. most expensive first.
  void for_each_index(std::size_t n,
                      const std::function<void(std::size_t)>& fn,
                      const std::vector<std::size_t>& order = {});

private:
  int m_threads_ {1};
  std::string m_label_ {};
  std::unique_ptr<AdaptiveWorkPool> m_pool_ {};
};

/// Options of one `run_checks` call.
struct CheckRunOptions
{
  int threads {0};  ///< 0 = auto (physical cores), 1 = serial, N = cap
  std::size_t work_size {0};  ///< model size, compared with the threshold
  std::size_t min_parallel_size {kDefaultMinParallelSize};
  bool run_costly {false};  ///< also run `CheckCost::costly` families
  std::string_view pool_label {"Validation pool"};
};

/// Wall time of one family (summed over its parts).
struct CheckTiming
{
  std::string family {};
  double ms {0.0};
  std::size_t parts {1};
  bool skipped {false};  ///< costly family not enabled
};

/// What a `run_checks` call did, for logs, benchmarks and tests.
struct CheckRunReport
{
  std::vector<CheckTiming> timings {};
  int threads {1};  ///< workers used (1 = serial path)
  double wall_ms {0.0};

  /// Families by decreasing time, as "name (x.y ms)" joined by ", ".
  [[nodiscard]] std::string slowest(std::size_t n) const;
};

namespace detail
{

using Clock = std::chrono::steady_clock;

[[nodiscard]] inline double ms_since(Clock::time_point t0) noexcept
{
  return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

/// One unit of work: family @p fam, part @p part (0 for whole families).
struct CheckTask
{
  std::size_t fam {0};
  std::size_t part {0};
  ValidationResult out {};
  double ms {0.0};
};

}  // namespace detail

/**
 * @brief Run the families of @p registry over @p ctx
 *
 * @param report optional: per-family timings and the thread count
 * @return the merged findings, in registration (then part) order
 */
template<typename Ctx>
[[nodiscard]] ValidationResult run_checks(const CheckRegistry<Ctx>& registry,
                                          Ctx& ctx,
                                          const CheckRunOptions& opts = {},
                                          CheckRunReport* report = nullptr)
{
  const auto t_start = detail::Clock::now();
  const auto families = registry.families();
  const bool size_ok = opts.work_size >= opts.min_parallel_size;
  ValidationExecutor exec(opts.threads, size_ok, opts.pool_label);

  std::vector<CheckTiming> timings(families.size());
  for (std::size_t f = 0; f < families.size(); ++f) {
    timings[f].family = families[f].name;
    timings[f].skipped =
        families[f].cost == CheckCost::costly && !opts.run_costly;
  }

  ValidationResult result;
  std::size_t f = 0;
  while (f < families.size()) {
    // ── segment [f, end): non-exclusive families up to a sequence point
    std::size_t end = f;
    while (end < families.size() && !families[end].exclusive()) {
      ++end;
    }
    std::vector<detail::CheckTask> tasks;
    for (std::size_t i = f; i < end; ++i) {
      if (timings[i].skipped) {
        continue;
      }
      const auto& fam = families[i];
      const std::size_t parts =
          fam.partitioned() ? fam.num_parts(std::as_const(ctx)) : 1;
      timings[i].parts = parts;
      for (std::size_t p = 0; p < parts; ++p) {
        tasks.push_back(detail::CheckTask {.fam = i, .part = p});
      }
    }
    const auto run_task = [&](std::size_t k)
    {
      auto& task = tasks[k];
      const auto& fam = families[task.fam];
      const auto t0 = detail::Clock::now();
      if (fam.partitioned()) {
        fam.run_part(task.out, std::as_const(ctx), task.part);
      } else {
        fam.run(task.out, std::as_const(ctx));
      }
      task.ms = detail::ms_since(t0);
    };
    if (exec.parallel() && tasks.size() > 1) {
      exec.for_each_index(tasks.size(), run_task);
    } else {
      for (std::size_t k = 0; k < tasks.size(); ++k) {
        run_task(k);
      }
    }
    for (auto& task : tasks) {
      timings[task.fam].ms += task.ms;
      result.append(std::move(task.out), families[task.fam].name);
    }

    // ── the sequence point itself
    if (end < families.size()) {
      const auto& fam = families[end];
      if (!timings[end].skipped) {
        const auto t0 = detail::Clock::now();
        ValidationResult out;
        fam.run_exclusive(out, ctx);
        timings[end].ms = detail::ms_since(t0);
        result.append(std::move(out), fam.name);
      }
      ++end;
    }
    f = end;
  }

  if (report != nullptr) {
    report->timings = std::move(timings);
    report->threads = exec.threads();
    report->wall_ms = detail::ms_since(t_start);
  }
  return result;
}

}  // namespace gtopt
