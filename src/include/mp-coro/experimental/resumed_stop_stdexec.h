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

// EXPERIMENT: `resumed::task` (stopped signalled on the awaiter, see resumed_stop.h) and std::execution (stdexec).
//
//   - A sender awaited in a `resumed::task`: its `set_stopped()` sets a flag in the awaiter and resumes the
//     coroutine with an ordinary `resume()`; `await_stopped()` then unwinds it. No `unhandled_stopped()` and no
//     `as_awaitable`: stdexec's own sender-awaitable needs a promise hook that never resumes the coroutine.
//   - A `resumed::task` as a sender: all three completions arrive through the task's `final_suspend`, so the
//     operation has one completion path.

#include <mp-coro/experimental/resumed_stop.h>
#include <mp-coro/experimental/stdexec_interop.h>
#include <stdexec/execution.hpp>
#include <atomic>
#include <coroutine>
#include <exception>
#include <optional>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace mp_coro::experimental::resumed {

namespace detail {

template<typename... Ts>
using decayed_tuple = std::tuple<std::decay_t<Ts>...>;

template<typename V>
struct single_value;
template<>
struct single_value<std::variant<>> {  // a sender that never completes with a value (e.g. `just_stopped()`)
  using type = void;
};
template<>
struct single_value<std::variant<std::tuple<>>> {
  using type = void;
};
template<typename T>
struct single_value<std::variant<std::tuple<T>>> {
  using type = T;
};

/// The environment a `resumed::task` gives to the senders it awaits. The task has no scheduler of its own, so it
/// reports the inline scheduler (`std::execution::task` requires one to be awaited).
struct awaiting_env {
  inplace_stop_token token;
  [[nodiscard]] inplace_stop_token query(stdexec::get_stop_token_t) const noexcept { return token; }
  [[nodiscard]] stdexec::inline_scheduler query(stdexec::get_start_scheduler_t) const noexcept { return {}; }
};

}  // namespace detail

/// Awaits a sender in a `resumed::task`. Every completion resumes the coroutine; stopped is reported by
/// `await_stopped()`.
template<typename S>
class [[nodiscard]] sender_awaiter {
  using value_type = typename detail::single_value<
    stdexec::value_types_of_t<S, detail::awaiting_env, detail::decayed_tuple, std::variant>>::type;

  struct receiver {
    using receiver_concept = stdexec::receiver_t;
    sender_awaiter* self;

    template<typename... Vs>
    void set_value(Vs&&... vs) && noexcept
    {
      try {
        self->result_.template emplace<1>(std::forward<Vs>(vs)...);
      } catch (...) {
        self->result_.template emplace<2>(std::current_exception());
      }
      self->handle_.resume();
    }
    template<typename E>
    void set_error(E&& e) && noexcept
    {
      if constexpr (std::same_as<std::decay_t<E>, std::exception_ptr>)
        self->result_.template emplace<2>(std::forward<E>(e));
      else
        self->result_.template emplace<2>(std::make_exception_ptr(std::forward<E>(e)));
      self->handle_.resume();
    }
    void set_stopped() && noexcept
    {
      self->stopped_ = true;  // the flag lives in the awaiter, in the awaiting frame
      self->handle_.resume();
    }
    [[nodiscard]] detail::awaiting_env get_env() const noexcept { return {self->token_}; }
  };

  std::coroutine_handle<> handle_;
  inplace_stop_token token_{};
  bool stopped_ = false;
  std::variant<std::monostate, nonvoid_t<value_type>, std::exception_ptr> result_;
  stdexec::connect_result_t<S, receiver> op_;

public:
  explicit sender_awaiter(S&& s) : op_(stdexec::connect(std::forward<S>(s), receiver{this})) {}
  sender_awaiter(sender_awaiter&&) = delete;

  static constexpr bool await_ready() noexcept { return false; }
  template<stoppable_promise P>
  void await_suspend(std::coroutine_handle<P> h) noexcept
  {
    handle_ = h;
    token_ = h.promise().get_stop_token();
    stdexec::start(op_);  // may resume the coroutine before returning: nothing touches `*this` afterwards
  }
  [[nodiscard]] bool await_stopped() const noexcept { return stopped_; }
  value_type await_resume()
  {
    if (result_.index() == 2) std::rethrow_exception(std::get<2>(result_));
    if constexpr (!std::is_void_v<value_type>) return std::move(std::get<1>(result_));
  }
};

