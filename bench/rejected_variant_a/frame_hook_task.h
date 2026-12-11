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

// REJECTED DESIGN, kept only as a column of the benchmarks (bench/*.cpp); nothing else uses it.
//
// Variant A ("frame hook"): the stopped completion is signalled to the promise of the coroutine that sees the stop
// (`unhandled_stopped()`), and no coroutine is resumed; the frames are destroyed later by their owners, as in
// `std::execution::task`. It was rejected for functional reasons (docs/coroutine-context.md): a coroutine cannot
// react to the stop in its own body. The target design (variant B, `await_stopped()` on the awaiter) is
// `mp_coro::task` itself.
//
// A lazy task with both customization points of docs/coroutine-context.md:
//   - creation time: the frame allocator, through `AllocPolicy` (frame_context.h)
//   - await time:    stop token and the "stopped" completion (stop.h)
// One template parameter for users (`task<T>`); the policy parameter exists only to compare the mechanisms.

#include "frame_context.h"
#include "stop.h"
#include <mp-coro/bits/noncopyable.h>
#include <mp-coro/bits/task_promise_storage.h>
#include <mp-coro/coro_handle.h>
#include <concepts>
#include <coroutine>
#include <latch>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace mp_coro::rejected_variant_a {

template<typename T>
using nonvoid_t = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

template<typename T, typename AllocPolicy>
class stopped_as_optional_awaiter;

/// The environment of a task's promise (`promise.get_env()`): its await-time context. Other libraries answer their
/// queries with an `env_query(tag, env)` function found by argument-dependent lookup (none in this repository yet).
class promise_env {
  inplace_stop_token token_;
public:
  explicit constexpr promise_env(inplace_stop_token token) noexcept : token_(token) {}
  [[nodiscard]] constexpr inplace_stop_token stop_token() const noexcept { return token_; }

  template<typename Query>
    requires requires(Query q, const promise_env& env) { env_query(q, env); }
  [[nodiscard]] constexpr decltype(auto) query(Query q) const noexcept
  {
    return env_query(q, *this);
  }
};

template<typename T = void, typename AllocPolicy = caller_context_policy>
class [[nodiscard]] basic_task {
public:
  using value_type = T;
  using policy_type = AllocPolicy;

  struct promise_type :
      private mp_coro::detail::noncopyable,
      mp_coro::detail::task_promise_storage<T>,
      stop_promise_base,
      AllocPolicy {
    std::coroutine_handle<> continuation = std::noop_coroutine();

    // The coroutine's parameters reach the policy (today's parameter preview), so `caller_context_policy`
    // can pick the `frame_context` argument and refuse a coroutine declared without one.
    template<typename... Args>
      requires std::constructible_from<AllocPolicy, const Args&...>
    explicit promise_type(const Args&... args) noexcept : AllocPolicy(args...)
    {
    }

    static std::suspend_always initial_suspend() noexcept { return {}; }

    static auto final_suspend() noexcept
    {
      struct final_awaiter : std::suspend_always {
        static std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept
        {
          return h.promise().continuation;
        }
      };
      return final_awaiter{};
    }

    basic_task get_return_object() noexcept { return basic_task{*this}; }

    [[nodiscard]] promise_env get_env() const noexcept { return promise_env{this->get_stop_token()}; }

    // --- await_transform: pass everything through, answer the context queries without suspending ---
    // Another library adapts its awaitables (e.g. senders) with an `await_transform_hook(a, promise)` function
    // found by argument-dependent lookup (`mp-coro/experimental/stdexec.h` has the one for senders).
    template<typename A>
    decltype(auto) await_transform(A&& a)
    {
      if constexpr (requires { await_transform_hook(std::forward<A>(a), *this); })
        return await_transform_hook(std::forward<A>(a), *this);
      else
        return std::forward<A>(a);
    }

    // creation-time context: what the proposed `std::current_coroutine_context()` would read
    auto await_transform(current_context_t) noexcept
    {
      struct ready {
        frame_context ctx;
        static constexpr bool await_ready() noexcept { return true; }
        static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
        [[nodiscard]] constexpr frame_context await_resume() const noexcept { return ctx; }
      };
      return ready{this->context()};
    }

    // await-time context
    auto await_transform(get_stop_token_t) noexcept
    {
      struct ready {
        inplace_stop_token token;
        static constexpr bool await_ready() noexcept { return true; }
        static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
        [[nodiscard]] constexpr inplace_stop_token await_resume() const noexcept { return token; }
      };
      return ready{this->get_stop_token()};
    }

    // cancellation point: no suspension unless a stop was requested
    auto await_transform(stop_if_requested_t) noexcept
    {
      struct cp {
        promise_type* p;
        [[nodiscard]] bool await_ready() const noexcept { return !p->stop_requested(); }
        [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) const noexcept
        {
#if MP_CORO_LANG_FRAME_HOOK
          return set_stopped(h);  // the untyped handle reaches `unhandled_stopped()` through the frame
#else
          (void)h;
          return p->unhandled_stopped();  // WORKAROUND(no compiler support)
#endif
        }
        static constexpr void await_resume() noexcept {}
      };
      return cp{this};
    }
  };

