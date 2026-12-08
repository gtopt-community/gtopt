/**
 * @file      std_compat.hpp
 * @brief     C++23 library facilities libc++ (macOS) does not ship yet
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt is written against libstdc++ 15, which has every C++23 piece it
 * uses.  libc++ (the standard library of macOS, and of clang builds with
 * `-stdlib=libc++`) still lacks, as of LLVM 22:
 *
 *  - `std::move_only_function` (P0288),
 *  - `std::views::enumerate` (P2164),
 *  - `std::views::cartesian_product` (P2374),
 *  - `std::atomic<std::shared_ptr<T>>` (P0718),
 *  - `std::function_ref` (P0792, C++26; libstdc++ 15 lacks it too).
 *
 * `gtopt::compat::` names each of them.  When the standard library has
 * the facility (its feature-test macro is defined) the name IS the
 * standard one (an alias / a copy of the same adaptor object), so
 * libstdc++ builds are unchanged; otherwise `compat::fallback::`, a small
 * implementation of the subset gtopt uses, takes its place.  The
 * fallbacks are compiled everywhere so the libstdc++ tests compare them
 * with the standard ones.  Drop a fallback once every supported libc++
 * has the facility.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>
#include <version>

namespace gtopt::compat
{

// ── move_only_function ─────────────────────────────────────────────────────

namespace fallback
{

template<typename Signature>
class move_only_function;

/// Fallback of `std::move_only_function<R(Args...)>`: a move-only,
/// type-erased callable (heap-held; no small-buffer optimisation, no
/// cv / ref / noexcept qualified signatures, which gtopt does not use).
template<typename R, typename... Args>
class move_only_function<R(Args...)>
{
  struct Callable
  {
    Callable() = default;
    Callable(const Callable&) = delete;
    Callable(Callable&&) = delete;
    Callable& operator=(const Callable&) = delete;
    Callable& operator=(Callable&&) = delete;
    virtual ~Callable() = default;
    virtual R call(Args&&... args) = 0;
  };

  template<typename F>
  struct Holder final : Callable
  {
    template<typename G>
    explicit Holder(G&& g)
        : fn(std::forward<G>(g))
    {
    }
    R call(Args&&... args) override
    {
      return std::invoke_r<R>(fn, std::forward<Args>(args)...);
    }
    F fn;
  };

  std::unique_ptr<Callable> m_impl_ {};

public:
  using result_type = R;

  move_only_function() noexcept = default;
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  move_only_function(std::nullptr_t) noexcept {}

  template<typename F>
    requires(!std::same_as<std::remove_cvref_t<F>, move_only_function>
             && std::is_invocable_r_v<R, std::decay_t<F>&, Args...>)
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  move_only_function(F&& f)
  {
    using D = std::decay_t<F>;
    if constexpr (std::is_pointer_v<D> || std::is_member_pointer_v<D>) {
      if (f == nullptr) {
        return;  // a null pointer gives an empty wrapper, as std's
      }
    }
    m_impl_ = std::make_unique<Holder<D>>(std::forward<F>(f));
  }

  move_only_function(move_only_function&&) noexcept = default;
  move_only_function& operator=(move_only_function&&) noexcept = default;
  move_only_function(const move_only_function&) = delete;
  move_only_function& operator=(const move_only_function&) = delete;
  ~move_only_function() = default;

  move_only_function& operator=(std::nullptr_t) noexcept
  {
    m_impl_.reset();
    return *this;
  }

  [[nodiscard]] explicit operator bool() const noexcept
  {
    return m_impl_ != nullptr;
  }

  R operator()(Args... args)
  {
    return m_impl_->call(std::forward<Args>(args)...);
  }

  void swap(move_only_function& other) noexcept { m_impl_.swap(other.m_impl_); }

  friend void swap(move_only_function& a, move_only_function& b) noexcept
  {
    a.swap(b);
  }

  [[nodiscard]] friend bool operator==(const move_only_function& f,
                                       std::nullptr_t) noexcept
  {
    return !f;
  }
};

}  // namespace fallback

#if defined(__cpp_lib_move_only_function)
template<typename Signature>
using move_only_function = std::move_only_function<Signature>;
#else
template<typename Signature>
using move_only_function = fallback::move_only_function<Signature>;
#endif

// ── views::enumerate ───────────────────────────────────────────────────────

namespace fallback
{

/// Fallback of `std::views::enumerate`: `zip(iota(0), r)`, which yields
/// the same `(index, element)` tuples (index = the range's difference
/// type).  Bounded when @p r is sized, so the result is sized too.
struct EnumerateFn : std::ranges::range_adaptor_closure<EnumerateFn>
{
  template<std::ranges::viewable_range R>
  [[nodiscard]] constexpr auto operator()(R&& r) const
  {
    auto v = std::views::all(std::forward<R>(r));
    using D = std::ranges::range_difference_t<decltype(v)>;
    if constexpr (std::ranges::sized_range<decltype(v)>) {
      const auto n = static_cast<D>(std::ranges::size(v));
      return std::views::zip(std::views::iota(D {0}, n), std::move(v));
    } else {
      return std::views::zip(std::views::iota(D {0}), std::move(v));
    }
  }
};

inline constexpr EnumerateFn enumerate {};

}  // namespace fallback

#if defined(__cpp_lib_ranges_enumerate)
inline constexpr auto enumerate = std::views::enumerate;
#else
inline constexpr auto enumerate = fallback::enumerate;
#endif

// ── views::cartesian_product ───────────────────────────────────────────────

namespace fallback
{

/// Fallback of `std::views::cartesian_product` for two forward ranges
/// (all gtopt uses): every `(a, b)` pair, `b` varying fastest, as
/// tuples of the two ranges' references.
template<std::ranges::view A, std::ranges::view B>
  requires std::ranges::forward_range<A> && std::ranges::forward_range<B>
class CartesianProduct2
    : public std::ranges::view_interface<CartesianProduct2<A, B>>
{
  A m_a_;
  B m_b_;

public:
  class Iterator
  {
    const CartesianProduct2* m_parent_ {nullptr};
    std::ranges::iterator_t<const A> m_ia_ {};
    std::ranges::iterator_t<const B> m_ib_ {};

  public:
    using value_type = std::tuple<std::ranges::range_value_t<const A>,
                                  std::ranges::range_value_t<const B>>;
    using difference_type = std::ptrdiff_t;

    Iterator() = default;
    Iterator(const CartesianProduct2* parent,
             std::ranges::iterator_t<const A> ia,
             std::ranges::iterator_t<const B> ib)
        : m_parent_(parent)
        , m_ia_(std::move(ia))
        , m_ib_(std::move(ib))
    {
    }

    [[nodiscard]] auto operator*() const
    {
      return std::tuple<std::ranges::range_reference_t<const A>,
                        std::ranges::range_reference_t<const B>>(*m_ia_,
                                                                 *m_ib_);
    }

    Iterator& operator++()
    {
      if (++m_ib_ == std::ranges::end(m_parent_->m_b_)) {
        ++m_ia_;
        m_ib_ = std::ranges::begin(m_parent_->m_b_);
      }
      return *this;
    }

    Iterator operator++(int)
    {
      auto old = *this;
      ++*this;
      return old;
    }

    [[nodiscard]] friend bool operator==(const Iterator& x, const Iterator& y)
    {
      return x.m_ia_ == y.m_ia_ && x.m_ib_ == y.m_ib_;
    }

    [[nodiscard]] friend bool operator==(const Iterator& x,
                                         std::default_sentinel_t /*end*/)
    {
      return x.m_ia_ == std::ranges::end(x.m_parent_->m_a_);
    }
  };

  CartesianProduct2() = default;
  CartesianProduct2(A a, B b)
      : m_a_(std::move(a))
      , m_b_(std::move(b))
  {
  }

  [[nodiscard]] Iterator begin() const
  {
    // an empty second range makes the product empty
    auto ia = std::ranges::empty(m_b_) ? std::ranges::end(m_a_)
                                       : std::ranges::begin(m_a_);
    return Iterator {this, std::move(ia), std::ranges::begin(m_b_)};
  }

  [[nodiscard]] static std::default_sentinel_t end() noexcept { return {}; }
};

