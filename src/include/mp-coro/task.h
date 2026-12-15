// The MIT License (MIT)
//
// Copyright (c) 2021 Mateusz Pusz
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

#include <mp-coro/bits/noncopyable.h>
#include <mp-coro/bits/task_promise_storage.h>
#include <mp-coro/bits/type_traits.h>
#include <mp-coro/concepts.h>
#include <mp-coro/coro_handle.h>
#include <mp-coro/frame_context.h>
#include <mp-coro/stop.h>
#include <mp-coro/trace.h>
#include <mp-coro/type_traits.h>
#include <coroutine>
#include <utility>

namespace mp_coro {

namespace detail {

// A task as a sender, declared here and defined in `mp-coro/experimental/stdexec.h`, the only header that depends on
// an implementation of std::execution. Without that header these stay incomplete, and a task is only an awaitable.
template<typename T>
struct task_completions;

template<typename T, typename Rcvr>
class task_operation;

template<typename Sync, typename T>
  requires requires(Sync s) { s.notify_awaitable_completed(); }
class connected_task;

/// Who is told that a task completed when no coroutine awaits it: the operation state of a task connected as a
/// sender. It is called from the task's final suspend point, so a connected task needs no frame of its own.
struct task_completion {
  void (*complete)(task_completion&) noexcept;
};

}  // namespace detail

template<typename T = void>
class [[nodiscard]] task {
public:
  using value_type = T;

  struct promise_type :
      private detail::noncopyable,
      detail::task_promise_storage<T>,
      frame_context_promise,
      detail::stop_promise {
    std::coroutine_handle<> continuation = std::noop_coroutine();
    detail::task_completion* completion = nullptr;  // instead of `continuation`, when the task is connected

    template<typename... Args>
    explicit promise_type(const Args&... args) noexcept : frame_context_promise(args...)
    {
      set_frame_resource(context().resource);  // `get_allocator` of the environment
    }

    using detail::stop_promise::await_transform;
#if !MP_CORO_LANG_COROUTINE_CONTEXT
    using frame_context_promise::await_transform;  // WORKAROUND(no compiler support)
#endif
#if !MP_CORO_LANG_AWAIT_STOPPED
    // WORKAROUND(no compiler support): the body was left by `stop_unwind`: complete as stopped, store nothing
    void unhandled_exception() noexcept
    {
      if (!this->unwound_by_stop()) detail::task_promise_storage<T>::unhandled_exception();
    }
#endif

    static std::suspend_always initial_suspend() noexcept
    {
      TRACE_FUNC();
      return {};
    }

    static awaiter_of<void> auto final_suspend() noexcept
    {
      struct final_awaiter : std::suspend_always {
        std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> this_coro) noexcept
        {
          TRACE_FUNC();
          promise_type& p = this_coro.promise();
          if (p.completion) {
            p.completion->complete(*p.completion);  // may destroy this frame: nothing touches it afterwards
            return std::noop_coroutine();
          }
          return p.continuation;
        }
      };
      TRACE_FUNC();
      return final_awaiter{};
    }

    task get_return_object() noexcept
    {
      TRACE_FUNC();
      return task{*this};
    }
  };

  // A task is also a sender, with `mp-coro/experimental/stdexec.h`: `connect` gives an operation state that holds the
  // task and the receiver and is told of the completion by the final suspend point, with no other frame.
  using sender_concept = detail::sender_tag;

  template<typename Self, typename... Env>
  static consteval auto get_completion_signatures() noexcept
  {
    return typename detail::task_completions<T>::type{};
  }

  template<typename Rcvr>
  [[nodiscard]] detail::task_operation<T, Rcvr> connect(Rcvr rcvr) &&
  {
    return detail::task_operation<T, Rcvr>(std::move(*this), std::move(rcvr));
  }

  /// For a root that drives the awaiter itself, with no awaiting coroutine to read the stop token from. An awaiting
  /// coroutine's environment, if it has one, replaces it.
  void set_stop_token(inplace_stop_token token) const noexcept { handle_->promise().set_stop_token(token); }

  auto operator co_await() const& noexcept
  {
    TRACE_FUNC();
    return awaiter{*handle_, {}};
  }

  auto operator co_await() const&& noexcept
  {
    TRACE_FUNC();

    struct rvalue_awaiter : awaiter {
      [[nodiscard]] decltype(auto) await_resume() const
      {
        TRACE_FUNC();
#if !MP_CORO_LANG_AWAIT_STOPPED
        if (this->handle.promise().stopped()) throw operation_stopped{};  // WORKAROUND(no compiler support)
#endif
        return std::move(this->handle.promise()).get();
      }
    };
    return rvalue_awaiter({*handle_, {}});
  }

private:
  struct awaiter {
    std::coroutine_handle<promise_type> handle;
    detail::awaiting_stop_token token{};  // await-time environment: the awaiting coroutine's stop token

    [[nodiscard]] bool await_ready() const noexcept
    {
      TRACE_FUNC();
      return handle.done();
    }

    template<typename P>
    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<P> h)
    {
      TRACE_FUNC();
      if constexpr (detail::awaiting_stop_token::has_env<P>) {
        token.bind(h.promise());
        handle.promise().set_stop_token(token.get());
      }
      handle.promise().continuation = h;
      return handle;
    }

    /// The task completed as stopped: the awaiting coroutine completes as stopped too.
    [[nodiscard]] bool await_stopped() const noexcept { return handle.promise().stopped(); }

    [[nodiscard]] decltype(auto) await_resume() const
    {
      TRACE_FUNC();
#if !MP_CORO_LANG_AWAIT_STOPPED
      if (handle.promise().stopped()) throw operation_stopped{};  // WORKAROUND(no compiler support)
#endif
      return handle.promise().get();
    }
  };

  template<typename, typename>
  friend class detail::task_operation;

  template<typename Sync, typename U>
    requires requires(Sync s) { s.notify_awaitable_completed(); }
  friend class detail::connected_task;

  coro_handle<promise_type> handle_;
  explicit task(promise_type& promise) : handle_(promise) { TRACE_FUNC(); }
};

namespace detail {

// `A` is `T&` for an lvalue awaitable, which is kept by reference, and `T` for an rvalue one, which
// is moved into the coroutine frame: a reference parameter to a temporary would dangle as soon as
// the full-expression that created the lazy task ends
template<typename A>
task<remove_rvalue_reference_t<await_result_t<A>>> make_task_impl(A awaitable, frame_context)
{
  TRACE_FUNC();
  co_return co_await std::forward<A>(awaitable);
}

}  // namespace detail

#if MP_CORO_LANG_COROUTINE_CONTEXT
template<awaitable A>
task<remove_rvalue_reference_t<await_result_t<A>>> make_task(A&& awaitable,
                                                             frame_context ctx = current_coroutine_context())
#else
// WORKAROUND(no compiler support): no default argument, every caller passes the context
template<awaitable A>
task<remove_rvalue_reference_t<await_result_t<A>>> make_task(A&& awaitable, frame_context ctx)
#endif
{
  TRACE_FUNC();
  return detail::make_task_impl<A>(std::forward<A>(awaitable), ctx);
}

}  // namespace mp_coro