  basic_task(basic_task&&) noexcept = default;
  basic_task& operator=(basic_task&&) noexcept = default;

  auto operator co_await() && noexcept { return awaiter<true>{*handle_}; }
  auto operator co_await() & noexcept { return awaiter<false>{*handle_}; }

  /// Runs the task on this thread as the root of a chain, with an optional stop token.
  /// Valid only for chains that complete synchronously (no leaf resumes on another thread).
  /// Returns an empty optional when the chain completed as stopped.
  [[nodiscard]] std::optional<nonvoid_t<T>> run_inline(inplace_stop_token token = {}) &&
  {
    auto& p = handle_->promise();
    p.set_awaiting_context(token, stopped_handler{});  // root: stopped ends here
    handle_->resume();
    if (p.stopped()) return std::nullopt;
    if constexpr (std::is_void_v<T>) {
      p.get();
      return std::monostate{};
    } else
      return std::move(p).get();
  }

  /// Starts the task as the root of a chain, for adaptors such as a sender: `continuation` is resumed when it
  /// completes with a value or an exception, `on_stopped` is called when it completes as stopped. The task may
  /// complete, and its owner be destroyed, before this function returns.
  void start_root(inplace_stop_token token, std::coroutine_handle<> continuation, stopped_handler on_stopped) & noexcept
  {
    auto& p = handle_->promise();
    p.continuation = continuation;
    p.set_awaiting_context(token, on_stopped);
    handle_->resume();
  }

  /// The result of a root that completed with a value (rethrows its exception).
  [[nodiscard]] decltype(auto) root_result() && { return std::move(handle_->promise()).get(); }

private:
  template<typename, typename>
  friend class stopped_as_optional_awaiter;

  template<bool Move>
  struct awaiter {
    std::coroutine_handle<promise_type> handle;
    frame_context caller_ctx{};

    static constexpr bool await_ready() noexcept { return false; }

    template<typename P>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<P> caller) noexcept
    {
      auto& p = handle.promise();
      p.continuation = caller;
      // await-time context: stop token from the caller, stopped propagates to the caller
      p.set_awaiting_context(detail::stop_token_of(caller), detail::propagate_to(caller));
      if constexpr (!std::is_void_v<P> && requires { caller.promise().context(); })
        caller_ctx = caller.promise().context();
      return handle;
    }

    decltype(auto) await_resume() const
    {
      AllocPolicy::restore_after_child(caller_ctx);
      if (handle.promise().stopped()) throw operation_stopped{};  // reached only by a legacy caller
      if constexpr (Move)
        return std::move(handle.promise()).get();
      else
        return handle.promise().get();
    }
  };

  coro_handle<promise_type> handle_;
  explicit basic_task(promise_type& p) : handle_(p) {}
};

/// The task users would write: one template parameter, frame allocator from the caller's context.
template<typename T = void>
using task = basic_task<T, caller_context_policy>;

