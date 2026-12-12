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

// EXPERIMENT: `mp_coro::task` and std::execution (stdexec), both directions.
//
//   - A sender awaited in a task: every completion resumes the coroutine with an ordinary `resume()`; `set_stopped()`
//     is recorded in the awaiter and reported by its `await_stopped()`, so the coroutine completes as stopped like
//     from any other stop. This is not `std::execution::as_awaitable`, which needs a promise with
//     `unhandled_stopped()` and never resumes the coroutine. The task's environment answers `get_stop_token`.
//   - stdexec's own `get_stop_token` query, when it is not the standard one: the environment of the library's promises
//     answers it, and the library's awaiters read the stop token of a coroutine whose environment answers only it
//     (`exec::task`'s), so that each library's coroutines and awaiters work with the other's.
//   - A task as a sender (`as_sender`): it completes with the value, `set_error(std::exception_ptr)` or
//     `set_stopped()`; a stop requested by the receiver's environment reaches the task through its stop token.

#include <mp-coro/stop.h>
#include <mp-coro/task.h>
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

namespace mp_coro::experimental {

/// A sender that declares itself one (as opposed to an awaitable that stdexec also treats as a sender).
template<typename S>
concept explicit_sender = stdexec::sender<S> && requires { typename std::remove_cvref_t<S>::sender_concept; };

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
template<typename T, typename U, typename... Us>
struct single_value<std::variant<std::tuple<T, U, Us...>>> {  // several values (e.g. `when_all`): a tuple
  using type = std::tuple<T, U, Us...>;
};

/// The environment a task gives to the senders it awaits. The task has no scheduler of its own, so it reports the
/// inline scheduler (`std::execution::task` requires one to be awaited).
struct awaiting_env {
  inplace_stop_token token;
  [[nodiscard]] inplace_stop_token query(stdexec::get_stop_token_t) const noexcept { return token; }
  [[nodiscard]] stdexec::inline_scheduler query(stdexec::get_start_scheduler_t) const noexcept { return {}; }
};

template<typename T>
struct set_value_signature {
  using type = stdexec::set_value_t(T);
};
template<>
struct set_value_signature<void> {
  using type = stdexec::set_value_t();
};

}  // namespace detail

/// Awaits a sender in a task. Every completion resumes the coroutine; stopped is reported by `await_stopped()`.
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
  mp_coro::detail::awaiting_stop_token parent_;
  inplace_stop_token token_{};
  bool stopped_ = false;
  std::variant<std::monostate, std::conditional_t<std::is_void_v<value_type>, std::monostate, value_type>,
               std::exception_ptr>
    result_;
  stdexec::connect_result_t<S, receiver> op_;

public:
  explicit sender_awaiter(S&& s) : op_(stdexec::connect(std::forward<S>(s), receiver{this})) {}
  sender_awaiter(sender_awaiter&&) = delete;

  static constexpr bool await_ready() noexcept { return false; }
  template<typename P>
  void await_suspend(std::coroutine_handle<P> h)
  {
    handle_ = h;
    parent_.bind(h.promise());
    token_ = parent_.get();
    stdexec::start(op_);  // may resume the coroutine before returning: nothing touches `*this` afterwards
  }
  [[nodiscard]] bool await_stopped() const noexcept { return stopped_; }
  value_type await_resume()
  {
    if (result_.index() == 2) std::rethrow_exception(std::get<2>(result_));
    if constexpr (!std::is_void_v<value_type>) return std::move(std::get<1>(result_));
  }
};

// ---------------------------------------------------------------------------------------------------------------
// A task as a sender.
// ---------------------------------------------------------------------------------------------------------------

namespace detail {

template<typename T>
struct root_result {
  stopped_optional<T> value;  // empty: stopped (unless `error` is set)
  std::exception_ptr error;
};

/// The coroutine that awaits the task on behalf of the receiver. From its final suspend it calls back into the
/// operation state, which may destroy this frame.
class [[nodiscard]] sender_root {
public:
  struct promise_type : mp_coro::detail::stop_promise {
    void (*complete)(void*) noexcept = nullptr;
    void* operation = nullptr;

    sender_root get_return_object() noexcept
    {
      return sender_root{std::coroutine_handle<promise_type>::from_promise(*this)};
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
    [[noreturn]] static void unhandled_exception() noexcept { std::terminate(); }  // the body catches everything
  };

