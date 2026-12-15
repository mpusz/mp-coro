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
//     from any other stop. This is the branch the proposal adds to `std::execution::as_awaitable` for a promise with
//     `return_stopped()` (stdexec's, unchanged, calls `unhandled_stopped()` and never resumes the coroutine). A
//     sender that cannot complete as stopped gets a `static constexpr` `await_stopped()` returning `false`. The
//     task's environment answers `get_stop_token`.
//   - stdexec's own `get_stop_token` query, when it is not the standard one: the environment of the library's promises
//     answers it, and the library's awaiters read the stop token of a coroutine whose environment answers only it
//     (`exec::task`'s), so that each library's coroutines and awaiters work with the other's.
//   - A task as a sender (`as_sender`): it completes with the value, `set_error(std::exception_ptr)` or
//     `set_stopped()`; a stop requested by the receiver's environment reaches the task through its stop token.
//   - The receiver's allocator. A frame exists before anything awaits it, so a task created first cannot take its
//     allocator from a receiver. `as_sender(factory)` creates the task in `connect`, from the receiver's allocator:
//     `factory(frame_context{...})`. Inside, the environment answers `get_allocator` with the same allocator, so the
//     senders and tasks created there allocate from it too.

#include <mp-coro/bits/type_traits.h>
#include <mp-coro/frame_context.h>
#include <mp-coro/stop.h>
#include <mp-coro/task.h>
#include <mp-coro/when_all.h>
#include <stdexec/execution.hpp>
#include <atomic>
#include <cassert>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <memory_resource>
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

/// The environment a task gives to the senders it awaits: its own (the stop token and the allocator its frame came
/// from). The task has no scheduler of its own, so it reports the inline scheduler (`std::execution::task` requires
/// one to be awaited).
template<typename... Ts>
class native_when_all;

template<typename T>
inline constexpr bool is_value_task = false;
template<typename T>
  requires(!std::is_void_v<T>)
inline constexpr bool is_value_task<task<T>> = true;

// `stdexec::when_all` of at least two tasks with values: what `task_domain` gives to the library's own group
template<typename Sndr>
concept when_all_of_tasks = stdexec::__sender_for<Sndr, stdexec::when_all_t> && requires(Sndr&& sndr) {
  requires decltype(stdexec::__apply(
    []<typename Tag, typename Data, typename... Children>(Tag, Data&&, Children&&...) {
      return std::bool_constant<(sizeof...(Children) >= 2) && (... && is_value_task<std::remove_cvref_t<Children>>)>{};
    },
    std::forward<Sndr>(sndr)))::value;
};

/// EXPERIMENT: the domain of the senders a task awaits. Through [exec.connect] and [exec.as.awaitable] p7.2, which
/// transform a sender with the domain of the environment it starts in, `co_await stdexec::when_all(a, b)` of tasks
/// awaits the library's `when_all(a, b)`: the operations are started as coroutines, with no receiver between them and
/// the group. Every other sender is left alone (`default_domain`).
struct task_domain {
  template<when_all_of_tasks Sndr, typename Env>
  [[nodiscard]] auto transform_sender(stdexec::start_t, Sndr&& sndr, const Env&) const
  {
    return stdexec::__apply(
      []<typename Tag, typename Data, typename... Children>(Tag, Data&&, Children&&... children) {
        return native_when_all<typename std::remove_cvref_t<Children>::value_type...>(
          std::forward<Children>(children)...);
      },
      std::forward<Sndr>(sndr));
  }
};

struct awaiting_env : mp_coro::detail::promise_env {
  using promise_env::query;
  [[nodiscard]] stdexec::inline_scheduler query(stdexec::get_start_scheduler_t) const noexcept { return {}; }
  [[nodiscard]] static task_domain query(stdexec::get_domain_t) noexcept { return {}; }
};

