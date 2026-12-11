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

// EXPERIMENT: interoperation of `experimental::basic_task` with senders (NVIDIA stdexec, the reference
// implementation of `std::execution`). Requires stdexec; nothing else in the library includes this header.
//
//   - Awaiting a sender in a task: `co_await sndr` goes through `stdexec::as_awaitable`. A value completion
//     resumes the task with the value, an error rethrows, and `set_stopped` calls the task's
//     `unhandled_stopped()`: the task completes as stopped, without an exception. The sender sees the task's
//     stop token through `get_stop_token(get_env(promise))`.
//   - Using a task as a sender: `as_sender(t)` completes with `set_value`, `set_error(std::exception_ptr)` or
//     `set_stopped()`. A stop requested through the receiver's environment is forwarded to the task's
//     `inplace_stop_source`. The frame allocator cannot come from the receiver: the frame exists before
//     `connect` (see docs/coroutine-context.md).

#include <mp-coro/experimental/context_task.h>
#include <stdexec/execution.hpp>
#include <atomic>
#include <coroutine>
#include <exception>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

namespace mp_coro::experimental {

// ---------------------------------------------------------------------------------------------------------------
// Awaiting a sender: the hooks `basic_task`'s promise finds by argument-dependent lookup.
// ---------------------------------------------------------------------------------------------------------------

[[nodiscard]] inline inplace_stop_token env_query(stdexec::get_stop_token_t, const promise_env& env) noexcept
{
  return env.stop_token();
}

template<typename S>
concept explicit_sender = stdexec::sender<S> && requires { typename std::remove_cvref_t<S>::sender_concept; };

template<explicit_sender S, typename Promise>
[[nodiscard]] decltype(auto) await_transform_hook(S&& sndr, Promise& promise)
{
  return stdexec::as_awaitable(std::forward<S>(sndr), promise);
}

// ---------------------------------------------------------------------------------------------------------------
// A task as a sender.
// ---------------------------------------------------------------------------------------------------------------

namespace detail {

template<typename T>
struct set_value_signature {
  using type = stdexec::set_value_t(T);
};
template<>
struct set_value_signature<void> {
  using type = stdexec::set_value_t();
};

/// A coroutine frame that is only a continuation: the task resumes it when it completes, and it calls back into
/// the operation state from its final suspend, where its own frame may be destroyed by that call.
class completion_frame {
public:
  struct promise_type {
    void (*complete)(void*) noexcept = nullptr;
    void* operation = nullptr;

    completion_frame get_return_object() noexcept
    {
      return completion_frame{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    static std::suspend_always initial_suspend() noexcept { return {}; }
    static auto final_suspend() noexcept
    {
      struct final_awaiter : std::suspend_always {
        static void await_suspend(std::coroutine_handle<promise_type> h) noexcept
        {
          const auto& p = h.promise();
          p.complete(p.operation);  // may destroy this frame: nothing touches it afterwards
        }
      };
      return final_awaiter{};
    }
    static void return_void() noexcept {}
    [[noreturn]] static void unhandled_exception() noexcept { std::terminate(); }
  };

  completion_frame(completion_frame&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
  completion_frame& operator=(completion_frame&&) = delete;
  ~completion_frame()
  {
    if (handle_) handle_.destroy();
  }

  [[nodiscard]] std::coroutine_handle<promise_type> handle() const noexcept { return handle_; }

private:
  std::coroutine_handle<promise_type> handle_;
  explicit completion_frame(std::coroutine_handle<promise_type> h) noexcept : handle_(h) {}
};

inline completion_frame make_completion_frame() { co_return; }

}  // namespace detail

template<typename T, typename AllocPolicy, typename Rcvr>
class [[nodiscard]] task_operation {
  struct forward_stop {
    task_operation* self;
    void operator()() const noexcept { self->forward_stop_request(); }
  };
  using receiver_token = stdexec::stop_token_of_t<stdexec::env_of_t<Rcvr>>;

