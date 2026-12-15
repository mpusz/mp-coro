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
// (docs/coroutine-context/proposal.md).
//
// With the proposed language rule (MP_CORO_LANG_AWAIT_STOPPED):
//
//   - An awaiter may declare `bool await_stopped()`. Before `await_resume()`, the compiler asks it; on true the
//     coroutine's promise gets `return_stopped()` (as `co_return;` gives it `return_void()`), the coroutine leaves
//     every scope (the destructors run, no `catch` sees it) and goes on to `final_suspend`. Its own awaiter then
//     reports the stop to the coroutine awaiting it.
//   - Awaiting an awaiter that may stop in a coroutine whose promise has no `return_stopped()` is ill-formed.
//     An awaiter that cannot stop declares no `await_stopped()`, or a `static constexpr` one returning `false`.
//   - The stop token is await-time environment: an awaiter reads it from the awaiting promise in `await_suspend`,
//     `get_stop_token(get_env(h.promise()))`, the protocol of `std::execution` (`mp-coro/env.h`).
//
// This header has the pieces a library needs on top of that: a cancellation point, the stop token of the
// enclosing coroutine, an adaptor that handles a stop around one await, a leaf that waits for a stop, and the
// promise mix-in that the library's coroutine types share.

#include <mp-coro/bits/get_awaiter.h>
#include <mp-coro/bits/language_support.h>
#include <mp-coro/env.h>
#include <mp-coro/inplace_stop_token.h>
#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory_resource>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

namespace mp_coro {

namespace detail {

// The sender interface of `stop_if_requested`, declared here and defined in `mp-coro/experimental/stdexec.h`, the
// only header that depends on an implementation of std::execution. Without that header these stay incomplete, and
// `stop_if_requested` is only the awaitable of the library's task.
struct sender_tag;

template<typename Self>
struct stop_if_requested_completions;

template<typename Rcvr>
struct stop_if_requested_operation;

template<typename Promise>
struct stop_if_requested_awaiter;

}  // namespace detail

/// A cancellation point: completes as stopped if a stop was requested, and does nothing otherwise.
///
/// `co_await stop_if_requested;` in the library's task reads the task's stop token, and the coroutine never suspends.
/// With `mp-coro/experimental/stdexec.h` it is also a sender that reads `get_stop_token` from the receiver's
/// environment and completes with `set_stopped()` or `set_value()`, and in another coroutine type `as_awaitable` gives
/// the same check without a suspension and without connecting a receiver.
struct stop_if_requested_t {
  explicit stop_if_requested_t() = default;

  using sender_concept = detail::sender_tag;

  template<typename Self, typename... Env>
  static consteval auto get_completion_signatures() noexcept
  {
    return typename detail::stop_if_requested_completions<Self>::type{};
  }

  template<typename Rcvr>
  [[nodiscard]] detail::stop_if_requested_operation<Rcvr> connect(Rcvr rcvr) const
    noexcept(std::is_nothrow_move_constructible_v<Rcvr>)
  {
    return detail::stop_if_requested_operation<Rcvr>{std::move(rcvr)};
  }

  // It completes on the execution agent that started it, so [exec.affine] needs no scheduling operation: in
  // `std::execution::task`, whose `await_transform` wraps every sender in `affine`, the member below is still used.
  [[nodiscard]] constexpr stop_if_requested_t affine() const noexcept { return *this; }

  // [exec.as.awaitable] uses this member before it would connect the sender to a receiver of the awaiting promise
  template<typename Promise>
  [[nodiscard]] detail::stop_if_requested_awaiter<Promise> as_awaitable(Promise& promise) const noexcept
  {
    return detail::stop_if_requested_awaiter<Promise>(promise);
  }
};
inline constexpr stop_if_requested_t stop_if_requested{};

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

// What `co_await a` awaits in a coroutine with the promise `P`: the result of `p.await_transform(a)` if the promise has
// one that accepts `a`, otherwise `a` itself ([expr.await]). `void`: no promise, `a` is awaited as it is.
template<typename A, typename P>
struct awaited {
  using type = A;
};

template<typename A, typename P>
  requires(!std::is_void_v<P>) && requires(P& p) { p.await_transform(std::declval<A>()); }
struct awaited<A, P> {
  using type = decltype(std::declval<P&>().await_transform(std::declval<A>()));
};

// WORKAROUND(no compiler support): the emulation's `await_transform` wraps an awaiter that may stop in one that checks
// it, which no longer declares `await_stopped()`; this looks through it
template<typename Aw>
struct unchecked {
  using type = Aw;
};

template<typename Aw>
  requires requires { typename Aw::checked_awaiter; }
struct unchecked<Aw> {
  using type = Aw::checked_awaiter;
};

template<typename A, typename P>
using awaiter_in_t = unchecked<awaiter_type_t<typename awaited<A, P>::type>>::type;

}  // namespace detail

