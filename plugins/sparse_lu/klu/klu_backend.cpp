/**
 * @file      klu_backend.cpp
 * @brief     SuiteSparse KLU backend plugin of the sparse LU layer
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `libgtopt_sparse_lu_klu.so`, dynamically linked to libklu (LGPL-2.1+).
 * Symbolic = `klu_symbolic` (BTF + AMD), only read by klu_factor /
 * klu_refactor / klu_solve, so it is shared across threads; Numeric =
 * its own `klu_common` + `klu_numeric` (KLU keeps no global state; the
 * SuiteSparse_config function table is only read).  `refactor` is
 * klu_refactor (no allocation); a pivot sequence that no longer fits
 * (rcond below 1e-14) reports `tiny_pivot` so the caller re-factors.
 */

#include <cstddef>
#include <memory>
#include <new>

#include <gtopt/sparse_lu_backend.hpp>
#include <klu.h>

namespace
{

using gtopt::sparse_lu::Backend;
using gtopt::sparse_lu::Options;
using gtopt::sparse_lu::Pattern;
using gtopt::sparse_lu::Status;
using gtopt::sparse_lu::Symbolic;

struct Sym
{
  klu_symbolic* s {nullptr};
  std::size_t bytes {0};
};

struct Num
{
  klu_common c {};
  klu_numeric* f {nullptr};
  /// the last factor / refactor succeeded: `solve` may use `f`
  bool factored {false};
  int* ap {nullptr};
  int* ai {nullptr};
  int n {0};
};

Status status_of(const klu_common& c)
{
  switch (c.status) {
    case KLU_OK:
      return Status::ok;
    case KLU_SINGULAR:
      return Status::singular;
    case KLU_OUT_OF_MEMORY:
      return Status::out_of_memory;
    case KLU_INVALID:
      return Status::invalid;
    default:
      return Status::failed;
  }
}

Status analyze(const Pattern& p,
               const Options& /*o*/,
               void** out,
               int* index) noexcept
{
  klu_common c {};
  klu_defaults(&c);
  auto* s = klu_analyze(p.n,
                        const_cast<int*>(p.col_ptr.data()),  // NOLINT
                        const_cast<int*>(p.row_idx.data()),  // NOLINT
                        &c);
  if (s == nullptr) {
    *index = c.singular_col < p.n ? c.singular_col : -1;
    return status_of(c) == Status::ok ? Status::failed : status_of(c);
  }
  std::unique_ptr<Sym> sym {new (std::nothrow) Sym {
      .s = s,
      .bytes = c.memusage,
  }};
  if (!sym) {
    klu_free_symbolic(&s, &c);
    return Status::out_of_memory;
  }
  *out = sym.release();
  return Status::ok;
}

void free_symbolic(void* sp) noexcept
{
  const std::unique_ptr<Sym> sym {static_cast<Sym*>(sp)};
  klu_common c {};
  klu_defaults(&c);
  klu_free_symbolic(&sym->s, &c);
}

std::size_t symbolic_bytes(const void* sp) noexcept
{
  return sizeof(Sym) + static_cast<const Sym*>(sp)->bytes;
}

Status create(const Pattern& p,
              const Options& o,
              const void* /*s*/,
              void** out) noexcept
{
  std::unique_ptr<Num> num {new (std::nothrow) Num {}};
  if (!num) {
    return Status::out_of_memory;
  }
  klu_defaults(&num->c);
  num->c.tol = o.pivot_threshold;
  num->ap = const_cast<int*>(p.col_ptr.data());  // NOLINT
  num->ai = const_cast<int*>(p.row_idx.data());  // NOLINT
  num->n = p.n;
  *out = num.release();
  return Status::ok;
}

Status factor(const void* sp,
              void* np,
              const double* values,
              int* index) noexcept
{
  const auto* sym = static_cast<const Sym*>(sp);
  auto* num = static_cast<Num*>(np);
  num->factored = false;
  if (num->f != nullptr) {
    klu_free_numeric(&num->f, &num->c);
  }
  num->f = klu_factor(num->ap,
                      num->ai,
                      const_cast<double*>(values),  // NOLINT
                      sym->s,
                      &num->c);
  if (num->f == nullptr) {
    *index = num->c.singular_col < num->n ? num->c.singular_col : -1;
    return status_of(num->c) == Status::ok ? Status::failed : status_of(num->c);
  }
  num->factored = true;
  return Status::ok;
}

Status refactor(const void* sp,
                void* np,
                const double* values,
                int* index) noexcept
{
  const auto* sym = static_cast<const Sym*>(sp);
  auto* num = static_cast<Num*>(np);
  if (num->f == nullptr) {
    return factor(sp, np, values, index);
  }
  num->factored = false;
  const int ok = klu_refactor(num->ap,
                              num->ai,
                              const_cast<double*>(values),  // NOLINT
                              sym->s,
                              num->f,
                              &num->c);
  if (ok == 0) {
    return status_of(num->c) == Status::ok ? Status::failed : status_of(num->c);
  }
  // the old pivot sequence may have become poor: crude rcond check
  klu_rcond(sym->s, num->f, &num->c);
  if (!(num->c.rcond > 1e-14)) {
    return Status::tiny_pivot;
  }
  num->factored = true;
  return Status::ok;
}

Status solve(const void* sp, void* np, double* rhs) noexcept
{
  const auto* sym = static_cast<const Sym*>(sp);
  auto* num = static_cast<Num*>(np);
  // before any factor, or after a failed one, `f` is null / stale
  if (!num->factored || num->f == nullptr) {
    return Status::failed;
  }
  return klu_solve(sym->s, num->f, num->n, 1, rhs, &num->c) != 0
      ? Status::ok
      : status_of(num->c);
}

Status solve_transpose(const void* sp, void* np, double* rhs) noexcept
{
  const auto* sym = static_cast<const Sym*>(sp);
  auto* num = static_cast<Num*>(np);
  if (!num->factored || num->f == nullptr) {
    return Status::failed;
  }
  return klu_tsolve(sym->s, num->f, num->n, 1, rhs, &num->c) != 0
      ? Status::ok
      : status_of(num->c);
}

void free_numeric(void* np) noexcept
{
  const std::unique_ptr<Num> num {static_cast<Num*>(np)};
  if (num->f != nullptr) {
    klu_free_numeric(&num->f, &num->c);
  }
}

std::size_t numeric_bytes(const void* np) noexcept
{
  return sizeof(Num) + static_cast<const Num*>(np)->c.memusage;
}

std::size_t fill_nnz(const void* np) noexcept
{
  const auto* num = static_cast<const Num*>(np);
  if (num->f == nullptr) {
    return 0;
  }
  return static_cast<std::size_t>(num->f->lnz)
      + static_cast<std::size_t>(num->f->unz)
      + static_cast<std::size_t>(num->f->nzoff)
      - static_cast<std::size_t>(num->n);
}

#define GTOPT_STR2(x) #x
#define GTOPT_STR(x) GTOPT_STR2(x)

const char* version() noexcept
{
  return GTOPT_STR(KLU_MAIN_VERSION) "." GTOPT_STR(
      KLU_SUB_VERSION) "." GTOPT_STR(KLU_SUBSUB_VERSION);
}

constexpr Symbolic::Ops k_ops {
    .abi = gtopt::sparse_lu::k_backend_abi,
    .backend = Backend::klu,
    .license = "LGPL-2.1-or-later",
    .version = version,
    .analyze = analyze,
    .free_symbolic = free_symbolic,
    .symbolic_bytes = symbolic_bytes,
    .create = create,
    .factor = factor,
    .refactor = refactor,
    .solve = solve,
    .free_numeric = free_numeric,
    .numeric_bytes = numeric_bytes,
    .fill_nnz = fill_nnz,
    .solve_transpose = solve_transpose,
};

}  // namespace

extern "C" __attribute__((visibility("default")))
const gtopt::sparse_lu::Symbolic::Ops*
gtopt_sparse_lu_backend_v1()
{
  return &k_ops;
}
