/**
 * @file      superlu_backend.cpp
 * @brief     SuperLU (serial) backend plugin of the sparse LU layer
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `libgtopt_sparse_lu_superlu.so`, dynamically linked to libsuperlu
 * (BSD-3-Clause).  Symbolic = the COLAMD column order post-ordered by
 * sp_preorder and the column elimination tree (plain arrays, read
 * only).  Numeric = its own GlobalLU_t, SuperLUStat_t, options, the
 * column-permuted matrix header and the L / U factors.  `factor` is
 * dgstrf with fresh partial pivoting (Fact = SamePattern), `refactor`
 * dgstrf with the previous row permutation and L / U storage
 * (SamePattern_SameRowPerm).  The triangular solve is done here on the
 * supernodal factors with a preallocated vector (dgstrs allocates two
 * n-vectors per call).  SuperLU >= 5 passes all state explicitly
 * (GlobalLU_t); the remaining file statics of the library belong to
 * the ILU and Harwell-Boeing readers, which are not called.  dgstrf
 * itself allocates O(n) work arrays per call.
 */

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <new>
#include <vector>

#include <gtopt/sparse_lu_backend.hpp>
#include <slu_ddefs.h>

static_assert(sizeof(int_t) == sizeof(int),
              "SuperLU built with 64-bit int_t is not supported");

