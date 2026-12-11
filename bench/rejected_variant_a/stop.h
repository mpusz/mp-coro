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
// Await-time context and cancellation as a third way for a coroutine to complete.
//
// Proposed language rules (emulated here in the library; see docs/coroutine-context.md):
//
//   1. Await-time context. When a coroutine awaits a child, the child's promise learns the awaiting promise
//      (its stop token, and anything else bound at the await). Today this needs the awaiter to be templated on
//      the caller's promise type; it is lost behind `std::coroutine_handle<>`.
//
//   2. "Stopped" completion. A coroutine can complete in three ways: return, throw, or stopped.
//      `promise.unhandled_stopped()` is the core hook (today only a library convention of `std::execution`):
//      it marks the coroutine as stopped and returns the handle to run next (the awaiting coroutine's own
//      `unhandled_stopped()`, or an ancestor that handles the stop). A stopped coroutine is never resumed;
//      its owner destroys its frame, which runs the destructors of its locals: unwinding without an exception.
//      In the language, `std::coroutine_handle<>` would gain a type-erased way to reach that hook (as it reaches
//      `resume` and `destroy` today), so it would work for every promise type and through type erasure.
//
//   3. Handling a stop in the body. A `stopped { ... }` handler (placeholder syntax, as in D4482R0) can only be
//      emulated by an adaptor around the awaited operation: `co_await stopped_as_optional(child())`.

#include <mp-coro/inplace_stop_token.h>
#include <atomic>
#include <concepts>
#include <coroutine>
#include <exception>
#include <optional>
#include <type_traits>

// Which compiler implements variant A (mpusz/llvm-project, branch `feature/coroutine-context-frame-hook`):
// `std::coroutine_handle<>` reaches `promise.unhandled_stopped()` through the frame, spelled
// `__builtin_coro_set_stopped(address)` in the prototype.
// Forced with `-DMP_CORO_LANG_FRAME_HOOK=0` (or `=1`), as the rules of language_support.h are.
#if defined(__has_builtin)
#if __has_builtin(__builtin_coro_set_stopped)
#define MP_CORO_DETAIL_HAS_FRAME_HOOK_PROTOTYPE 1
#endif
#endif
#ifndef MP_CORO_DETAIL_HAS_FRAME_HOOK_PROTOTYPE
#define MP_CORO_DETAIL_HAS_FRAME_HOOK_PROTOTYPE 0
#endif
#ifndef MP_CORO_LANG_FRAME_HOOK
#define MP_CORO_LANG_FRAME_HOOK MP_CORO_DETAIL_HAS_FRAME_HOOK_PROTOTYPE
#endif
#if MP_CORO_LANG_FRAME_HOOK && !MP_CORO_DETAIL_HAS_FRAME_HOOK_PROTOTYPE
#error "MP_CORO_LANG_FRAME_HOOK=1 needs a compiler that implements `std::coroutine_handle<>::set_stopped()`"
#endif

namespace mp_coro::rejected_variant_a {

#if MP_CORO_LANG_FRAME_HOOK
/// The proposed `std::coroutine_handle<>::set_stopped()`: completes the suspended coroutine `h` as stopped by calling
/// its `promise.unhandled_stopped()` through the frame (no type needed), and returns the coroutine to run next.
/// A promise without `unhandled_stopped()` calls `std::terminate()`.
[[nodiscard]] inline std::coroutine_handle<> set_stopped(std::coroutine_handle<> h) noexcept
{
  return std::coroutine_handle<>::from_address(__builtin_coro_set_stopped(h.address()));
}
#endif

/// Thrown into a *legacy* coroutine (one whose promise has no `unhandled_stopped()`) that awaited a child which
/// completed as stopped. This is the bridge to today's coroutines: the stop becomes an exception at the boundary.
struct operation_stopped : std::exception {
  [[nodiscard]] const char* what() const noexcept override { return "operation stopped"; }
};

/// Where a coroutine goes when it completes as stopped: `fn(arg)`; with the language rule and no `fn`, the coroutine
/// `arg` (an untyped frame address) completes as stopped too; with neither, nothing runs next.
struct stopped_handler {
  std::coroutine_handle<> (*fn)(void*) noexcept = nullptr;
  void* arg = nullptr;
  [[nodiscard]] std::coroutine_handle<> operator()() const noexcept
  {
    if (fn) return fn(arg);
#if MP_CORO_LANG_FRAME_HOOK
    if (arg) return set_stopped(std::coroutine_handle<>::from_address(arg));
#endif
    return std::noop_coroutine();
  }
};

/// Promise mix-in: await-time context (stop token) and the stopped completion.
class stop_promise_base {
  inplace_stop_token token_{};  // one pointer to the root's stop source: copying it costs no reference count
  stopped_handler on_stopped_{};
  bool stopped_ = false;
public:
  [[nodiscard]] inplace_stop_token get_stop_token() const noexcept { return token_; }
  [[nodiscard]] bool stop_requested() const noexcept { return token_.stop_requested(); }
  [[nodiscard]] bool stopped() const noexcept { return stopped_; }