struct CartesianProductFn
{
  template<std::ranges::viewable_range RA, std::ranges::viewable_range RB>
  [[nodiscard]] constexpr auto operator()(RA&& a, RB&& b) const
  {
    return CartesianProduct2<std::views::all_t<RA>, std::views::all_t<RB>>(
        std::views::all(std::forward<RA>(a)),
        std::views::all(std::forward<RB>(b)));
  }
};

inline constexpr CartesianProductFn cartesian_product {};

}  // namespace fallback

#if defined(__cpp_lib_ranges_cartesian_product)
inline constexpr auto cartesian_product = std::views::cartesian_product;
#else
inline constexpr auto cartesian_product = fallback::cartesian_product;
#endif

// ── atomic<shared_ptr<T>> ──────────────────────────────────────────────────

namespace fallback
{

/// Fallback of `std::atomic<std::shared_ptr<T>>`: load / store / exchange
/// under a mutex (libstdc++'s is a lock-bit spin lock: not lock-free
/// either).  The memory-order arguments are accepted and ignored: the
/// mutex already orders every access sequentially consistently.
template<typename T>
class atomic_shared_ptr
{
  mutable std::mutex m_mutex_;
  std::shared_ptr<T> m_ptr_;

public:
  using value_type = std::shared_ptr<T>;