/// A memory resource that allocates through an allocator that is not a `std::pmr::polymorphic_allocator`. Frames need
/// no stronger alignment than `std::max_align_t`. For allocators whose pointer is a raw pointer.
///
/// It lives as long as anything it allocated: its creator holds one reference and every allocation one more, and the
/// last to let go destroys it and frees it through the allocator it was created with. So a frame created from it may
/// outlive its creator (a task that is spawned, or returned from the task that created it).
template<typename Alloc>
class counted_allocator_resource final : public std::pmr::memory_resource {
  using unit = std::max_align_t;
  using unit_allocator = typename std::allocator_traits<Alloc>::template rebind_alloc<unit>;
  using self_allocator = typename std::allocator_traits<Alloc>::template rebind_alloc<counted_allocator_resource>;
  unit_allocator alloc_;
  std::atomic<std::size_t> references_{1};  // the creator's

  explicit counted_allocator_resource(const Alloc& alloc) : alloc_(alloc) {}
  ~counted_allocator_resource() override = default;

  static std::size_t units(std::size_t bytes) noexcept { return (bytes + sizeof(unit) - 1) / sizeof(unit); }
  void* do_allocate(std::size_t bytes, [[maybe_unused]] std::size_t alignment) override
  {
    assert(alignment <= alignof(unit));
    void* const p = std::allocator_traits<unit_allocator>::allocate(alloc_, units(bytes));
    references_.fetch_add(1, std::memory_order_relaxed);
    return p;
  }
  void do_deallocate(void* p, std::size_t bytes, std::size_t) override
  {
    std::allocator_traits<unit_allocator>::deallocate(alloc_, static_cast<unit*>(p), units(bytes));
    release();
  }
  [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
  {
    return this == &other;
  }

public:
  /// A new resource, allocated through `alloc` and holding the caller's reference.
  [[nodiscard]] static counted_allocator_resource* create(const Alloc& alloc)
  {
    self_allocator a(alloc);
    counted_allocator_resource* const p = std::allocator_traits<self_allocator>::allocate(a, 1);
    try {
      return ::new (static_cast<void*>(p)) counted_allocator_resource(alloc);
    } catch (...) {
      std::allocator_traits<self_allocator>::deallocate(a, p, 1);
      throw;
    }
  }
  counted_allocator_resource(const counted_allocator_resource&) = delete;
  counted_allocator_resource& operator=(const counted_allocator_resource&) = delete;

  /// Gives up one reference: the creator's, or one allocation's.
  void release() noexcept
  {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    self_allocator a(alloc_);
    this->~counted_allocator_resource();
    std::allocator_traits<self_allocator>::deallocate(a, this, 1);
  }
};

template<typename Env>
struct env_allocator {
  using type = void;  // the environment has no allocator
};
template<typename Env>
  requires requires(const Env& env) { stdexec::get_allocator(env); }
struct env_allocator<Env> {
  using type = std::remove_cvref_t<decltype(stdexec::get_allocator(std::declval<const Env&>()))>;
};

/// The memory resource of the frames an operation creates in `connect`, from the receiver's allocator: for any
/// allocator, a resource that allocates through it.
template<typename Alloc>
class frame_resource {
  counted_allocator_resource<Alloc>* resource_;
public:
  template<typename Env>
  explicit frame_resource(const Env& env) :
      resource_(counted_allocator_resource<Alloc>::create(stdexec::get_allocator(env)))
  {
  }
  frame_resource(frame_resource&&) = delete;
  ~frame_resource() { resource_->release(); }  // the frames it allocated may still hold it
  [[nodiscard]] std::pmr::memory_resource* get() const noexcept { return resource_; }
};
// no allocator: `operator new`
template<>
class frame_resource<void> {
public:
  template<typename Env>
  explicit frame_resource(const Env&) noexcept
  {
  }
  [[nodiscard]] static std::pmr::memory_resource* get() noexcept { return nullptr; }
};
// `std::allocator`: `operator new`
template<typename T>
class frame_resource<std::allocator<T>> : public frame_resource<void> {
  using frame_resource<void>::frame_resource;
};
// a `std::pmr::polymorphic_allocator`: its resource
template<typename T>
class frame_resource<std::pmr::polymorphic_allocator<T>> {
  std::pmr::memory_resource* resource_;
public:
  template<typename Env>
  explicit frame_resource(const Env& env) noexcept : resource_(stdexec::get_allocator(env).resource())
  {
  }
  [[nodiscard]] std::pmr::memory_resource* get() const noexcept { return resource_; }
};

template<typename T>
struct set_value_signature {
  using type = stdexec::set_value_t(T);
};
template<>
struct set_value_signature<void> {
  using type = stdexec::set_value_t();
};


/// Whether the awaiter of a sender reports a stop: only if the sender may complete with `set_stopped()`.
template<bool MayStop>
struct stopped_flag {
  bool stopped_ = false;
  void set_stopped() noexcept { stopped_ = true; }
  [[nodiscard]] bool await_stopped() const noexcept { return stopped_; }
};

template<>
struct stopped_flag<false> {
  static constexpr void set_stopped() noexcept {}
  static constexpr bool await_stopped() noexcept { return false; }  // no check is generated
};

}  // namespace detail