/// An awaitable whose awaiter may report a stop when awaited in a coroutine with the promise `Promise` (after its
/// `await_transform`; `void`: awaited as it is). Awaiting it needs `return_stopped()` in that promise. This is the
/// property the compiler computes for the rule that a promise without `return_stopped()` cannot await it.
template<typename A, typename Promise = void>
concept may_stop = detail::declares_await_stopped<detail::awaiter_in_t<A, Promise>> &&
                   !detail::never_stops<detail::awaiter_in_t<A, Promise>>;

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

/// The environment of the library's promises: the stop token, and the allocator the coroutine's frame came from, so
/// that what the coroutine awaits can allocate from it too (as `std::execution::task`'s environment does).
struct promise_env {
  inplace_stop_token token;
  std::pmr::memory_resource* resource = nullptr;  // `nullptr`: `operator new`

  template<typename Query>
    requires is_stop_token_query<Query>
  [[nodiscard]] constexpr inplace_stop_token query(Query) const noexcept
  {
    return token;
  }

  template<typename Query>
    requires is_allocator_query<Query>
  [[nodiscard]] std::pmr::polymorphic_allocator<std::byte> query(Query) const noexcept
  {
    return {resource != nullptr ? resource : std::pmr::new_delete_resource()};
  }
};

/// Promise mix-in of the library's coroutine types: the stop token that what they await reads from their environment,
/// and the stopped completion.
class stop_promise {
  inplace_stop_token token_{};
  std::pmr::memory_resource* resource_ = nullptr;
  bool stopped_ = false;

#if !MP_CORO_LANG_AWAIT_STOPPED
  // WORKAROUND(no compiler support): the check the compiler generates after every resumption
  template<typename Aw>
  struct checked {
    using checked_awaiter = std::remove_cvref_t<Aw>;  // for `may_stop<A, Promise>`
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
  
  // the same, for an awaitable that the hook gives (not its awaiter): the awaiter may refer to it, so it is kept here,
  // in the temporary that lives until the end of the full-expression
  template<typename A>
  struct checked_awaitable {
    A awaitable;
    stop_promise* p;
    auto operator co_await() &&
    {
      using Aw = decltype(get_awaiter(std::move(awaitable)));
      return checked<Aw>{get_awaiter(std::move(awaitable)), p};
    }
  };
#endif

public:
  /// What an awaiter reads in `await_suspend`: `get_stop_token(get_env(h.promise()))`, `get_allocator(...)`.
  [[nodiscard]] promise_env get_env() const noexcept { return {token_, resource_}; }
  /// The memory resource the coroutine's frame came from (`frame_context`), reported by `get_allocator`.
  void set_frame_resource(std::pmr::memory_resource* resource) noexcept { resource_ = resource; }
  /// Set by whoever starts the coroutine: the awaiter of a task, from the awaiting coroutine's environment, or a root.
  void set_stop_token(inplace_stop_token token) noexcept { token_ = token; }

  /// Run when the body was left because an awaiter reported a stop.
  void return_stopped() noexcept { stopped_ = true; }
  [[nodiscard]] bool stopped() const noexcept { return stopped_; }