  /// The proposed core hook: complete this coroutine as stopped, return what runs next.
  [[nodiscard]] std::coroutine_handle<> unhandled_stopped() noexcept
  {
    stopped_ = true;
    return on_stopped_();
  }

  /// Called by the awaiter at the await: binds the await-time context.
  void set_awaiting_context(inplace_stop_token token, stopped_handler on_stopped) noexcept
  {
    token_ = token;
    on_stopped_ = on_stopped;
  }
};

template<typename P>
concept stoppable_promise = requires(P& p) {
  { p.unhandled_stopped() } -> std::convertible_to<std::coroutine_handle<>>;
  { p.get_stop_token() } -> std::same_as<inplace_stop_token>;
};

namespace detail {

/// Stopped is handled by the caller: resume it (used by `stopped_as_optional` and by legacy callers).
[[nodiscard]] inline stopped_handler resume(std::coroutine_handle<> caller) noexcept
{
  return {[](void* a) noexcept -> std::coroutine_handle<> { return std::coroutine_handle<>::from_address(a); },
          caller.address()};
}

/// The await-time context the caller hands to a child. Works only through a *typed* handle.
template<typename P>
[[nodiscard]] inplace_stop_token stop_token_of(std::coroutine_handle<P> caller) noexcept
{
  if constexpr (!std::is_void_v<P> && stoppable_promise<P>)
    return caller.promise().get_stop_token();
  else
    return {};
}

/// Stopped propagates to the caller's `unhandled_stopped()`; a legacy caller is resumed and gets an exception.
template<typename P>
[[nodiscard]] stopped_handler propagate_to(std::coroutine_handle<P> caller) noexcept
{
  if constexpr (!std::is_void_v<P> && stoppable_promise<P>) {
#if MP_CORO_LANG_FRAME_HOOK
    return {nullptr, caller.address()};  // through the frame: `caller.set_stopped()`
#else
    // WORKAROUND(no compiler support): the hook is reachable only through the caller's promise type
    return {[](void* a) noexcept -> std::coroutine_handle<> { return static_cast<P*>(a)->unhandled_stopped(); },
            &caller.promise()};
#endif
  } else
    return resume(caller);
}

}  // namespace detail

/// `co_await stop_if_requested;` completes the coroutine as stopped if a stop was requested (a cancellation point).
struct stop_if_requested_t {
  explicit stop_if_requested_t() = default;
  // Generic form, usable from any stoppable promise; `basic_task` short-cuts it in `await_transform`.
  static constexpr bool await_ready() noexcept { return false; }
  template<stoppable_promise P>
  static std::coroutine_handle<> await_suspend(std::coroutine_handle<P> h) noexcept
  {
    auto& p = h.promise();
    if (!p.stop_requested()) return h;
#if MP_CORO_LANG_FRAME_HOOK
    return set_stopped(h);
#else
    return p.unhandled_stopped();  // WORKAROUND(no compiler support): through the typed handle
#endif
  }
  static constexpr void await_resume() noexcept {}
};
inline constexpr stop_if_requested_t stop_if_requested{};

/// `co_await get_stop_token` yields the stop token of the enclosing coroutine (await-time context).
struct get_stop_token_t {
  explicit get_stop_token_t() = default;
};
inline constexpr get_stop_token_t get_stop_token{};

/// A leaf that suspends until a stop is requested, possibly from another thread, and then completes as stopped.
/// Stands in for any pending I/O operation that registers a stop callback.
class until_stopped {
  struct callback {
    until_stopped* self;
    void operator()() const noexcept
    {
      // whoever comes second (this callback or `await_suspend`) delivers the stopped completion
      if (self->state_.exchange(fired) == suspended) self->on_stopped_().resume();
      // `self` may be destroyed by now: the resumed coroutine may have destroyed this frame
    }
  };
  enum : int { initial, suspended, fired };
  std::atomic<int> state_{initial};
  stopped_handler on_stopped_{};
  std::optional<inplace_stop_callback<callback>> cb_;
public:
  until_stopped() = default;
  until_stopped(until_stopped&&) = delete;

  static constexpr bool await_ready() noexcept { return false; }

  template<stoppable_promise P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> h) noexcept
  {
    auto& p = h.promise();
#if MP_CORO_LANG_FRAME_HOOK
    on_stopped_ = {nullptr, h.address()};  // through the frame: `h.set_stopped()`
#else
    // WORKAROUND(no compiler support): the hook is reachable only through the typed handle
    on_stopped_ = {[](void* a) noexcept -> std::coroutine_handle<> { return static_cast<P*>(a)->unhandled_stopped(); },
                   &p};
#endif
    if (const inplace_stop_token t = p.get_stop_token(); t.stop_possible()) cb_.emplace(t, callback{this});
    if (state_.exchange(suspended) == fired) return on_stopped_();  // stop requested before we got here
    return std::noop_coroutine();
  }
  static constexpr void await_resume() noexcept {}
};

}  // namespace mp_coro::rejected_variant_a