/// Awaits a sender in a task. Every completion resumes the coroutine; stopped is reported by `await_stopped()`.
template<typename S>
class [[nodiscard]] sender_awaiter : public detail::stopped_flag<stdexec::sends_stopped<S, detail::awaiting_env>> {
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
      self->set_stopped();  // the flag lives in the awaiter, in the awaiting frame
      self->handle_.resume();
    }
    [[nodiscard]] detail::awaiting_env get_env() const noexcept { return self->env_; }
  };

  std::coroutine_handle<> handle_;
  detail::awaiting_env env_;  // the awaiting coroutine's, read before `connect`: a sender may query it there
  std::variant<std::monostate, std::conditional_t<std::is_void_v<value_type>, std::monostate, value_type>,
               std::exception_ptr>
    result_;
  stdexec::connect_result_t<S, receiver> op_;

public:
  sender_awaiter(S&& s, const mp_coro::detail::promise_env& env) :
      env_{env}, op_(stdexec::connect(std::forward<S>(s), receiver{this}))
  {
  }
  sender_awaiter(sender_awaiter&&) = delete;

  static constexpr bool await_ready() noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) noexcept
  {
    handle_ = h;
    stdexec::start(op_);  // may resume the coroutine before returning: nothing touches `*this` afterwards
  }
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
  struct promise_type : mp_coro::detail::stop_promise, mp_coro::frame_context_promise {
    void (*complete)(void*) noexcept = nullptr;
    void* operation = nullptr;

    template<typename... Args>
    explicit promise_type(const Args&... args) noexcept : frame_context_promise(args...)
    {
      set_frame_resource(context().resource);
    }
    using stop_promise::await_transform;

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
sender_root make_sender_root(task<T> t, root_result<T>& out, frame_context)
{
  try {
    out.value = co_await stopped_as_optional(std::move(t));
  } catch (...) {
    out.error = std::current_exception();
  }
}

}  // namespace detail

/// EXPERIMENT, kept only for comparison (`bench/group_bench.cpp`): the bridge before a task was a sender itself. The
/// operation state starts a coroutine of its own (`sender_root`) that awaits the task, one more frame per operation.
template<typename T, typename Rcvr>
class [[nodiscard]] framed_task_operation {
  struct forward_stop {
    framed_task_operation* self;
    void operator()() const noexcept { self->forward_stop_request(); }
  };
  using receiver_token = stdexec::stop_token_of_t<stdexec::env_of_t<Rcvr>>;

