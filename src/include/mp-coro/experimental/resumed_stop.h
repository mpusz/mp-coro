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

// EXPERIMENT: "stopped" signalled on the awaiter, not on the frame (no ABI change).
//
// The design emulated here (an alternative to the `unhandled_stopped()` model in stop.h):
//
//   1. An awaiter may declare `bool await_stopped()`. A leaf that observes a cancellation resumes the coroutine
//      with an ordinary `resume()` and keeps a "stopped" flag in the awaiter object (which lives in the frame).
//   2. After the coroutine is resumed at that `co_await` (and before `await_resume()`), the compiler-generated
//      code asks `awaiter.await_stopped()`. If it returns true, the code leaves every scope as `co_return` does
//      (running the destructors), calls the promise's stopped hook, and continues to `final_suspend`. Awaiting
//      such an awaiter in a coroutine whose promise has no stopped hook is ill-formed. `stopped { }` handlers would be
//      entered on the way out.
//   3. The awaiting coroutine learns it the same way, from its task awaiter's `await_stopped()`: the stop
//      travels up the chain without exceptions, and every level is resumed and unwinds itself.
//
// What this library emulation can and cannot do:
//
//   - `await_stopped()` on awaiters, the check after every resumption: emulated by `await_transform`, which
//     wraps every awaiter that declares it. Only inside `resumed::task` (and other promises that do the same).
//   - Leaving the body "as `co_return` does": NOT possible in a library. The only way out of a running body is
//     an exception, so the wrapper throws `stop_unwind` and the promise's `unhandled_exception()` recognizes it.
//     Consequences the language version would not have: a `catch (...)` in the body catches the stop (and can
//     swallow it); a stop through a `noexcept` function terminates; the cost is an exception per level.
//     Destructor order and timing are the language version's: each level runs its destructors when it is
//     resumed, on the thread that resumed it, innermost first, and then reaches `final_suspend`.
//   - `stopped { }` handlers: only around one await, as `co_await resumed::stopped_as_optional(child)`.
//   - The leaf resumes with an ordinary `resume()`: emulated exactly (see `until_stopped`, `sender_awaiter`).
//   - No new member of `std::coroutine_handle<>`, no change to the frame layout: none is needed, by design.

#include <mp-coro/bits/get_awaiter.h>
#include <mp-coro/bits/noncopyable.h>
#include <mp-coro/bits/task_promise_storage.h>
#include <mp-coro/coro_handle.h>
#include <mp-coro/experimental/inplace_stop_token.h>
#include <mp-coro/experimental/stop.h>
#include <atomic>
#include <concepts>
#include <coroutine>
#include <latch>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace mp_coro::experimental::resumed {

template<typename T>
using nonvoid_t = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

/// An awaiter that can report "stopped" after it resumed the coroutine.
template<typename A>
concept stop_reporting_awaiter = requires(A& a) {
  { a.await_stopped() } -> std::convertible_to<bool>;
};

/// The emulation's stand-in for "leave the body as `co_return` does". Not derived from `std::exception`, so only
/// a `catch (...)` intercepts it; the language version could not be intercepted at all.
struct stop_unwind {};

/// A promise with an await-time stop token, for leaves that register a stop callback.
template<typename P>
concept stoppable_promise = requires(P& p) {
  { p.get_stop_token() } -> std::same_as<inplace_stop_token>;
};

/// `co_await stop_if_requested;` completes the coroutine as stopped if a stop was requested (a cancellation point).
using experimental::stop_if_requested;
using experimental::stop_if_requested_t;

template<typename T>
class stopped_as_optional_awaiter;

template<typename T = void>
class [[nodiscard]] task {
public:
  using value_type = T;

  struct promise_type : private mp_coro::detail::noncopyable, mp_coro::detail::task_promise_storage<T> {
    std::coroutine_handle<> continuation = std::noop_coroutine();
    inplace_stop_token token{};
    bool stopped = false;  // the promise's stopped hook: set when the body is left because of a stop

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
    task get_return_object() noexcept { return task{*this}; }

