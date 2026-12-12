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

// EXPERIMENT: "stopped" as a third way for a coroutine to complete, signaled by the awaiter
// (docs/coroutine-context.md).
//
// With the proposed language rule (MP_CORO_LANG_AWAIT_STOPPED):
//
//   - An awaiter may declare `bool await_stopped()`. Before `await_resume()`, the compiler asks it; on true the
//     coroutine's promise gets `return_stopped()` (as `co_return;` gives it `return_void()`), the coroutine leaves
//     every scope (the destructors run, no `catch` sees it) and goes on to `final_suspend`. Its own awaiter then
//     reports the stop to the coroutine awaiting it.
//   - Awaiting an awaiter that may stop in a coroutine whose promise has no `return_stopped()` is ill-formed.
//     An awaiter that cannot stop declares no `await_stopped()`, or a `static constexpr` one returning `false`.
//   - The stop token is await-time environment: the awaiting promise hands its token to what it awaits.
//
// This header has the pieces a library needs on top of that: a cancellation point, the stop token of the
// enclosing coroutine, an adaptor that handles a stop around one await, a leaf that waits for a stop, and the
// promise mix-in that the library's coroutine types share.

#include <mp-coro/bits/get_awaiter.h>
#include <mp-coro/bits/language_support.h>
#include <mp-coro/inplace_stop_token.h>
#include <atomic>
#include <concepts>
#include <coroutine>
#include <exception>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace mp_coro {

/// `co_await stop_if_requested;` completes the coroutine as stopped if a stop was requested (a cancellation point).
struct stop_if_requested_t {
  explicit stop_if_requested_t() = default;
};
inline constexpr stop_if_requested_t stop_if_requested{};

/// `co_await get_stop_token` yields the stop token of the enclosing coroutine.
struct get_stop_token_t {
  explicit get_stop_token_t() = default;
};
inline constexpr get_stop_token_t get_stop_token{};

namespace detail {

template<typename A>
using awaiter_type_t = std::remove_cvref_t<decltype(get_awaiter(std::declval<A>()))>;

template<typename Aw>
concept declares_await_stopped = requires(Aw& a) {
  { a.await_stopped() } -> std::convertible_to<bool>;
};

// a `static constexpr bool await_stopped()` returning false: the awaiter never stops
template<typename Aw>
concept never_stops = requires { typename std::bool_constant<Aw::await_stopped()>; } && !Aw::await_stopped();

}  // namespace detail

/// An awaitable whose awaiter may report a stop: awaiting it needs `return_stopped()` in the awaiting promise.
template<typename A>
concept may_stop =
  detail::declares_await_stopped<detail::awaiter_type_t<A>> && !detail::never_stops<detail::awaiter_type_t<A>>;

/// The result of an operation that may complete as stopped: empty when it stopped.
template<typename T>
using stopped_optional = std::optional<std::conditional_t<
  std::is_void_v<T>, std::monostate,
  std::conditional_t<std::is_reference_v<T>, std::reference_wrapper<std::remove_reference_t<T>>, T>>>;

#if !MP_CORO_LANG_AWAIT_STOPPED
// WORKAROUND(no compiler support): the only way out of a running coroutine body is an exception. The library's
// promises throw `stop_unwind` where the compiler would leave the body, and recognize it in `unhandled_exception()`.
// Not derived from `std::exception`, so only a `catch (...)` sees it; with the language nothing does.
struct stop_unwind {};

// WORKAROUND(no compiler support): a coroutine type that does not ask `await_stopped()` gets this exception from an
// awaiter that stopped. With the language such a `co_await` does not compile.
struct operation_stopped : std::exception {
  [[nodiscard]] const char* what() const noexcept override { return "operation stopped"; }
};
#endif

namespace detail {

/// Promise mix-in of the library's coroutine types: the stop token they hand to what they await, and the stopped
/// completion.
class stop_promise {
  inplace_stop_token token_{};
  bool stopped_ = false;

#if !MP_CORO_LANG_AWAIT_STOPPED
  // WORKAROUND(no compiler support): the check the compiler generates after every resumption
  template<typename Aw>
  struct checked {
    Aw aw;  // a reference when the awaitable is its own awaiter: it lives until the end of the full-expression
    stop_promise* p;
    bool await_ready() { return aw.await_ready(); }
    template<typename H>
    decltype(auto) await_suspend(H h)
    {
      return aw.await_suspend(h);
    }
    decltype(auto) await_resume()
    {
      if (aw.await_stopped()) {
        p->return_stopped();
        throw stop_unwind{};
      }
      return aw.await_resume();
    }
  };
#endif

public:
  [[nodiscard]] inplace_stop_token get_stop_token() const noexcept { return token_; }
  void set_stop_token(inplace_stop_token token) noexcept { token_ = token; }

  /// Run when the body was left because an awaiter reported a stop.
  void return_stopped() noexcept { stopped_ = true; }
  [[nodiscard]] bool stopped() const noexcept { return stopped_; }

  template<typename A>
  decltype(auto) await_transform(A&& a)
  {
    // await-time environment: what is awaited gets this coroutine's stop token
    if constexpr (requires { a.set_stop_token(token_); }) a.set_stop_token(token_);
    if constexpr (requires { await_transform_hook(std::forward<A>(a), *this); }) {
      // another library's awaitables (e.g. senders), through a hook found by argument-dependent lookup
#if !MP_CORO_LANG_AWAIT_STOPPED
      using Aw = decltype(await_transform_hook(std::forward<A>(a), *this));
      if constexpr (may_stop<Aw>)
        return checked<Aw>{await_transform_hook(std::forward<A>(a), *this), this};  // WORKAROUND(no compiler support)
      else
#endif
        return await_transform_hook(std::forward<A>(a), *this);
    } else {
#if !MP_CORO_LANG_AWAIT_STOPPED
      using Aw = decltype(get_awaiter(std::forward<A>(a)));
      if constexpr (may_stop<A>)
        return checked<Aw>{get_awaiter(std::forward<A>(a)), this};  // WORKAROUND(no compiler support)
      else
#endif
        return std::forward<A>(a);
    }
  }