  Rcvr rcvr_;
  detail::frame_resource<typename detail::env_allocator<stdexec::env_of_t<Rcvr>>::type> frame_resource_;
  detail::root_result<T> result_;
  detail::sender_root root_;
  inplace_stop_source source_;
  std::atomic<std::thread::id> forwarding_thread_{};
  bool completion_pending_ = false;
  // declared last, so destroyed first: its destructor waits for a forwarding running on another thread
  std::optional<stdexec::stop_callback_for_t<receiver_token, forward_stop>> on_receiver_stop_;

public:
  using operation_state_concept = stdexec::operation_state_t;

  framed_task_operation(task<T>&& t, Rcvr rcvr) :
      rcvr_(std::move(rcvr)),
      frame_resource_(stdexec::get_env(rcvr_)),
      root_(detail::make_sender_root(std::move(t), result_, frame_context{frame_resource_.get()}))
  {
    auto& p = root_.handle().promise();
    p.complete = &on_complete;
    p.operation = this;
  }
  framed_task_operation(framed_task_operation&&) = delete;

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
    auto* self = static_cast<framed_task_operation*>(op);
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
class [[nodiscard]] framed_task_sender {
  task<T> task_;
public:
  using sender_concept = stdexec::sender_t;
  using completion_signatures = typename mp_coro::detail::task_completions<T>::type;

  explicit framed_task_sender(task<T>&& t) noexcept : task_(std::move(t)) {}

  template<stdexec::receiver Rcvr>
  [[nodiscard]] framed_task_operation<T, Rcvr> connect(Rcvr rcvr) &&
  {
    return framed_task_operation<T, Rcvr>(std::move(task_), std::move(rcvr));
  }
};

/// EXPERIMENT, kept only for comparison: a task as a sender through the bridge with one more frame.
template<typename T>
[[nodiscard]] framed_task_sender<T> as_framed_sender(task<T>&& t) noexcept
{
  return framed_task_sender<T>(std::move(t));
}

/// A task is a sender: this only names the conversion where it helps to read the code.
template<typename T>
[[nodiscard]] task<T> as_sender(task<T>&& t) noexcept
{
  return std::move(t);
}

/// The operation state of the task `factory(frame_context{...})` creates in `connect`, from the receiver's allocator.
template<typename F, typename Rcvr>
class [[nodiscard]] factory_task_operation {
  using value_type = typename std::invoke_result_t<F&, frame_context>::value_type;
  detail::frame_resource<typename detail::env_allocator<stdexec::env_of_t<Rcvr>>::type> frame_resource_;
  mp_coro::detail::task_operation<value_type, Rcvr> op_;  // after the resource, which may outlive it

public:
  using operation_state_concept = stdexec::operation_state_t;

  factory_task_operation(F& factory, Rcvr rcvr) :
      frame_resource_(stdexec::get_env(rcvr)),
      op_(std::invoke(factory, frame_context{frame_resource_.get()}), std::move(rcvr))
  {
  }
  factory_task_operation(factory_task_operation&&) = delete;

  void start() & noexcept { op_.start(); }
};

/// A task created in `connect`, from the receiver's allocator, as a sender.
template<typename F>
class [[nodiscard]] task_factory_sender {
  using value_type = typename std::invoke_result_t<F&, frame_context>::value_type;
  F factory_;
public:
  using sender_concept = stdexec::sender_t;
  using completion_signatures = typename mp_coro::detail::task_completions<value_type>::type;

  explicit task_factory_sender(F factory) : factory_(std::move(factory)) {}

  template<stdexec::receiver Rcvr>
  [[nodiscard]] factory_task_operation<F, Rcvr> connect(Rcvr rcvr) &&
  {
    return factory_task_operation<F, Rcvr>(factory_, std::move(rcvr));
  }
};

/// The task `factory(frame_context{...})` creates in `connect`, from the receiver's allocator (`get_allocator` of its
/// environment; `operator new` if it has none), as a sender.
template<typename F>
  requires std::invocable<F&, frame_context> && specialization_of<std::invoke_result_t<F&, frame_context>, task>
[[nodiscard]] task_factory_sender<std::decay_t<F>> as_sender(F&& factory)
{
  return task_factory_sender<std::decay_t<F>>(std::forward<F>(factory));
}

namespace detail {

/// The receiver of the group's own task when the rewritten group is connected rather than awaited: it gives the
/// tuple of values to the original receiver as separate values, as `stdexec::when_all` does.
template<typename Rcvr>
struct spreading_receiver {
  using receiver_concept = stdexec::receiver_t;
  Rcvr rcvr;