namespace
{

using gtopt::sparse_lu::Backend;
using gtopt::sparse_lu::Options;
using gtopt::sparse_lu::Pattern;
using gtopt::sparse_lu::Status;
using gtopt::sparse_lu::Symbolic;

struct Sym
{
  int n {0};
  std::vector<int> perm_c;
  std::vector<int> etree;
  int relax {0};
  int panel {0};
};

struct Num
{
  int n {0};
  superlu_options_t opt {};
  SuperLUStat_t stat {};
  GlobalLU_t glu {};
  SuperMatrix ac {};
  NCPformat acs {};
  std::vector<int> colbeg;
  std::vector<int> colend;
  std::vector<int> perm_r;
  std::vector<double> x;
  SuperMatrix l {};
  SuperMatrix u {};
  bool have_lu {false};
  /// the last factor / refactor succeeded: `solve` may use L and U (a
  /// zero pivot keeps them, `have_lu`, but they are singular)
  bool factored {false};
};

Status analyze(const Pattern& p,
               const Options& /*o*/,
               void** out,
               int* /*index*/) noexcept
{
  try {
    auto sym = std::make_unique<Sym>();
    const auto n = static_cast<std::size_t>(p.n);
    sym->n = p.n;
    sym->perm_c.assign(n, 0);
    sym->etree.assign(n, 0);
    std::vector<double> zero(p.nnz(), 0.0);
    SuperMatrix a {};
    dCreate_CompCol_Matrix(&a,
                           p.n,
                           p.n,
                           static_cast<int_t>(p.nnz()),
                           zero.data(),
                           const_cast<int*>(p.row_idx.data()),  // NOLINT
                           const_cast<int*>(p.col_ptr.data()),  // NOLINT
                           SLU_NC,
                           SLU_D,
                           SLU_GE);
    get_perm_c(3 /* COLAMD */, &a, sym->perm_c.data());
    superlu_options_t opt {};
    set_default_options(&opt);
    SuperMatrix ac {};
    sp_preorder(&opt, &a, sym->perm_c.data(), sym->etree.data(), &ac);
    Destroy_CompCol_Permuted(&ac);
    Destroy_SuperMatrix_Store(&a);
    sym->panel = sp_ienv(1);
    sym->relax = sp_ienv(2);
    *out = sym.release();
    return Status::ok;
  } catch (const std::bad_alloc&) {
    return Status::out_of_memory;
  } catch (...) {
    return Status::failed;
  }
}

void free_symbolic(void* sp) noexcept
{
  const std::unique_ptr<Sym> own {static_cast<Sym*>(sp)};
}

std::size_t symbolic_bytes(const void* sp) noexcept
{
  const auto& s = *static_cast<const Sym*>(sp);
  return sizeof(Sym)
      + (sizeof(int) * (s.perm_c.capacity() + s.etree.capacity()));
}

Status create(const Pattern& p,
              const Options& o,
              const void* sp,
              void** out) noexcept
{
  try {
    const auto& s = *static_cast<const Sym*>(sp);
    auto num = std::make_unique<Num>();
    const auto n = static_cast<std::size_t>(p.n);
    num->n = p.n;
    set_default_options(&num->opt);
    num->opt.ColPerm = MY_PERMC;
    num->opt.DiagPivotThresh = o.pivot_threshold;
    StatInit(&num->stat);
    num->colbeg.assign(n, 0);
    num->colend.assign(n, 0);
    for (int i = 0; i < p.n; ++i) {
      const auto j = static_cast<std::size_t>(s.perm_c[i]);
      num->colbeg[j] = p.col_ptr[i];
      num->colend[j] = p.col_ptr[i + 1];
    }
    num->acs.nnz = static_cast<int_t>(p.nnz());
    num->acs.nzval = nullptr;
    num->acs.rowind = const_cast<int*>(p.row_idx.data());  // NOLINT
    num->acs.colbeg = num->colbeg.data();
    num->acs.colend = num->colend.data();
    num->ac.Stype = SLU_NCP;
    num->ac.Dtype = SLU_D;
    num->ac.Mtype = SLU_GE;
    num->ac.nrow = p.n;
    num->ac.ncol = p.n;
    num->ac.Store = &num->acs;
    num->perm_r.assign(n, 0);
    num->x.assign(n, 0.0);
    *out = num.release();
    return Status::ok;
  } catch (const std::bad_alloc&) {
    return Status::out_of_memory;
  }
}

void drop_lu(Num& num) noexcept
{
  if (num.have_lu) {
    Destroy_SuperNode_Matrix(&num.l);
    Destroy_CompCol_Matrix(&num.u);
    num.have_lu = false;
  }
  // No stale `Store` pointers survive a drop (they were freed above).
  num.l = {};
  num.u = {};
}

Status run(const Sym& s, Num& num, const double* values, int* index) noexcept
{
  num.acs.nzval = const_cast<double*>(values);  // NOLINT
  int_t info = 0;
  dgstrf(&num.opt,
         &num.ac,
         s.relax,
         s.panel,
         const_cast<int*>(s.etree.data()),  // NOLINT (read only)
         nullptr,
         0,
         const_cast<int*>(s.perm_c.data()),  // NOLINT (read only)
         num.perm_r.data(),
         &num.l,
         &num.u,
         &num.glu,
         &num.stat,
         &info);
  // dgstrf contract (SuperLU 5-7, dgstrf.c / dmemory.c): `info` in
  // [0, n] (success or a zero pivot) means the loop completed and L / U
  // hold valid stores.  `info > n` is a memory failure that returns early:
  //   - a fresh factorization (`Fact != SamePattern_SameRowPerm`) builds
  //     L / U only at the end, so they do not exist and must not be
  //     destroyed;
  //   - a refactorization reuses the L / U of the last factor, but a
  //     successful `dLUMemXpand` before the failure freed the array the
  //     stores still point at (dgstrf resets the store pointers only at
  //     the end).  Re-point them at the live `GlobalLU_t` arrays so the
  //     later `drop_lu` frees each array exactly once.
  const bool reuse = num.opt.Fact == SamePattern_SameRowPerm;
  if (info >= 0 && info <= num.n) {
    num.have_lu = true;
  } else if (reuse && num.have_lu) {
    auto* ls = static_cast<SCformat*>(num.l.Store);
    auto* us = static_cast<NCformat*>(num.u.Store);
    ls->nzval = num.glu.lusup;
    ls->rowind = num.glu.lsub;
    us->nzval = num.glu.ucol;
    us->rowind = num.glu.usub;
  } else {
    num.have_lu = false;
    num.l = {};
    num.u = {};
  }
  if (info == 0) {
    return Status::ok;
  }
  if (info > 0 && info <= num.n) {
    // U(k, k) = 0 with k = info - 1 a column of A·Pc (the permuted
    // order); the ABI reports a column of A in the caller's order: the
    // i with perm_c[i] == k (create places column i at perm_c[i]).  An
    // O(n) search on the failure path only, no allocation.
    const auto k = static_cast<int>(info) - 1;
    const auto it = std::ranges::find(s.perm_c, k);
    *index = it == s.perm_c.end()
        ? -1
        : static_cast<int>(std::distance(s.perm_c.begin(), it));
    return Status::singular;
  }
  return info > num.n ? Status::out_of_memory : Status::invalid;
}

Status factor(const void* sp,
              void* np,
              const double* values,
              int* index) noexcept
{
  auto& num = *static_cast<Num*>(np);
  drop_lu(num);
  num.opt.Fact = SamePattern;
  const auto st = run(*static_cast<const Sym*>(sp), num, values, index);
  num.factored = st == Status::ok;
  return st;
}

Status refactor(const void* sp,
                void* np,
                const double* values,
                int* index) noexcept
{
  auto& num = *static_cast<Num*>(np);
  if (!num.have_lu) {
    return factor(sp, np, values, index);
  }
  num.opt.Fact = SamePattern_SameRowPerm;
  const auto st = run(*static_cast<const Sym*>(sp), num, values, index);
  if (st != Status::ok) {
    drop_lu(num);
  }
  num.factored = st == Status::ok;
  return st;
}

/// x = A^-1 b on the supernodal factors (dgstrs, nrhs = 1, no BLAS).
Status solve(const void* sp, void* np, double* b) noexcept
{
  const auto& s = *static_cast<const Sym*>(sp);
  auto& num = *static_cast<Num*>(np);
  // before any factor (null L / U stores) or after a failed one
  if (!num.factored || !num.have_lu || num.l.Store == nullptr
      || num.u.Store == nullptr)
  {
    return Status::failed;
  }
  const int n = num.n;
  const auto* ls = static_cast<const SCformat*>(num.l.Store);
  const auto* us = static_cast<const NCformat*>(num.u.Store);
  const auto* lval = static_cast<const double*>(ls->nzval);
  const auto* uval = static_cast<const double*>(us->nzval);
  double* x = num.x.data();
  for (int k = 0; k < n; ++k) {
    x[num.perm_r[static_cast<std::size_t>(k)]] = b[k];
  }
  const auto fst = [&](int k) { return ls->sup_to_col[k]; };
  for (int k = 0; k <= ls->nsuper; ++k) {
    const int fsupc = fst(k);
    const int istart = ls->rowind_colptr[fsupc];
    const int nsupr = ls->rowind_colptr[fsupc + 1] - istart;
    const int nsupc = fst(k + 1) - fsupc;
    const int nrow = nsupr - nsupc;
    const double* m = lval + ls->nzval_colptr[fsupc];
    for (int c = 0; c < nsupc; ++c) {
      const double xc = x[fsupc + c];
      for (int r = c + 1; r < nsupc; ++r) {
        x[fsupc + r] -= m[r + (c * nsupr)] * xc;
      }
    }
    for (int i = 0; i < nrow; ++i) {
      double acc = 0.0;
      for (int c = 0; c < nsupc; ++c) {
        acc += m[nsupc + i + (c * nsupr)] * x[fsupc + c];
      }
      x[ls->rowind[istart + nsupc + i]] -= acc;
    }
  }
  for (int k = ls->nsuper; k >= 0; --k) {
    const int fsupc = fst(k);
    const int istart = ls->rowind_colptr[fsupc];
    const int nsupr = ls->rowind_colptr[fsupc + 1] - istart;
    const int nsupc = fst(k + 1) - fsupc;
    const double* m = lval + ls->nzval_colptr[fsupc];
    for (int c = nsupc - 1; c >= 0; --c) {
      x[fsupc + c] /= m[c + (c * nsupr)];
      const double xc = x[fsupc + c];
      for (int r = 0; r < c; ++r) {
        x[fsupc + r] -= m[r + (c * nsupr)] * xc;
      }
    }
    for (int j = fsupc; j < fsupc + nsupc; ++j) {
      const double xj = x[j];
      for (int i = us->colptr[j]; i < us->colptr[j + 1]; ++i) {
        x[us->rowind[i]] -= xj * uval[i];
      }
    }
  }
  for (int k = 0; k < n; ++k) {
    b[k] = x[s.perm_c[static_cast<std::size_t>(k)]];
  }
  return Status::ok;
}

/// x = A^-T b on the same factors.  Pr A Pc = L U gives A^T = Pc U^T L^T
/// Pr: y = Pc^T b, U^T z = y (forward, by the columns of U: the
/// supernode's upper triangle and the U store), L^T w = z (backward, by
/// the columns of L), x = Pr^T w.
Status solve_transpose(const void* sp, void* np, double* b) noexcept
{
  const auto& s = *static_cast<const Sym*>(sp);
  auto& num = *static_cast<Num*>(np);
  if (!num.factored || !num.have_lu || num.l.Store == nullptr
      || num.u.Store == nullptr)
  {
    return Status::failed;
  }
  const int n = num.n;
  const auto* ls = static_cast<const SCformat*>(num.l.Store);
  const auto* us = static_cast<const NCformat*>(num.u.Store);
  const auto* lval = static_cast<const double*>(ls->nzval);
  const auto* uval = static_cast<const double*>(us->nzval);
  double* x = num.x.data();
  for (int k = 0; k < n; ++k) {
    x[s.perm_c[static_cast<std::size_t>(k)]] = b[k];
  }
  const auto fst = [&](int k) { return ls->sup_to_col[k]; };
  for (int k = 0; k <= ls->nsuper; ++k) {
    const int fsupc = fst(k);
    const int istart = ls->rowind_colptr[fsupc];
    const int nsupr = ls->rowind_colptr[fsupc + 1] - istart;
    const int nsupc = fst(k + 1) - fsupc;
    const double* m = lval + ls->nzval_colptr[fsupc];
    for (int c = 0; c < nsupc; ++c) {
      const int j = fsupc + c;
      double acc = x[j];
      for (int i = us->colptr[j]; i < us->colptr[j + 1]; ++i) {
        acc -= uval[i] * x[us->rowind[i]];
      }
      for (int r = 0; r < c; ++r) {
        acc -= m[r + (c * nsupr)] * x[fsupc + r];
      }
      x[j] = acc / m[c + (c * nsupr)];
    }
  }
  for (int k = ls->nsuper; k >= 0; --k) {
    const int fsupc = fst(k);
    const int istart = ls->rowind_colptr[fsupc];
    const int nsupr = ls->rowind_colptr[fsupc + 1] - istart;
    const int nsupc = fst(k + 1) - fsupc;
    const int nrow = nsupr - nsupc;
    const double* m = lval + ls->nzval_colptr[fsupc];
    for (int c = nsupc - 1; c >= 0; --c) {
      double acc = x[fsupc + c];
      for (int i = 0; i < nrow; ++i) {
        acc -= m[nsupc + i + (c * nsupr)] * x[ls->rowind[istart + nsupc + i]];
      }
      for (int r = c + 1; r < nsupc; ++r) {
        acc -= m[r + (c * nsupr)] * x[fsupc + r];
      }
      x[fsupc + c] = acc;
    }
  }
  for (int k = 0; k < n; ++k) {
    b[k] = x[num.perm_r[static_cast<std::size_t>(k)]];
  }
  return Status::ok;
}

void free_numeric(void* np) noexcept
{
  const std::unique_ptr<Num> num {static_cast<Num*>(np)};
  drop_lu(*num);
  StatFree(&num->stat);
}

std::size_t numeric_bytes(const void* np) noexcept
{
  const auto& num = *static_cast<const Num*>(np);
  std::size_t lu = 0;
  if (num.have_lu) {
    mem_usage_t mu {};
    dQuerySpace(const_cast<SuperMatrix*>(&num.l),  // NOLINT
                const_cast<SuperMatrix*>(&num.u),  // NOLINT
                &mu);
    lu = static_cast<std::size_t>(mu.for_lu);
  }
  return sizeof(Num) + lu
      + (sizeof(int)
         * (num.colbeg.capacity() + num.colend.capacity()
            + num.perm_r.capacity()))
      + (sizeof(double) * num.x.capacity());
}

std::size_t fill_nnz(const void* np) noexcept
{
  const auto& num = *static_cast<const Num*>(np);
  if (!num.have_lu) {
    return 0;
  }
  const auto* ls = static_cast<const SCformat*>(num.l.Store);
  const auto* us = static_cast<const NCformat*>(num.u.Store);
  return static_cast<std::size_t>(ls->nnz + us->nnz - num.n);
}

#define GTOPT_STR2(x) #x
#define GTOPT_STR(x) GTOPT_STR2(x)

const char* version() noexcept
{
  return GTOPT_STR(SUPERLU_MAJOR_VERSION) "." GTOPT_STR(
      SUPERLU_MINOR_VERSION) "." GTOPT_STR(SUPERLU_PATCH_VERSION);
}

constexpr Symbolic::Ops k_ops {
    .abi = gtopt::sparse_lu::k_backend_abi,
    .backend = Backend::superlu,
    .license = "BSD-3-Clause",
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