  template<typename A>
  decltype(auto) await_transform(A&& a)
  {
    if constexpr (requires { await_transform_hook(std::forward<A>(a), *this); }) {
      // another library's awaitables (e.g. senders), through a hook found by argument-dependent lookup
#if !MP_CORO_LANG_AWAIT_STOPPED
      using Aw = decltype(await_transform_hook(std::forward<A>(a), *this));
      if constexpr (may_stop<Aw> && requires(Aw& aw) { aw.await_ready(); })
        return checked<Aw>{await_transform_hook(std::forward<A>(a), *this), this};  // WORKAROUND(no compiler support)
      else if constexpr (may_stop<Aw>)
        return checked_awaitable<Aw>{await_transform_hook(std::forward<A>(a), *this), this};  // WORKAROUND(ditto)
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

  // `co_await get_stop_token`: a convenience of this library; `std::execution::task` spells it
  // `co_await read_env(get_stop_token)`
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

namespace detail {

/// The stop token of the coroutine that awaits an awaiter, as an `inplace_stop_token`, read from the awaiting
/// promise's environment in `await_suspend`. A token of another type is forwarded to a source of this type, which is
/// then allocated; `inplace_stop_token` and a token that can never be stopped need nothing.
class awaiting_stop_token {
  struct bridge_base {
    virtual ~bridge_base() = default;
    // A forwarded stop may complete the whole chain on this thread, inside `source.request_stop()`, and destroy the
    // awaiter that owns this bridge. The source must outlive `request_stop()`, so the bridge then frees itself only
    // after it returned.
    inplace_stop_source source;
    std::atomic<std::thread::id> forwarding_thread{};
    bool released = false;

    void forward() noexcept
    {
      forwarding_thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
      source.request_stop();
      forwarding_thread.store(std::thread::id{}, std::memory_order_relaxed);
      if (released) delete this;  // released from inside `request_stop()`; nothing touches `*this` afterwards
    }
    void release() noexcept
    {
      if (forwarding_thread.load(std::memory_order_relaxed) == std::this_thread::get_id())
        released = true;
      else
        delete this;  // a forwarding on another thread is waited for by the callback's destructor
    }
  };
  template<typename Token>
  struct bridge final : bridge_base {
    struct forward_fn {
      bridge_base* self;
      void operator()() const noexcept { self->forward(); }
    };
    stop_callback_for_t<Token, forward_fn> callback;  // may run in its constructor: `source` is already constructed
    explicit bridge(Token token) : callback(std::move(token), forward_fn{this}) {}
  };

  inplace_stop_token token_{};
  bridge_base* bridge_ = nullptr;

public:
  awaiting_stop_token() = default;
  // an awaiter may be moved before it is awaited, never after
  awaiting_stop_token(awaiting_stop_token&& other) noexcept :
      token_(other.token_), bridge_(std::exchange(other.bridge_, nullptr))
  {
  }
  awaiting_stop_token& operator=(awaiting_stop_token&&) = delete;
  ~awaiting_stop_token()
  {
    if (bridge_) bridge_->release();
  }

  /// Whether the awaiting coroutine has an environment; `std::noop_coroutine()`, used by a root that drives an
  /// awaiter itself, has none worth reading.
  template<typename P>
  static constexpr bool has_env = requires(std::coroutine_handle<P> h) { h.promise().get_env(); };

  template<typename P>
  void bind(const P& promise)
  {
    using env_type = std::remove_cvref_t<decltype(get_env(promise))>;
    auto token = env_stop_token<env_type>::get(get_env(promise));
    using token_type = decltype(token);
    if constexpr (std::same_as<token_type, inplace_stop_token>)
      token_ = token;
    else if constexpr (!unstoppable_token<token_type>) {
      if (!token.stop_possible()) return;
      auto* const b = new bridge<token_type>(std::move(token));
      token_ = b->source.get_token();
      bridge_ = b;
    }
  }

  [[nodiscard]] inplace_stop_token get() const noexcept { return token_; }
};

}  // namespace detail

/// Handles a stop around one await (what a `stopped { }` handler block would do): an empty optional when the awaited
/// operation completed as stopped. Its awaiter declares no `await_stopped()`, so any coroutine can await it.
template<may_stop A>
class [[nodiscard]] stopped_as_optional {
  // a reference when the awaitable is its own awaiter (it may be immovable): `awaitable_` outlives the awaiter, both
  // live until the end of the full-expression of the `co_await`
  using inner_awaiter = decltype(detail::get_awaiter(std::declval<A>()));
  // A reference for an lvalue awaitable, a value for an rvalue one. An immovable rvalue (a leaf that registers a stop
  // callback) is held by reference: it is a temporary of the same full-expression, `co_await
  // stopped_as_optional(leaf{})`.
  using stored = std::conditional_t<std::is_move_constructible_v<std::remove_cvref_t<A>>, A, A&&>;
  stored awaitable_;
public:
  explicit stopped_as_optional(A&& a) : awaitable_(std::forward<A>(a)) {}

  class awaiter {
    inner_awaiter aw_;
    using result_type = decltype(std::declval<inner_awaiter&>().await_resume());
  public:
    explicit awaiter(inner_awaiter&& aw) : aw_(std::forward<inner_awaiter>(aw)) {}
    bool await_ready() { return aw_.await_ready(); }
    template<typename P>
    decltype(auto) await_suspend(std::coroutine_handle<P> h)
    {
      return aw_.await_suspend(h);  // the inner awaiter reads the environment from the same promise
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
  detail::awaiting_stop_token token_;
  std::optional<inplace_stop_callback<callback>> cb_;
public:
  until_stopped() = default;
  until_stopped(until_stopped&&) = delete;

  static constexpr bool await_ready() noexcept { return false; }
  /// Any coroutine whose promise provides an environment with a stop token can await it.
  template<typename P>
  bool await_suspend(std::coroutine_handle<P> h)
  {
    handle_ = h;
    token_.bind(h.promise());
    if (const inplace_stop_token t = token_.get(); t.stop_possible()) cb_.emplace(t, callback{this});
    return state_.exchange(suspended, std::memory_order_acq_rel) != fired;  // false: stop already requested
  }
  [[nodiscard]] bool await_stopped() const noexcept { return stopped_; }
  static constexpr void await_resume() noexcept {}
};

}  // namespace mp_coro
