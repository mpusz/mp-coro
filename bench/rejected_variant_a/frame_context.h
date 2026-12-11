// The MIT License (MIT)
//
// Copyright (c) 2026 Mateusz Pusz
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#pragma once

// REJECTED DESIGN (variant A), for the benchmarks only; see frame_hook_task.h.
//
// Creation-time context for coroutine frames.
//
// The frame allocator is the only piece of context that must be known when a coroutine is *created*
// (`promise_type::operator new` runs inside the call `f(args)`, before anybody awaits the result).
// Everything else (stop token, scheduler, ...) binds when the coroutine is *awaited*; see `stop.h`.
//
// Four interchangeable allocation policies, so that the mechanisms can be compared on the same task type:
//
//   - `default_new_policy`     `::operator new` (today's default)
//   - `allocator_arg_policy`   `std::allocator_arg_t, std::pmr::polymorphic_allocator<>` in every signature and
//                              at every call site (P3552R3 / P3980R1 style)
//   - `thread_local_policy`    an ambient per-thread slot, re-established on every resumption
//                              (Capy / P4506R0 / P4003R4 style)
//   - `caller_context_policy`  the proposed language rule: the callee declares one `frame_context` parameter
//                              whose default argument the *compiler* fills at the call site from the enclosing
//                              coroutine's `promise.context()`:
//
//                                task<int> child(int x, frame_context ctx = std::current_coroutine_context());
//
//                              Without compiler support the caller writes that argument itself:
//
//                                auto ctx = co_await current_context;   // once per coroutine body
//                                co_await child(x, ctx);                // what the compiler would generate
//
//                              The generated code is the same; only the spelling at the call site differs.

#include <cstddef>
#include <cstring>
#include <memory_resource>
#include <new>
#include <type_traits>

namespace mp_coro::rejected_variant_a {

/// What a coroutine hands to the coroutines it creates. In this experiment: only the frame allocator.
struct frame_context {
  std::pmr::memory_resource* resource = nullptr;  // `nullptr` means `::operator new`
  friend constexpr bool operator==(const frame_context&, const frame_context&) = default;
};

/// `co_await current_context` yields the context of the enclosing coroutine (emulates the proposed intrinsic).
struct current_context_t {
  explicit current_context_t() = default;
};
inline constexpr current_context_t current_context{};

namespace detail {

inline constexpr std::size_t frame_alignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

// The resource is stored in a footer behind the frame, so `operator delete` needs no ambient state.
constexpr std::size_t footer_offset(std::size_t size) noexcept
{
  constexpr std::size_t a = alignof(std::pmr::memory_resource*);
  return (size + a - 1) & ~(a - 1);
}

constexpr std::size_t allocation_size(std::size_t size) noexcept
{
  return footer_offset(size) + sizeof(std::pmr::memory_resource*);
}

[[nodiscard]] inline void* allocate_frame(std::pmr::memory_resource* r, std::size_t size)
{
  const std::size_t total = allocation_size(size);
  void* const p = r ? r->allocate(total, frame_alignment) : ::operator new(total);
  std::memcpy(static_cast<char*>(p) + footer_offset(size), &r, sizeof(r));
  return p;
}

inline void deallocate_frame(void* p, std::size_t size) noexcept
{
  std::pmr::memory_resource* r = nullptr;
  std::memcpy(&r, static_cast<const char*>(p) + footer_offset(size), sizeof(r));
  const std::size_t total = allocation_size(size);
  if (r)
    r->deallocate(p, total, frame_alignment);
  else
    ::operator delete(p, total);
}

template<typename T>
inline constexpr bool is_frame_context = std::is_same_v<std::remove_cvref_t<T>, frame_context>;

template<typename T>
inline constexpr bool is_pmr_allocator =
  std::is_same_v<std::remove_cvref_t<T>, std::pmr::polymorphic_allocator<>> ||
  std::is_same_v<std::remove_cvref_t<T>, std::pmr::polymorphic_allocator<std::byte>>;

template<typename... Args>
[[nodiscard]] constexpr frame_context find_frame_context(const Args&... args) noexcept
{
  frame_context ctx{};
  bool found = false;
  (
    [&](const auto& a) {
      if constexpr (is_frame_context<decltype(a)>) {
        if (!found) {
          ctx = a;
          found = true;
        }
      }
    }(args),
    ...);
  return ctx;
}

template<typename... Args>
[[nodiscard]] inline std::pmr::memory_resource* find_pmr_resource(const Args&... args) noexcept
{
  std::pmr::memory_resource* r = nullptr;
  (
    [&](const auto& a) {
      if constexpr (is_pmr_allocator<decltype(a)>) {
        if (!r) r = a.resource();
      }
    }(args),
    ...);
  return r;
}

}  // namespace detail

// -------------------------------------------------------------------------------------------------------------
// Allocation policies, used as a base class of a promise type. Each provides `operator new`/`operator delete`,
// a constructor taking the coroutine's parameters, `context()` (what children inherit), and
// `restore_after_child()` (called when the coroutine resumes after a child completed; only the thread-local
// policy needs it).
// -------------------------------------------------------------------------------------------------------------

struct default_new_policy {
  template<typename... Args>
  explicit default_new_policy(const Args&...) noexcept
  {
  }
  template<typename... Args>
  [[nodiscard]] static void* operator new(std::size_t size, const Args&...)
  {
    return detail::allocate_frame(nullptr, size);
  }
  static void operator delete(void* p, std::size_t size) noexcept { detail::deallocate_frame(p, size); }
  [[nodiscard]] static constexpr frame_context context() noexcept { return {}; }
  static constexpr void restore_after_child(frame_context) noexcept {}
};

struct allocator_arg_policy {
  std::pmr::memory_resource* resource_ = nullptr;