    void unhandled_exception() noexcept
    {
      if (stopped) return;  // the body was left by `stop_unwind`: complete as stopped, store nothing
      mp_coro::detail::task_promise_storage<T>::unhandled_exception();
    }

    [[nodiscard]] inplace_stop_token get_stop_token() const noexcept { return token; }

    /// The check the compiler would generate after every resumption. Awaiters without `await_stopped()` pass.
    template<typename Aw>
    struct checked {
      Aw aw;
      promise_type* p;
      bool await_ready() { return aw.await_ready(); }
      template<typename H>
      decltype(auto) await_suspend(H h)
      {
        return aw.await_suspend(h);
      }
      decltype(auto) await_resume()
      {
        if (aw.await_stopped()) {
          p->stopped = true;
          throw stop_unwind{};  // what the library must do instead of leaving the body like `co_return`
        }
        return aw.await_resume();
      }
    };

    template<typename A>
    decltype(auto) await_transform(A&& a)
    {
      if constexpr (requires { await_transform_hook(std::forward<A>(a), *this); }) {
        // another library's awaitables (e.g. senders): the hook builds an awaiter that reports stops
        using Aw = decltype(await_transform_hook(std::forward<A>(a), *this));
        return checked<Aw>{await_transform_hook(std::forward<A>(a), *this), this};
      } else {
        // `Aw` is a reference when the awaitable is its own awaiter: it lives until the end of the full-expression
        using Aw = decltype(mp_coro::detail::get_awaiter(std::forward<A>(a)));
        if constexpr (stop_reporting_awaiter<std::remove_cvref_t<Aw>>)
          return checked<Aw>{mp_coro::detail::get_awaiter(std::forward<A>(a)), this};
        else
          return std::forward<A>(a);
      }
    }

    auto await_transform(stop_if_requested_t) noexcept
    {
      struct cp {
        bool stop;
        static constexpr bool await_ready() noexcept { return true; }
        static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
        [[nodiscard]] constexpr bool await_stopped() const noexcept { return stop; }
        static constexpr void await_resume() noexcept {}
      };
      return checked<cp>{cp{token.stop_requested()}, this};
    }

    auto await_transform(get_stop_token_t) noexcept
    {
      struct ready {
        inplace_stop_token t;
        static constexpr bool await_ready() noexcept { return true; }
        static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
        [[nodiscard]] constexpr inplace_stop_token await_resume() const noexcept { return t; }
      };
      return ready{token};
    }
  };

  task(task&&) noexcept = default;
  task& operator=(task&&) noexcept = default;

  auto operator co_await() && noexcept { return awaiter<true>{*handle_}; }
  auto operator co_await() & noexcept { return awaiter<false>{*handle_}; }

  /// Runs the task on this thread as the root of a chain that completes synchronously; empty when stopped.
  [[nodiscard]] std::optional<nonvoid_t<T>> run_inline(inplace_stop_token token = {}) &&
  {
    auto& p = handle_->promise();
    p.token = token;
    handle_->resume();
    return result_of(p);
  }

  /// Starts the task as the root of a chain: `continuation` is resumed when it completes, in any of the three ways.
  void start_root(inplace_stop_token token, std::coroutine_handle<> continuation) & noexcept
  {
    auto& p = handle_->promise();
    p.token = token;
    p.continuation = continuation;
    handle_->resume();
  }
  [[nodiscard]] bool stopped() const noexcept { return handle_->promise().stopped; }
  [[nodiscard]] decltype(auto) root_result() && { return std::move(handle_->promise()).get(); }

private:
  template<typename>
  friend class stopped_as_optional_awaiter;

  static std::optional<nonvoid_t<T>> result_of(promise_type& p)
  {
    if (p.stopped) return std::nullopt;
    if constexpr (std::is_void_v<T>) {
      p.get();
      return std::monostate{};
    } else
      return std::move(p).get();
  }

  template<typename P>
  static inplace_stop_token token_of(std::coroutine_handle<P> caller) noexcept
  {
    if constexpr (!std::is_void_v<P> && stoppable_promise<P>)
      return caller.promise().get_stop_token();
    else
      return {};
  }

