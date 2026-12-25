/**
 * @file      index_vector.hpp
 * @brief     The int32-indexed vector and span of the AC / sparse LU code
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `IndexVector<T>` is a `std::vector<T>` indexed and sized by
 * `gtopt::Index` (std::int32_t), and `ISpan<T>` the matching view;
 * `IndexVector<D, T>` / `ISpan<D, T>` with `D = Idx<Tag>` are indexed by
 * one domain only.  The types live in gtopt-lu (<gtlu/index_vector.hpp>,
 * MIT OR Apache-2.0, documented there), where they moved with the sparse
 * LU; gtopt uses the same types under its own names.  Not for the LP
 * layer, whose `StrongIndexVector` takes typed indices
 * (strong_index_vector.hpp).
 */

#pragma once

#include <gtlu/index_vector.hpp>
#include <gtopt/strict_index.hpp>

namespace gtopt
{

namespace index_detail = gtlu::index_detail;

using gtlu::IndexVector;
using gtlu::indices;
using gtlu::ISpan;

}  // namespace gtopt