  template<typename... Args>
  explicit allocator_arg_policy(const Args&... args) noexcept : resource_(detail::find_pmr_resource(args...))
  {
  }
  template<typename... Args>
  [[nodiscard]] static void* operator new(std::size_t size, const Args&... args)
  {
    return detail::allocate_frame(detail::find_pmr_resource(args...), size);
  }
  static void operator delete(void* p, std::size_t size) noexcept { detail::deallocate_frame(p, size); }
  [[nodiscard]] frame_context context() const noexcept { return {resource_}; }
  static constexpr void restore_after_child(frame_context) noexcept {}
};

/// The ambient slot of the thread-local design (P4506R0's `std::pmr::get_current_frame_allocator()`).
inline thread_local std::pmr::memory_resource* current_frame_resource = nullptr;

/// RAII guard for the slot (P4506R0's `frame_allocator_guard`); valid only while nothing suspends in its scope.
class frame_resource_guard {
  std::pmr::memory_resource* saved_;
public:
  explicit frame_resource_guard(std::pmr::memory_resource* r) noexcept : saved_(current_frame_resource)
  {
    current_frame_resource = r;
  }
  ~frame_resource_guard() { current_frame_resource = saved_; }
  frame_resource_guard(const frame_resource_guard&) = delete;
  frame_resource_guard& operator=(const frame_resource_guard&) = delete;
};

struct thread_local_policy {
  std::pmr::memory_resource* resource_ = current_frame_resource;  // read at creation

  template<typename... Args>
  explicit thread_local_policy(const Args&...) noexcept
  {
  }
  template<typename... Args>
  [[nodiscard]] static void* operator new(std::size_t size, const Args&...)
  {
    return detail::allocate_frame(current_frame_resource, size);
  }
  static void operator delete(void* p, std::size_t size) noexcept { detail::deallocate_frame(p, size); }
  [[nodiscard]] frame_context context() const noexcept { return {resource_}; }
  // P4003R4: the slot is rewritten on every resumption so that it reaches every frame of a chain
  static void restore_after_child(frame_context caller) noexcept { current_frame_resource = caller.resource; }
};

struct caller_context_policy {
  frame_context ctx_;

  // No overload without a `frame_context` parameter: forgetting it in a declaration is a compile error
  // (no viable `operator new`, no viable promise constructor), not a silent fallback to the global heap.
  template<typename... Args>
    requires(detail::is_frame_context<Args> || ...)
  explicit caller_context_policy(const Args&... args) noexcept : ctx_(detail::find_frame_context(args...))
  {
  }
  template<typename... Args>
    requires(detail::is_frame_context<Args> || ...)
  [[nodiscard]] static void* operator new(std::size_t size, const Args&... args)
  {
    return detail::allocate_frame(detail::find_frame_context(args...).resource, size);
  }
  static void operator delete(void* p, std::size_t size) noexcept { detail::deallocate_frame(p, size); }
  [[nodiscard]] frame_context context() const noexcept { return ctx_; }
  static constexpr void restore_after_child(frame_context) noexcept {}
};

}  // namespace mp_coro::rejected_variant_a