  template<typename Tuple>
  void set_value(Tuple&& values) && noexcept
  {
    std::apply([&](auto&&... vs) { stdexec::set_value(std::move(rcvr), std::forward<decltype(vs)>(vs)...); },
               std::forward<Tuple>(values));
  }
  void set_error(std::exception_ptr e) && noexcept { stdexec::set_error(std::move(rcvr), std::move(e)); }
  void set_stopped() && noexcept { stdexec::set_stopped(std::move(rcvr)); }
  [[nodiscard]] decltype(auto) get_env() const noexcept { return stdexec::get_env(rcvr); }
};

template<typename... Ts>
task<std::tuple<Ts...>> awaits_the_group(std::tuple<task<Ts>...> tasks, frame_context)
{
  co_return co_await std::apply([](auto&&... t) { return mp_coro::when_all(std::move(t)...); }, std::move(tasks));
}

/// `stdexec::when_all(a, b...)` of tasks, as `task_domain` gives it. Awaited in a coroutine, its `as_awaitable`
/// gives the library's `when_all(a, b...)`. Connected to a receiver (a group inside a pipeline that runs in a task),
/// it starts a task that awaits that group: one frame for the whole group.
template<typename... Ts>
class [[nodiscard]] native_when_all {
  std::tuple<task<Ts>...> tasks_;
public:
  using sender_concept = stdexec::sender_t;
  using completion_signatures =
    stdexec::completion_signatures<stdexec::set_value_t(Ts...), stdexec::set_error_t(std::exception_ptr),
                                   stdexec::set_stopped_t()>;

  using as_awaitable_reports_stops = void;  // the library's group reports a stop through `await_stopped()`

  explicit native_when_all(task<Ts>&&... tasks) noexcept : tasks_(std::move(tasks)...) {}

  template<typename Promise>
  [[nodiscard]] auto as_awaitable(Promise&) &&
  {
    return std::apply([](auto&&... t) { return mp_coro::when_all(std::move(t)...); }, std::move(tasks_));
  }

  template<stdexec::receiver Rcvr>
  [[nodiscard]] auto connect(Rcvr rcvr) &&
  {
    // EXPERIMENT: the group's frame comes from `operator new`, not from the receiver's allocator
    return stdexec::connect(awaits_the_group(std::move(tasks_), frame_context{}),
                            spreading_receiver<Rcvr>{std::move(rcvr)});
  }
};

}  // namespace detail

}  // namespace mp_coro::experimental

namespace mp_coro::detail {

// A task as a sender (declared in `mp-coro/task.h`).
template<typename T>
struct task_completions {
  using type = stdexec::completion_signatures<typename experimental::detail::set_value_signature<T>::type,
                                              stdexec::set_error_t(std::exception_ptr), stdexec::set_stopped_t()>;
};

/// The operation state of a connected task: the task and the receiver, and nothing else unless the receiver's stop
/// token has another type than the task's. The task's final suspend point calls `on_complete`, which completes the
/// receiver with what the promise holds: a value, `std::exception_ptr`, or stopped.
template<typename T, typename Rcvr>
class [[nodiscard]] task_operation : task_completion {
  using receiver_token = stdexec::stop_token_of_t<stdexec::env_of_t<Rcvr>>;
  // the receiver's token is the task's own type: the task reads it directly
  static constexpr bool shares_token = std::same_as<receiver_token, inplace_stop_token>;
  // another stoppable token: forwarded through a source of the task's type
  static constexpr bool forwards_token = !shares_token && !stdexec::unstoppable_token<receiver_token>;

