/**
 * @file      hash_map.hpp
 * @brief     hash_map / hash_set type aliases (open-addressing hash tables)
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `gtopt::hash_map<K, V, Hash, Eq>` and `gtopt::hash_set<K, Hash, Eq>` are
 * open-addressing hash tables (`boost::unordered_flat_map` /
 * `boost::unordered_flat_set`): elements live in one contiguous slot array,
 * so an insert does not allocate a node, a probe touches one cache line
 * (SIMD group match on the hash's low bits), and destruction is a single
 * free instead of a node-by-node walk.
 *
 * Which associative container to use
 * ----------------------------------
 *
 *   gtopt::flat_map  (fmap.hpp) — sorted vector.  O(log n) lookup, O(n)
 *       insert.  Small maps, maps built once (ideally from a sorted range,
 *       `map_insert_sorted_unique`) and maps iterated in key order.
 *
 *   gtopt::hash_map / gtopt::hash_set (this header) — many inserts or
 *       probes (per LP column / row, per block, per cut, per output
 *       cell) and the iteration order is irrelevant.
 *
 *   gtopt::node_hash_map / gtopt::node_hash_set (this header) — as hash_map,
 *       but pointers and references to the elements stay valid across
 *       inserts (one heap node per element, open-addressing index;
 *       `boost::unordered_node_map`).  Use it for hot maps whose element
 *       addresses are cached elsewhere.
 *
 *   std::unordered_map / std::unordered_set — only when
 *       (a) the bucket interface or a node-handle API is needed, or
 *       (b) the map is cold (CLI, validation, one-shot parsing): there
 *           the node-based map is just as good and the change is churn.
 *
 *   std::map — ordered, node-based; when the key order is needed AND
 *       inserts are interleaved with lookups.
 *
 * Iteration order: no code may depend on the iteration order of ANY hash
 * container (std or boost).  It is unspecified, differs between
 * std::unordered_map and hash_map, and changes with the hash.  Where an
 * order reaches the LP, the solution, a cut, an output, an error message
 * or a log, iterate a sorted copy of the keys (or use an ordered
 * container).  Maps keyed by block / stage / scenario / phase carry the
 * formulation's numeric order (SoC chains, `_prev` terms, ramps, cycle
 * close): they stay `gtopt::flat_map` / the IndexHolder family.
 *
 * Determinism: the hash functions here are unseeded, so a given build
 * iterates a given sequence of inserts in the same order on every run.
 *
 * Defaults: `Hash = std::hash<K>`, `Eq = std::equal_to<K>`, so every key
 * type that works in a `std::unordered_map` works here unchanged.  A hash
 * that is not marked avalanching (`std::hash<int>` is the identity) gets
 * boost's post-mixing, so weak hashes stay safe.  Heterogeneous lookup
 * (`find(std::string_view)` on a `std::string` key) works when both Hash
 * and Eq declare `is_transparent`, as with std::unordered_map.
 *
 * Differences from std::unordered_map callers must keep in mind:
 *  - every insert may rehash and invalidate ALL iterators, pointers and
 *    references (std::unordered_map keeps references valid);
 *  - to erase while iterating use `erase_if(map, pred)`;
 *  - no bucket interface (`bucket_count` and `load_factor` exist,
 *    per-bucket access does not).
 */

#pragma once

#include <functional>

#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>
#include <boost/unordered/unordered_node_map.hpp>
#include <boost/unordered/unordered_node_set.hpp>

namespace gtopt
{

/// Open-addressing hash map; see the file comment for when to use it.
template<typename Key,
         typename Value,
         typename Hash = std::hash<Key>,
         typename Eq = std::equal_to<Key>>
using hash_map = boost::unordered_flat_map<Key, Value, Hash, Eq>;

/// Open-addressing hash set; see the file comment for when to use it.
template<typename Key,
         typename Hash = std::hash<Key>,
         typename Eq = std::equal_to<Key>>
using hash_set = boost::unordered_flat_set<Key, Hash, Eq>;

/// Open-addressing hash map with stable element addresses (node-based
/// storage): pointers / references survive inserts and rehashes.
template<typename Key,
         typename Value,
         typename Hash = std::hash<Key>,
         typename Eq = std::equal_to<Key>>
using node_hash_map = boost::unordered_node_map<Key, Value, Hash, Eq>;

/// Open-addressing hash set with stable element addresses.
template<typename Key,
         typename Hash = std::hash<Key>,
         typename Eq = std::equal_to<Key>>
using node_hash_set = boost::unordered_node_set<Key, Hash, Eq>;

}  // namespace gtopt
