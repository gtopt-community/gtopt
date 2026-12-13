/**
 * @file      check_registry.hpp
 * @brief     Named validation check families with a cost class
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A validator is an ordered list of check families registered on a
 * `CheckRegistry<Ctx>`, where `Ctx` is the model being validated
 * (`Planning` for gtopt, the stability case for gtopt-stability).  The
 * registration order is the output order: the runner
 * (`check_runner.hpp`) may execute the families concurrently, but always
 * merges their findings in that order, so the result does not depend on
 * the thread count.
 *
 * A family has one of three forms:
 *
 *  - `run`: one read-only pass over the model;
 *  - `num_parts` + `run_part`: the same pass split into independent parts
 *    (element ranges, (scenario, stage) cells, ...), merged in part
 *    order.  Running the parts 0..n-1 one after the other into one result
 *    must give exactly the unsplit pass;
 *  - `run_exclusive`: a pass that may MODIFY the model (e.g. rescaling
 *    probabilities).  It is a sequence point: every family before it has
 *    finished, and every family after it sees the modified model.
 *
 * Cost class (the "cheap checks by default" rule): `cheap` families
 * always run; `costly` ones only when the caller opts in
 * (`CheckRunOptions::run_costly`).
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/validation/diagnostic.hpp>

namespace gtopt
{

/// Cost class of a check family.
enum class CheckCost : std::uint8_t
{
  cheap,  ///< O(model size), streaming, or done at build: always on
  costly,  ///< expensive (I/O, solves, superlinear): opt-in
};

/// One named check family over a model of type `Ctx`.
template<typename Ctx>
struct CheckFamily
{
  using RunFn = std::function<void(ValidationResult&, const Ctx&)>;
  using NumPartsFn = std::function<std::size_t(const Ctx&)>;
  using RunPartFn =
      std::function<void(ValidationResult&, const Ctx&, std::size_t)>;
  using RunExclusiveFn = std::function<void(ValidationResult&, Ctx&)>;

  std::string name {};  ///< unique id, stamped on its findings
  CheckCost cost {CheckCost::cheap};
  std::string description {};  ///< one line, for docs and `--help`
  RunFn run {};  ///< whole-model pass (read-only)
  NumPartsFn num_parts {};  ///< partitioned form: part count
  RunPartFn run_part {};  ///< partitioned form: one part
  RunExclusiveFn run_exclusive {};  ///< mutating pass (sequence point)

  [[nodiscard]] bool partitioned() const noexcept
  {
    return static_cast<bool>(num_parts) && static_cast<bool>(run_part);
  }
  [[nodiscard]] bool exclusive() const noexcept
  {
    return static_cast<bool>(run_exclusive);
  }
};

/// Ordered, name-unique collection of check families.
template<typename Ctx>
class CheckRegistry
{
public:
  using Family = CheckFamily<Ctx>;

  /// Register @p family at the end.  Throws `std::invalid_argument` on an
  /// empty or duplicate name, or when the family has no (or more than
  /// one) form.
  CheckRegistry& add(Family family)
  {
    if (family.name.empty()) {
      throw std::invalid_argument("CheckRegistry: empty family name");
    }
    if (find(family.name) != nullptr) {
      throw std::invalid_argument("CheckRegistry: duplicate family '"
                                  + family.name + "'");
    }
    const int forms = static_cast<int>(static_cast<bool>(family.run))
        + static_cast<int>(family.partitioned())
        + static_cast<int>(family.exclusive());
    if (forms != 1) {
      throw std::invalid_argument(
          "CheckRegistry: family '" + family.name
          + "' needs exactly one of run, num_parts+run_part, run_exclusive");
    }
    m_families_.push_back(std::move(family));
    return *this;
  }

  /// Shorthand: a whole-model family.
  CheckRegistry& add(std::string name,
                     typename Family::RunFn run,
                     CheckCost cost = CheckCost::cheap,
                     std::string description = {})
  {
    return add(Family {
        .name = std::move(name),
        .cost = cost,
        .description = std::move(description),
        .run = std::move(run),
    });
  }

  [[nodiscard]] std::span<const Family> families() const noexcept
  {
    return m_families_;
  }

  [[nodiscard]] const Family* find(std::string_view name) const noexcept
  {
    const auto it = std::ranges::find(m_families_, name, &Family::name);
    return it == m_families_.end() ? nullptr : &*it;
  }

  [[nodiscard]] std::size_t size() const noexcept { return m_families_.size(); }

private:
  std::vector<Family> m_families_ {};
};

}  // namespace gtopt
