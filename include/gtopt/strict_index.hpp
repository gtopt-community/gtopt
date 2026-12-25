/**
 * @file      strict_index.hpp
 * @brief     Strict, domain-tagged int32 indices: Idx, Count, MaybeIdx
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The types live in gtopt-lu (<gtlu/strict_index.hpp>, MIT OR
 * Apache-2.0), where they moved with the sparse LU; gtopt uses the same
 * types under its own names, so a gtopt index, a gtopt-lu index and a
 * gtopt-dynamics index of one domain are one type.
 *
 * - `Idx<Tag>`: a position in one domain.  Built only explicitly from an
 *   `Index`; no implicit conversion; another domain does not compile.
 * - `Count<Tag>`: a size or an offset in one domain.
 * - `MaybeIdx<Tag>`: an optional `Idx<Tag>` (-1 inside for "none").
 * - `narrow_idx<Tag>(std::size_t)` / `narrow_count<Tag>`: the one
 *   checked `std::size_t -> Idx` narrowing.
 *
 * Unlike `StrongIndexType` (strong_type.hpp), these never decay to int.
 * `IndexVector<D, T>` (index_vector.hpp) is the matching container.
 */

#pragma once

#include <type_traits>

#include <gtlu/strict_index.hpp>
#include <gtopt/index_type.hpp>

namespace gtopt
{

static_assert(std::is_same_v<Index, gtlu::Index>,
              "gtopt::Index and gtlu::Index must be one type");

using gtlu::Count;
using gtlu::Idx;
using gtlu::MaybeIdx;
using gtlu::narrow_count;
using gtlu::narrow_idx;
using gtlu::RawTag;

}  // namespace gtopt