  sender_root(sender_root&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
  sender_root& operator=(sender_root&&) = delete;
  ~sender_root()
  {
    if (handle_) handle_.destroy();
  }
  [[nodiscard]] std::coroutine_handle<promise_type> handle() const noexcept { return handle_; }

private:
  std::coroutine_handle<promise_type> handle_;
  explicit sender_root(std::coroutine_handle<promise_type> h) noexcept : handle_(h) {}
};

template<typename T>
sender_root make_sender_root(task<T> t, root_result<T>& out)
{
  try {
    out.value = co_await stopped_as_optional(std::move(t));
  } catch (...) {
    out.error = std::current_exception();
  }
}

}  // namespace detail

template<typename T, typename Rcvr>
class [[nodiscard]] task_operation {
  struct forward_stop {
    task_operation* self;
    void operator()() const noexcept { self->forward_stop_request(); }
  };
  using receiver_token = stdexec::stop_token_of_t<stdexec::env_of_t<Rcvr>>;

  Rcvr rcvr_;
  detail::root_result<T> result_;
  detail::sender_root root_;
  inplace_stop_source source_;
  std::atomic<std::thread::id> forwarding_thread_{};
  bool completion_pending_ = false;
  // declared last, so destroyed first: its destructor waits for a forwarding running on another thread
  std::optional<stdexec::stop_callback_for_t<receiver_token, forward_stop>> on_receiver_stop_;

public:
  using operation_state_concept = stdexec::operation_state_t;

  task_operation(task<T>&& t, Rcvr rcvr) :
      rcvr_(std::move(rcvr)), root_(detail::make_sender_root(std::move(t), result_))
  {
    auto& p = root_.handle().promise();
    p.complete = &on_complete;
    p.operation = this;
  }
  task_operation(task_operation&&) = delete;

  void start() & noexcept
  {
    on_receiver_stop_.emplace(stdexec::get_stop_token(stdexec::get_env(rcvr_)), forward_stop{this});
    root_.handle().promise().set_stop_token(source_.get_token());
    root_.handle().resume();  // may complete, and destroy `*this`, before returning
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
    if (result_.error)
      stdexec::set_error(std::move(rcvr_), std::move(result_.error));
    else if (!result_.value)
      stdexec::set_stopped(std::move(rcvr_));
    else if constexpr (std::is_void_v<T>)
      stdexec::set_value(std::move(rcvr_));
    else
      stdexec::set_value(std::move(rcvr_), static_cast<T>(std::move(*result_.value)));
  }
};

template<typename T>
class [[nodiscard]] task_sender {
  task<T> task_;
public:
  using sender_concept = stdexec::sender_t;
  using completion_signatures =
    stdexec::completion_signatures<typename detail::set_value_signature<T>::type,
                                   stdexec::set_error_t(std::exception_ptr), stdexec::set_stopped_t()>;

  explicit task_sender(task<T>&& t) noexcept : task_(std::move(t)) {}

  template<stdexec::receiver Rcvr>
  [[nodiscard]] task_operation<T, Rcvr> connect(Rcvr rcvr) &&
  {
    return task_operation<T, Rcvr>(std::move(task_), std::move(rcvr));
  }
};

/// A task as a sender (completes with the value, `std::exception_ptr`, or stopped).
template<typename T>
[[nodiscard]] task_sender<T> as_sender(task<T>&& t) noexcept
{
  return task_sender<T>(std::move(t));
}

}  // namespace mp_coro::experimental

namespace mp_coro::detail {

/// stdexec's query for the stop token, when it is not the one of `mp-coro/env.h`: the environment of the library's
/// promises answers it.
template<typename Query>
  requires(std::same_as<Query, stdexec::get_stop_token_t> && !std::same_as<Query, get_stop_token_t>)
inline constexpr bool is_stop_token_query<Query> = true;

/// The stop token of an environment that answers only stdexec's query (`exec::task`'s).
template<typename Env>
  requires(!requires(const Env& env) { env.query(get_stop_token); } &&
           requires(const Env& env) { env.query(stdexec::get_stop_token); })
struct env_stop_token<Env> {
  [[nodiscard]] static constexpr auto get(const Env& env) noexcept { return stdexec::get_stop_token(env); }
};

/// Found by argument-dependent lookup from `stop_promise::await_transform`: a sender awaited in any of the library's
/// coroutine types.
template<experimental::explicit_sender S, typename P>
[[nodiscard]] experimental::sender_awaiter<S> await_transform_hook(S&& s, P&)
{
  return experimental::sender_awaiter<S>(std::forward<S>(s));
}

}  // namespace mp_coro::detail