  struct forward_stop {
    task_operation* self;
    void operator()() const noexcept { self->forward_stop_request(); }
  };
  struct forwarding {
    inplace_stop_source source;
    std::atomic<std::thread::id> forwarding_thread{};
    bool completion_pending = false;
    // declared last, so destroyed first: its destructor waits for a forwarding running on another thread
    std::optional<stdexec::stop_callback_for_t<receiver_token, forward_stop>> on_receiver_stop;
  };
  struct no_forwarding {};

  Rcvr rcvr_;
  task<T> task_;
  [[no_unique_address]] std::conditional_t<forwards_token, forwarding, no_forwarding> forwarding_;

  [[nodiscard]] typename task<T>::promise_type& promise() const noexcept { return task_.handle_->promise(); }

public:
  using operation_state_concept = stdexec::operation_state_t;

  task_operation(task<T>&& t, Rcvr rcvr) noexcept(std::is_nothrow_move_constructible_v<Rcvr>) :
      task_completion{&on_complete}, rcvr_(std::move(rcvr)), task_(std::move(t))
  {
    promise().completion = this;
  }
  task_operation(task_operation&&) = delete;

  void start() & noexcept
  {
    if constexpr (shares_token)
      promise().set_stop_token(stdexec::get_stop_token(stdexec::get_env(rcvr_)));
    else if constexpr (forwards_token) {
      auto token = stdexec::get_stop_token(stdexec::get_env(rcvr_));
      if (token.stop_possible()) {
        forwarding_.on_receiver_stop.emplace(std::move(token), forward_stop{this});
        promise().set_stop_token(forwarding_.source.get_token());
      }
    }
    task_.handle_->resume();  // may complete, and destroy `*this`, before returning
  }

private:
  void forward_stop_request() noexcept
  {
    forwarding_.forwarding_thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    forwarding_.source.request_stop();
    forwarding_.forwarding_thread.store(std::thread::id{}, std::memory_order_relaxed);
    // a completion from inside `request_stop()` is delivered only now: the source must not be destroyed inside it
    if (forwarding_.completion_pending) complete();
  }

  static void on_complete(task_completion& c) noexcept
  {
    auto& self = static_cast<task_operation&>(c);
    if constexpr (forwards_token) {
      if (self.forwarding_.forwarding_thread.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
        self.forwarding_.completion_pending = true;
        return;
      }
    }
    self.complete();
  }