  Rcvr rcvr_;
  basic_task<T, AllocPolicy> task_;
  detail::completion_frame done_;
  inplace_stop_source source_;
  std::atomic<std::thread::id> forwarding_thread_{};
  bool stopped_pending_ = false;
  // declared last, so destroyed first: its destructor waits for a forwarding running on another thread
  std::optional<stdexec::stop_callback_for_t<receiver_token, forward_stop>> on_receiver_stop_;

public:
  using operation_state_concept = stdexec::operation_state_t;

  task_operation(basic_task<T, AllocPolicy>&& t, Rcvr rcvr) :
      rcvr_(std::move(rcvr)), task_(std::move(t)), done_(detail::make_completion_frame())
  {
    auto& p = done_.handle().promise();
    p.complete = &complete_with_result;
    p.operation = this;
  }
  task_operation(task_operation&&) = delete;

  void start() & noexcept
  {
    on_receiver_stop_.emplace(stdexec::get_stop_token(stdexec::get_env(rcvr_)), forward_stop{this});
    // the task may complete, and `*this` be destroyed, before `start_root` returns
    task_.start_root(source_.get_token(), done_.handle(), stopped_handler{&on_stopped, this});
  }

private:
  void forward_stop_request() noexcept
  {
    forwarding_thread_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    source_.request_stop();
    forwarding_thread_.store(std::thread::id{}, std::memory_order_relaxed);
    // a stop completed from inside `request_stop()` is delivered only now: the receiver may destroy `*this`,
    // and `source_` must not be destroyed inside its own `request_stop()`
    if (stopped_pending_) complete_stopped();
  }

  static std::coroutine_handle<> on_stopped(void* op) noexcept
  {
    auto* self = static_cast<task_operation*>(op);
    if (self->forwarding_thread_.load(std::memory_order_relaxed) == std::this_thread::get_id())
      self->stopped_pending_ = true;
    else
      self->complete_stopped();
    return std::noop_coroutine();
  }

  void complete_stopped() noexcept
  {
    on_receiver_stop_.reset();
    stdexec::set_stopped(std::move(rcvr_));
  }

  static void complete_with_result(void* op) noexcept
  {
    auto* self = static_cast<task_operation*>(op);
    self->on_receiver_stop_.reset();
    try {
      if constexpr (std::is_void_v<T>) {
        std::move(self->task_).root_result();
        stdexec::set_value(std::move(self->rcvr_));
      } else
        stdexec::set_value(std::move(self->rcvr_), std::move(self->task_).root_result());
    } catch (...) {
      stdexec::set_error(std::move(self->rcvr_), std::current_exception());
    }
  }
};

template<typename T, typename AllocPolicy>
class [[nodiscard]] task_sender {
  basic_task<T, AllocPolicy> task_;
public:
  using sender_concept = stdexec::sender_t;
  using completion_signatures =
    stdexec::completion_signatures<typename detail::set_value_signature<T>::type,
                                   stdexec::set_error_t(std::exception_ptr), stdexec::set_stopped_t()>;

  explicit task_sender(basic_task<T, AllocPolicy>&& t) noexcept : task_(std::move(t)) {}

  template<stdexec::receiver Rcvr>
  [[nodiscard]] task_operation<T, AllocPolicy, Rcvr> connect(Rcvr rcvr) &&
  {
    return task_operation<T, AllocPolicy, Rcvr>(std::move(task_), std::move(rcvr));
  }
};

/// A task as a sender (completes with the value, `std::exception_ptr`, or stopped).
template<typename T, typename AllocPolicy>
[[nodiscard]] task_sender<T, AllocPolicy> as_sender(basic_task<T, AllocPolicy>&& t) noexcept
{
  return task_sender<T, AllocPolicy>(std::move(t));
}

}  // namespace mp_coro::experimental