  // not `const`: a `const` overload would lose to the template above for `co_await stop_if_requested`
  [[nodiscard]] auto await_transform(stop_if_requested_t) noexcept
  {
    struct awaiter {
      bool stop;
      static constexpr bool await_ready() noexcept { return true; }
      static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
      [[nodiscard]] constexpr bool await_stopped() const noexcept { return stop; }
      static constexpr void await_resume() noexcept {}
    };
#if MP_CORO_LANG_AWAIT_STOPPED
    return awaiter{token_.stop_requested()};
#else
    return checked<awaiter>{awaiter{token_.stop_requested()}, this};  // WORKAROUND(no compiler support)
#endif
  }

  [[nodiscard]] auto await_transform(get_stop_token_t) noexcept
  {
    struct awaiter {
      inplace_stop_token token;
      static constexpr bool await_ready() noexcept { return true; }
      static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
      [[nodiscard]] constexpr inplace_stop_token await_resume() const noexcept { return token; }
    };
    return awaiter{token_};
  }

#if !MP_CORO_LANG_AWAIT_STOPPED
  // WORKAROUND(no compiler support): true when the exception being handled is the emulated stop. It is recognized
  // by its type, not by `stopped_`: a `catch (...)` may have swallowed the stop and the body may have failed later,
  // and then the failure wins.
  [[nodiscard]] bool unwound_by_stop() noexcept
  {
    try {
      throw;
    } catch (const stop_unwind&) {
      return true;
    } catch (...) {
      stopped_ = false;
      return false;
    }
  }
#endif
};

}  // namespace detail

/// A promise that hands a stop token to what it awaits (`until_stopped` and senders read it).
template<typename P>
concept stoppable_promise = requires(P& p) {
  { p.get_stop_token() } -> std::same_as<inplace_stop_token>;
};

/// Handles a stop around one await (what a `stopped { }` handler block would do): an empty optional when the awaited
/// operation completed as stopped. Its awaiter declares no `await_stopped()`, so any coroutine can await it.
template<may_stop A>
class [[nodiscard]] stopped_as_optional {
  using inner_awaiter = detail::awaiter_type_t<A>;
  A awaitable_;  // a reference for an lvalue awaitable, a value for an rvalue one
public:
  explicit stopped_as_optional(A&& a) : awaitable_(std::forward<A>(a)) {}

  void set_stop_token(inplace_stop_token token) noexcept
    requires requires(A& a) { a.set_stop_token(token); }
  {
    awaitable_.set_stop_token(token);
  }

  class awaiter {
    inner_awaiter aw_;
    using result_type = decltype(std::declval<inner_awaiter&>().await_resume());
  public:
    explicit awaiter(inner_awaiter aw) : aw_(std::move(aw)) {}
    bool await_ready() { return aw_.await_ready(); }
    template<typename P>
    decltype(auto) await_suspend(std::coroutine_handle<P> h)
    {
      return aw_.await_suspend(h);
    }
    // no `await_stopped()`: the stop is handled here
    stopped_optional<result_type> await_resume()
    {
      if (aw_.await_stopped()) return std::nullopt;
      if constexpr (std::is_void_v<result_type>) {
        aw_.await_resume();
        return std::monostate{};
      } else
        return aw_.await_resume();
    }
  };

  awaiter operator co_await() && { return awaiter{detail::get_awaiter(std::forward<A>(awaitable_))}; }
};

template<may_stop A>
stopped_as_optional(A&&) -> stopped_as_optional<A>;

/// A leaf that suspends until a stop is requested, possibly from another thread, and then reports it. It resumes the
/// coroutine with an ordinary `resume()`, as any pending I/O operation that registers a stop callback would.
class until_stopped {
  struct callback {
    until_stopped* self;
    void operator()() const noexcept
    {
      self->stopped_ = true;
      // whoever comes second (this callback or `await_suspend`) resumes the coroutine
      if (self->state_.exchange(fired, std::memory_order_acq_rel) == suspended) self->handle_.resume();
      // `self` may be destroyed by now: the resumed coroutine unwound and its frame may be gone
    }
  };
  enum : int { initial, suspended, fired };
  std::atomic<int> state_{initial};
  bool stopped_ = false;
  std::coroutine_handle<> handle_;
  std::optional<inplace_stop_callback<callback>> cb_;
public:
  until_stopped() = default;
  until_stopped(until_stopped&&) = delete;

  static constexpr bool await_ready() noexcept { return false; }
  template<stoppable_promise P>
  bool await_suspend(std::coroutine_handle<P> h) noexcept
  {
    handle_ = h;
    if (const inplace_stop_token t = h.promise().get_stop_token(); t.stop_possible()) cb_.emplace(t, callback{this});
    return state_.exchange(suspended, std::memory_order_acq_rel) != fired;  // false: stop already requested
  }
  [[nodiscard]] bool await_stopped() const noexcept { return stopped_; }
  static constexpr void await_resume() noexcept {}
};

}  // namespace mp_coro