  void complete() noexcept
  {
    if constexpr (forwards_token) forwarding_.on_receiver_stop.reset();
    auto& p = promise();
    if (p.stopped())
      stdexec::set_stopped(std::move(rcvr_));
    else if (p.has_exception())
      stdexec::set_error(std::move(rcvr_), p.exception());
    else if constexpr (std::is_void_v<T>)
      stdexec::set_value(std::move(rcvr_));
    else
      stdexec::set_value(std::move(rcvr_), std::move(p).get());
  }
};

// The sender interface of `stop_if_requested` (declared in `mp-coro/stop.h`).
struct sender_tag : stdexec::sender_t {};

template<typename Self>
struct stop_if_requested_completions {
  using type = stdexec::completion_signatures<stdexec::set_value_t(), stdexec::set_stopped_t()>;
};

template<typename Rcvr>
struct stop_if_requested_operation {
  Rcvr rcvr;
  void start() & noexcept
  {
    if (stdexec::get_stop_token(stdexec::get_env(rcvr)).stop_requested())
      stdexec::set_stopped(std::move(rcvr));
    else
      stdexec::set_value(std::move(rcvr));
  }
};

/// `stop_if_requested` awaited in a coroutine of another type, through its `as_awaitable` member: the stop token of
/// the awaiting promise's environment, read once. Without a stop the coroutine goes on without suspending. With one, a
/// promise that has only `unhandled_stopped()` (as in C++26) is told so and the coroutine is never resumed.
template<typename Promise>
struct stop_if_requested_awaiter {
  bool stop;
  explicit stop_if_requested_awaiter(Promise& promise) noexcept :
      stop(stdexec::get_stop_token(stdexec::get_env(promise)).stop_requested())
  {
  }
  [[nodiscard]] bool await_ready() const noexcept { return !stop; }
  [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> h) const noexcept
  {
    return h.promise().unhandled_stopped();
  }
  static constexpr void await_resume() noexcept {}
};

#if MP_CORO_LANG_AWAIT_STOPPED
// a promise with `return_stopped()`: the coroutine never suspends, and a stop unwinds it by the language rule
template<typename Promise>
  requires requires(Promise& p) { p.return_stopped(); }
struct stop_if_requested_awaiter<Promise> {
  bool stop;
  explicit stop_if_requested_awaiter(Promise& promise) noexcept :
      stop(stdexec::get_stop_token(stdexec::get_env(promise)).stop_requested())
  {
  }
  static constexpr bool await_ready() noexcept { return true; }
  static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
  [[nodiscard]] bool await_stopped() const noexcept { return stop; }
  static constexpr void await_resume() noexcept {}
};
#endif

/// stdexec's query for the stop token, when it is not the one of `mp-coro/env.h`: the environment of the library's
/// promises answers it.
template<typename Query>
  requires(std::same_as<Query, stdexec::get_stop_token_t> && !std::same_as<Query, get_stop_token_t>)
inline constexpr bool is_stop_token_query<Query> = true;

/// stdexec's query for the allocator, when it is not the one of `mp-coro/env.h`.
template<typename Query>
  requires(std::same_as<Query, stdexec::get_allocator_t> && !std::same_as<Query, get_allocator_t>)
inline constexpr bool is_allocator_query<Query> = true;

/// The stop token of an environment that answers only stdexec's query (`exec::task`'s).
template<typename Env>
  requires(
    !requires(const Env& env) { env.query(get_stop_token); } &&
    requires(const Env& env) { env.query(stdexec::get_stop_token); })
struct env_stop_token<Env> {
  [[nodiscard]] static constexpr auto get(const Env& env) noexcept { return stdexec::get_stop_token(env); }
};

/// A sender whose `as_awaitable` member gives an awaitable that reports a stop by the proposed protocol
/// (`await_stopped()`), so that a promise with `return_stopped()` may use it. A sender of another library may call
/// `unhandled_stopped()` from that member (`stdexec::task` does, and requires it), so the member is used only when
/// the sender says so.
template<typename S>
concept stops_by_return_stopped = requires { typename std::remove_cvref_t<S>::as_awaitable_reports_stops; };

template<typename S, typename Env>
using transformed_sender_t = decltype(stdexec::transform_sender(std::declval<S>(), std::declval<const Env&>()));

/// Found by argument-dependent lookup from `stop_promise::await_transform`: a sender awaited in any of the library's
/// coroutine types, as [exec.as.awaitable] p7 awaits it, with the proposed branch for `return_stopped()` last. A task
/// is a sender too, but it is awaited through its own awaiter.
template<experimental::explicit_sender S, typename P>
  requires(!specialization_of<std::remove_cvref_t<S>, task>)
[[nodiscard]] decltype(auto) await_transform_hook(S&& s, P& promise)
{
  using env = experimental::detail::awaiting_env;
  if constexpr (stops_by_return_stopped<S>)
    return std::forward<S>(s).as_awaitable(promise);  // p7.1
  else if constexpr (stops_by_return_stopped<transformed_sender_t<S, env>>)
    // p7.2: a sender that the domain of the awaiting environment gives an awaitable for (`task_domain`)
    return stdexec::transform_sender(std::forward<S>(s), env{promise.get_env()}).as_awaitable(promise);
  else
    return experimental::sender_awaiter<S>(std::forward<S>(s), promise.get_env());
}

}  // namespace mp_coro::detail