// ---------------------------------------------------------------------------------------------------------------
// Handling a stop in the body (emulates a `stopped { ... }` handler around one await).
// ---------------------------------------------------------------------------------------------------------------

template<typename T, typename AllocPolicy>
class [[nodiscard]] stopped_as_optional_awaiter {
  basic_task<T, AllocPolicy> task_;  // owns the child: its frame is destroyed at the end of the full-expression
  frame_context caller_ctx_{};
public:
  explicit stopped_as_optional_awaiter(basic_task<T, AllocPolicy>&& t) noexcept : task_(std::move(t)) {}

  static constexpr bool await_ready() noexcept { return false; }

  template<typename P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> caller) noexcept
  {
    auto& p = task_.handle_->promise();
    p.continuation = caller;
    p.set_awaiting_context(detail::stop_token_of(caller), detail::resume(caller));  // the stop is handled here
    if constexpr (!std::is_void_v<P> && requires { caller.promise().context(); })
      caller_ctx_ = caller.promise().context();
    return *task_.handle_;
  }

  std::optional<nonvoid_t<T>> await_resume()
  {
    AllocPolicy::restore_after_child(caller_ctx_);
    auto& p = task_.handle_->promise();
    if (p.stopped()) return std::nullopt;
    if constexpr (std::is_void_v<T>) {
      p.get();
      return std::monostate{};
    } else
      return std::move(p).get();
  }
};

template<typename T, typename AllocPolicy>
[[nodiscard]] stopped_as_optional_awaiter<T, AllocPolicy> stopped_as_optional(basic_task<T, AllocPolicy>&& t)
{
  return stopped_as_optional_awaiter<T, AllocPolicy>(std::move(t));
}

// ---------------------------------------------------------------------------------------------------------------
// A blocking root for chains that may complete on another thread (a stop requested from another thread).
// ---------------------------------------------------------------------------------------------------------------

namespace detail {

template<typename T>
class [[nodiscard]] stoppable_root {
public:
  struct promise_type :
      private mp_coro::detail::noncopyable,
      mp_coro::detail::task_promise_storage<T>,
      stop_promise_base {
    std::latch* done = nullptr;

    static std::suspend_always initial_suspend() noexcept { return {}; }
    static auto final_suspend() noexcept
    {
      struct final_awaiter : std::suspend_always {
        static void await_suspend(std::coroutine_handle<promise_type> h) noexcept { h.promise().done->count_down(); }
      };
      return final_awaiter{};
    }
    stoppable_root get_return_object() noexcept { return stoppable_root{*this}; }
  };

  [[nodiscard]] std::optional<nonvoid_t<T>> run(inplace_stop_token token) &&
  {
    std::latch done{1};
    auto& p = handle_->promise();
    p.done = &done;
    p.set_awaiting_context(token, stopped_handler{[](void* l) noexcept -> std::coroutine_handle<> {
                                                    static_cast<std::latch*>(l)->count_down();
                                                    return std::noop_coroutine();
                                                  },
                                                  &done});
    handle_->resume();
    done.wait();
    if (p.stopped()) return std::nullopt;
    if constexpr (std::is_void_v<T>) {
      p.get();
      return std::monostate{};
    } else
      return std::move(p).get();
  }

private:
  coro_handle<promise_type> handle_;
  explicit stoppable_root(promise_type& p) : handle_(p) {}
};

template<typename T, typename AllocPolicy>
stoppable_root<T> make_stoppable_root(basic_task<T, AllocPolicy> t)
{
  if constexpr (std::is_void_v<T>)
    co_await std::move(t);
  else
    co_return co_await std::move(t);
}

}  // namespace detail

/// Blocks until `t` completes; an empty optional means it completed as stopped.
template<typename T, typename AllocPolicy>
[[nodiscard]] std::optional<nonvoid_t<T>> sync_await(basic_task<T, AllocPolicy> t, inplace_stop_token token = {})
{
  return detail::make_stoppable_root(std::move(t)).run(token);
}

}  // namespace mp_coro::rejected_variant_a