  template<bool Move>
  struct awaiter {
    std::coroutine_handle<promise_type> handle;

    static constexpr bool await_ready() noexcept { return false; }
    template<typename P>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<P> caller) noexcept
    {
      auto& p = handle.promise();
      p.continuation = caller;
      p.token = token_of(caller);
      return handle;
    }
    /// The child completed as stopped: the awaiting coroutine unwinds too.
    [[nodiscard]] bool await_stopped() const noexcept { return handle.promise().stopped; }
    decltype(auto) await_resume() const
    {
      // reached when stopped only by a caller that does not ask `await_stopped()` (a promise with no stopped
      // hook); the language rule makes that `co_await` ill-formed, a library cannot reject it, so it throws
      if (handle.promise().stopped) throw operation_stopped{};
      if constexpr (Move)
        return std::move(handle.promise()).get();
      else
        return handle.promise().get();
    }
  };

  coro_handle<promise_type> handle_;
  explicit task(promise_type& p) : handle_(p) {}
};

/// Handles a stop around one await (emulates a `stopped { }` handler): an empty optional when the child stopped.
template<typename T>
class [[nodiscard]] stopped_as_optional_awaiter {
  task<T> task_;
public:
  explicit stopped_as_optional_awaiter(task<T>&& t) noexcept : task_(std::move(t)) {}
  static constexpr bool await_ready() noexcept { return false; }
  template<typename P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> caller) noexcept
  {
    auto& p = task_.handle_->promise();
    p.continuation = caller;
    p.token = task<T>::token_of(caller);
    return *task_.handle_;
  }
  // no `await_stopped()`: the stop is handled here
  std::optional<nonvoid_t<T>> await_resume() { return task<T>::result_of(task_.handle_->promise()); }
};

template<typename T>
[[nodiscard]] stopped_as_optional_awaiter<T> stopped_as_optional(task<T>&& t)
{
  return stopped_as_optional_awaiter<T>(std::move(t));
}

/// A leaf that suspends until a stop is requested, possibly from another thread. It resumes the coroutine with an
/// ordinary `resume()` and reports the stop through `await_stopped()`. Stands in for any pending I/O operation.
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

// ---------------------------------------------------------------------------------------------------------------
// A blocking root for chains that may complete on another thread.
// ---------------------------------------------------------------------------------------------------------------

namespace detail {

template<typename T>
class [[nodiscard]] blocking_root {
public:
  struct promise_type :
      private mp_coro::detail::noncopyable,
      mp_coro::detail::task_promise_storage<std::optional<nonvoid_t<T>>> {
    std::latch* done = nullptr;
    inplace_stop_token token{};
    static std::suspend_always initial_suspend() noexcept { return {}; }
    static auto final_suspend() noexcept
    {
      struct final_awaiter : std::suspend_always {
        static void await_suspend(std::coroutine_handle<promise_type> h) noexcept { h.promise().done->count_down(); }
      };
      return final_awaiter{};
    }
    blocking_root get_return_object() noexcept { return blocking_root{*this}; }
    [[nodiscard]] inplace_stop_token get_stop_token() const noexcept { return token; }
  };

  [[nodiscard]] std::optional<nonvoid_t<T>> run(inplace_stop_token token) &&
  {
    std::latch done{1};
    auto& p = handle_->promise();
    p.done = &done;
    p.token = token;
    handle_->resume();
    done.wait();
    return std::move(p).get();
  }

private:
  coro_handle<promise_type> handle_;
  explicit blocking_root(promise_type& p) : handle_(p) {}
};

template<typename T>
blocking_root<T> make_blocking_root(task<T> t)
{
  co_return co_await stopped_as_optional(std::move(t));
}

}  // namespace detail

/// Blocks until `t` completes; an empty optional means it completed as stopped.
template<typename T>
[[nodiscard]] std::optional<nonvoid_t<T>> sync_await(task<T> t, inplace_stop_token token = {})
{
  return detail::make_blocking_root(std::move(t)).run(token);
}

}  // namespace mp_coro::experimental::resumed