  atomic_shared_ptr() noexcept = default;
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  atomic_shared_ptr(std::shared_ptr<T> p) noexcept
      : m_ptr_(std::move(p))
  {
  }
  atomic_shared_ptr(const atomic_shared_ptr&) = delete;
  atomic_shared_ptr& operator=(const atomic_shared_ptr&) = delete;
  atomic_shared_ptr(atomic_shared_ptr&&) = delete;
  atomic_shared_ptr& operator=(atomic_shared_ptr&&) = delete;
  ~atomic_shared_ptr() = default;

  [[nodiscard]] std::shared_ptr<T> load(
      std::memory_order /*order*/ = std::memory_order_seq_cst) const
  {
    const std::scoped_lock lock(m_mutex_);
    return m_ptr_;
  }

  void store(std::shared_ptr<T> p,
             std::memory_order /*order*/ = std::memory_order_seq_cst)
  {
    std::shared_ptr<T> old;
    {
      const std::scoped_lock lock(m_mutex_);
      old = std::exchange(m_ptr_, std::move(p));
    }
    // `old` is released outside the lock (its destructor may be heavy)
  }

  [[nodiscard]] std::shared_ptr<T> exchange(
      std::shared_ptr<T> p,
      std::memory_order /*order*/ = std::memory_order_seq_cst)
  {
    const std::scoped_lock lock(m_mutex_);
    return std::exchange(m_ptr_, std::move(p));
  }

  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  operator std::shared_ptr<T>() const { return load(); }

  [[nodiscard]] static constexpr bool is_lock_free() noexcept { return false; }
};

}  // namespace fallback

#if defined(__cpp_lib_atomic_shared_ptr)
template<typename T>
using atomic_shared_ptr = std::atomic<std::shared_ptr<T>>;
#else
template<typename T>
using atomic_shared_ptr = fallback::atomic_shared_ptr<T>;
#endif

// ─── function_ref ──────────────────────────────────────────────────────────

namespace fallback
{

/// Non-owning reference to a callable (the P0792 subset gtopt uses:
/// a plain `R(Args...)` signature, built from an lvalue or a temporary
/// that outlives the call).  Besides the missing `std::function_ref`, it
/// is the workaround for a clang 21-23 + libc++ miscompile: a
/// `std::function` built from a lambda inside a generic lambda that runs
/// from `std::apply` (gtopt's `visit_elements`) leaves libc++'s
/// `__func` vtable members un-instantiated (undefined symbols at link).
/// A function_ref has no vtable, just one thunk function.
template<typename Signature>
class function_ref;

template<typename R, typename... Args>
class function_ref<R(Args...)>
{
public:
  template<typename F>
    requires(!std::same_as<std::remove_cvref_t<F>, function_ref>
             && !std::is_function_v<std::remove_reference_t<F>>
             && std::is_invocable_r_v<R, std::remove_reference_t<F>&, Args...>)
  // NOLINTNEXTLINE(google-explicit-constructor,bugprone-forwarding-reference-overload)
  constexpr function_ref(F&& f) noexcept
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
      : m_obj_(const_cast<void*>(static_cast<const void*>(std::addressof(f))))
      , m_thunk_(&thunk<std::remove_reference_t<F>>)
  {
  }

  R operator()(Args... args) const
  {
    return m_thunk_(m_obj_, std::forward<Args>(args)...);
  }

private:
  template<typename T>
  static R thunk(void* obj, Args... args)
  {
    return std::invoke(*static_cast<T*>(obj), std::forward<Args>(args)...);
  }

  void* m_obj_;
  R (*m_thunk_)(void*, Args...);
};

}  // namespace fallback

#if defined(__cpp_lib_function_ref)
template<typename Signature>
using function_ref = std::function_ref<Signature>;
#else
template<typename Signature>
using function_ref = fallback::function_ref<Signature>;
#endif

}  // namespace gtopt::compat