/// The hook `resumed::task`'s promise finds by argument-dependent lookup.
template<experimental::explicit_sender S, stoppable_promise P>
[[nodiscard]] sender_awaiter<S> await_transform_hook(S&& s, P&)
{
  return sender_awaiter<S>(std::forward<S>(s));
}

// ---------------------------------------------------------------------------------------------------------------
// A `resumed::task` as a sender.
// ---------------------------------------------------------------------------------------------------------------

template<typename T, typename Rcvr>
class [[nodiscard]] task_operation {
  struct forward_stop {
    task_operation* self;
    void operator()() const noexcept { self->forward_stop_request(); }
  };
  using receiver_token = stdexec::stop_token_of_t<stdexec::env_of_t<Rcvr>>;

  Rcvr rcvr_;
  task<T> task_;
  experimental::detail::completion_frame done_;
  inplace_stop_source source_;
  std::atomic<std::thread::id> forwarding_thread_{};
  bool completion_pending_ = false;
  // declared last, so destroyed first: its destructor waits for a forwarding running on another thread
  std::optional<stdexec::stop_callback_for_t<receiver_token, forward_stop>> on_receiver_stop_;

public:
  using operation_state_concept = stdexec::operation_state_t;

  task_operation(task<T>&& t, Rcvr rcvr) :
      rcvr_(std::move(rcvr)), task_(std::move(t)), done_(experimental::detail::make_completion_frame())
  {
    auto& p = done_.handle().promise();
    p.complete = &on_complete;
    p.operation = this;
  }
  task_operation(task_operation&&) = delete;

  void start() & noexcept
  {
    on_receiver_stop_.emplace(stdexec::get_stop_token(stdexec::get_env(rcvr_)), forward_stop{this});
    task_.start_root(source_.get_token(), done_.handle());  // may complete, and destroy `*this`, before returning
  }

private:
  void forward_stop_request() noexcept
  {
    forwarding_thread_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    source_.request_stop();
    forwarding_thread_.store(std::thread::id{}, std::memory_order_relaxed);
    // a completion from inside `request_stop()` is delivered only now: `source_` must not be destroyed inside it
    if (completion_pending_) complete();
  }

  static void on_complete(void* op) noexcept
  {
    auto* self = static_cast<task_operation*>(op);
    if (self->forwarding_thread_.load(std::memory_order_relaxed) == std::this_thread::get_id())
      self->completion_pending_ = true;
    else
      self->complete();
  }

  void complete() noexcept
  {
    on_receiver_stop_.reset();
    if (task_.stopped()) {
      stdexec::set_stopped(std::move(rcvr_));
      return;
    }
    try {
      if constexpr (std::is_void_v<T>) {
        std::move(task_).root_result();
        stdexec::set_value(std::move(rcvr_));
      } else
        stdexec::set_value(std::move(rcvr_), std::move(task_).root_result());
    } catch (...) {
      stdexec::set_error(std::move(rcvr_), std::current_exception());
    }
  }
};

template<typename T>
class [[nodiscard]] task_sender {
  task<T> task_;
public:
  using sender_concept = stdexec::sender_t;
  using completion_signatures =
    stdexec::completion_signatures<typename experimental::detail::set_value_signature<T>::type,
                                   stdexec::set_error_t(std::exception_ptr), stdexec::set_stopped_t()>;

  explicit task_sender(task<T>&& t) noexcept : task_(std::move(t)) {}

  template<stdexec::receiver Rcvr>
  [[nodiscard]] task_operation<T, Rcvr> connect(Rcvr rcvr) &&
  {
    return task_operation<T, Rcvr>(std::move(task_), std::move(rcvr));
  }
};

/// A `resumed::task` as a sender (completes with the value, `std::exception_ptr`, or stopped).
template<typename T>
[[nodiscard]] task_sender<T> as_sender(task<T>&& t) noexcept
{
  return task_sender<T>(std::move(t));
}

}  // namespace mp_coro::experimental::resumed
