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

// EXPERIMENT: the creation-time context of a coroutine frame (docs/coroutine-context/proposal.md).
//
// A coroutine that declares a `frame_context` parameter allocates its frame from it and hands it to the coroutines it
// creates. With the proposed language rule the caller does not name it (`mp_coro::current_coroutine_context()` below
// stands for the proposed `std::current_coroutine_context()`):
//
//   task<int> child(int x, frame_context ctx = current_coroutine_context());
//   task<int> parent(frame_context ctx = current_coroutine_context())
//   {
//     co_return co_await child(1);   // `child` gets `parent`'s promise.context(), i.e. `ctx`
//   }
//   sync_await(parent(frame_context{&arena}));   // a root names it once
//
// A coroutine of a promise with this mix-in must have a `frame_context` parameter, or it is ill-formed: a context
// cannot be lost silently halfway down a chain. A root that wants `::operator new` passes `frame_context{}`.

#include <mp-coro/bits/language_support.h>
#include <coroutine>
#include <cstddef>
#include <cstring>
#include <memory_resource>
#include <new>
#include <type_traits>

namespace mp_coro {

/// What a coroutine hands to the coroutines it creates. In this experiment: only the frame allocator.
struct frame_context {
  std::pmr::memory_resource* resource = nullptr;  // `nullptr` means `::operator new`
  friend constexpr bool operator==(const frame_context&, const frame_context&) = default;
};

#if MP_CORO_LANG_COROUTINE_CONTEXT
/// The context of the coroutine that calls the function whose default argument this is; written directly in a
/// coroutine body, that coroutine's context. Like `std::source_location::current()`, the compiler evaluates the
/// default argument below at the outermost call site. Ill-formed where that is not a coroutine.
[[nodiscard]] inline frame_context current_coroutine_context(
  frame_context ctx = __builtin_current_coroutine_context()) noexcept
{
  return ctx;
}
#else
// WORKAROUND(no compiler support): `co_await current_context` yields the enclosing coroutine's `promise.context()`;
// the caller passes it on explicitly (`co_await child(1, co_await current_context)`), which is what the compiler
// generates for `std::current_coroutine_context()` in a default argument.
struct current_context_t {
  explicit current_context_t() = default;
};
inline constexpr current_context_t current_context{};
#endif

namespace detail {

inline constexpr std::size_t frame_alignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

// The resource is stored in a footer behind the frame, so `operator delete` needs no ambient state.
constexpr std::size_t frame_footer_offset(std::size_t size) noexcept
{
  constexpr std::size_t a = alignof(std::pmr::memory_resource*);
  return (size + a - 1) & ~(a - 1);
}

template<typename T>
inline constexpr bool is_frame_context = std::is_same_v<std::remove_cvref_t<T>, frame_context>;

template<typename... Args>
inline constexpr bool has_frame_context = (is_frame_context<Args> || ...);

[[nodiscard]] constexpr frame_context find_frame_context() noexcept { return {}; }

template<typename First, typename... Rest>
[[nodiscard]] constexpr frame_context find_frame_context(const First& first, const Rest&... rest) noexcept
{
  if constexpr (is_frame_context<First>)
    return first;
  else
    return find_frame_context(rest...);
}

}  // namespace detail

/// Promise mix-in for a coroutine type that adopts the creation-time context: the frame comes from the coroutine's
/// `frame_context` parameter, and `context()` is what the coroutines it creates inherit. Public, like
/// `std::execution::with_awaitable_senders`: what any coroutine framework needs for this is mechanical.
class frame_context_promise {
  frame_context ctx_;

  // GCC inlines `::operator new` into the coroutine and then reports it as mismatched with the class
  // `operator delete` below (-Wmismatched-new-delete). The two class functions are a matched pair, so this is a
  // false positive; keeping the call out of line silences it.
#if defined(__GNUC__) && !defined(__clang__)
  [[gnu::noinline]]
#endif
  static void* allocate_default(std::size_t size)
  {
    return ::operator new(size);
  }
public:
  // A `static_assert`, not a `requires`-clause: when no promise constructor takes the coroutine's parameters, the
  // promise is default-constructed instead ([dcl.fct.def.coroutine]). A constraint would make the error about a
  // default constructor and an empty argument list, and a promise with a default constructor would compile without
  // the context.
  template<typename... Args>
  explicit frame_context_promise(const Args&... args) noexcept : ctx_(detail::find_frame_context(args...))
  {
    static_assert(detail::has_frame_context<Args...>,
                  "a coroutine of this task type needs a `frame_context` parameter, e.g. "
                  "`frame_context ctx = current_coroutine_context()`");
  }

  template<typename... Args>
  [[nodiscard]] static void* operator new(std::size_t size, const Args&... args)
  {
    std::pmr::memory_resource* const r = detail::find_frame_context(args...).resource;
    const std::size_t total = detail::frame_footer_offset(size) + sizeof(r);
    void* const p = r ? r->allocate(total, detail::frame_alignment) : allocate_default(total);
    std::memcpy(static_cast<char*>(p) + detail::frame_footer_offset(size), &r, sizeof(r));
    return p;
  }

  static void operator delete(void* p, std::size_t size) noexcept
  {
    std::pmr::memory_resource* r = nullptr;
    std::memcpy(&r, static_cast<const char*>(p) + detail::frame_footer_offset(size), sizeof(r));
    const std::size_t total = detail::frame_footer_offset(size) + sizeof(r);
    if (r)
      r->deallocate(p, total, detail::frame_alignment);
    else
      ::operator delete(p, total);
  }

  /// Read by `std::current_coroutine_context()` in the default arguments of the coroutines this one calls.
  [[nodiscard]] frame_context context() const noexcept { return ctx_; }

#if !MP_CORO_LANG_COROUTINE_CONTEXT
  // WORKAROUND(no compiler support): see `current_context`
  [[nodiscard]] auto await_transform(current_context_t) noexcept  // not `const`: see `stop_promise`
  {
    struct ready {
      frame_context ctx;
      static constexpr bool await_ready() noexcept { return true; }
      static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
      [[nodiscard]] constexpr frame_context await_resume() const noexcept { return ctx; }
    };
    return ready{ctx_};
  }
#endif
};

}  // namespace mp_coro
