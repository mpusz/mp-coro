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
struct awaiting_env : mp_coro::detail::promise_env {
  using promise_env::query;
  [[nodiscard]] stdexec::inline_scheduler query(stdexec::get_start_scheduler_t) const noexcept { return {}; }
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

template<typename T, typename Rcvr>
class [[nodiscard]] task_operation {
  struct forward_stop {
    task_operation* self;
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

  /// A task created before: only the frame of the root comes from the receiver's allocator.
  task_operation(task<T>&& t, Rcvr rcvr) :
      rcvr_(std::move(rcvr)),
      frame_resource_(stdexec::get_env(rcvr_)),
      root_(detail::make_sender_root(std::move(t), result_, frame_context{frame_resource_.get()}))
  {
    init();
  }
  /// A task created here, from the receiver's allocator.
  template<typename F>
  task_operation(std::in_place_t, F& factory, Rcvr rcvr) :
      rcvr_(std::move(rcvr)),
      frame_resource_(stdexec::get_env(rcvr_)),
      root_(detail::make_sender_root(std::invoke(factory, frame_context{frame_resource_.get()}), result_,
                                     frame_context{frame_resource_.get()}))
  {
    init();
  }
  task_operation(task_operation&&) = delete;

  void start() & noexcept
  {
    on_receiver_stop_.emplace(stdexec::get_stop_token(stdexec::get_env(rcvr_)), forward_stop{this});
    root_.handle().promise().set_stop_token(source_.get_token());
    root_.handle().resume();  // may complete, and destroy `*this`, before returning
  }

private:
  void init() noexcept
  {
    auto& p = root_.handle().promise();
    p.complete = &on_complete;
    p.operation = this;
  }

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

namespace detail {

template<typename T>
struct task_completions {
  using sender_concept = stdexec::sender_t;
  using completion_signatures =
    stdexec::completion_signatures<typename set_value_signature<T>::type, stdexec::set_error_t(std::exception_ptr),
                                   stdexec::set_stopped_t()>;
};

}  // namespace detail

template<typename T>
class [[nodiscard]] task_sender : public detail::task_completions<T> {
  task<T> task_;
public:
  explicit task_sender(task<T>&& t) noexcept : task_(std::move(t)) {}

  template<stdexec::receiver Rcvr>
  [[nodiscard]] task_operation<T, Rcvr> connect(Rcvr rcvr) &&
  {
    return task_operation<T, Rcvr>(std::move(task_), std::move(rcvr));
  }
};

/// A task created in `connect`, from the receiver's allocator, as a sender.
template<typename F>
class [[nodiscard]] task_factory_sender :
    public detail::task_completions<typename std::invoke_result_t<F&, frame_context>::value_type> {
  using value_type = typename std::invoke_result_t<F&, frame_context>::value_type;
  F factory_;
public:
  explicit task_factory_sender(F factory) : factory_(std::move(factory)) {}

  template<stdexec::receiver Rcvr>
  [[nodiscard]] task_operation<value_type, Rcvr> connect(Rcvr rcvr) &&
  {
    return task_operation<value_type, Rcvr>(std::in_place, factory_, std::move(rcvr));
  }
};

/// A task as a sender (completes with the value, `std::exception_ptr`, or stopped).
template<typename T>
[[nodiscard]] task_sender<T> as_sender(task<T>&& t) noexcept
{
  return task_sender<T>(std::move(t));
}

/// As above, for the task `factory(frame_context{...})` creates in `connect`, from the receiver's allocator
/// (`get_allocator` of its environment; `operator new` if it has none).
template<typename F>
  requires std::invocable<F&, frame_context> && specialization_of<std::invoke_result_t<F&, frame_context>, task>
[[nodiscard]] task_factory_sender<std::decay_t<F>> as_sender(F&& factory)
{
  return task_factory_sender<std::decay_t<F>>(std::forward<F>(factory));
}

/// A cancellation point as a sender: completes with `set_stopped()` if a stop has been requested through the
/// receiver's environment (`get_stop_token`), and with `set_value()` otherwise. Usable in a pipeline and awaited in
/// any coroutine: in one with `return_stopped()` it unwinds it, in one with `unhandled_stopped()` it does what any
/// stopped sender does there. `stop_if_requested` is the same check as an awaitable of the library.
struct stop_point_t {
  using sender_concept = stdexec::sender_t;
  using completion_signatures = stdexec::completion_signatures<stdexec::set_value_t(), stdexec::set_stopped_t()>;

  template<typename Rcvr>
  struct operation {
    Rcvr rcvr;
    void start() & noexcept
    {
      if (stdexec::get_stop_token(stdexec::get_env(rcvr)).stop_requested())
        stdexec::set_stopped(std::move(rcvr));
      else
        stdexec::set_value(std::move(rcvr));
    }
  };

  template<stdexec::receiver Rcvr>
  [[nodiscard]] operation<Rcvr> connect(Rcvr rcvr) const noexcept(std::is_nothrow_move_constructible_v<Rcvr>)
  {
    return {std::move(rcvr)};
  }
};

inline constexpr stop_point_t stop_point{};

}  // namespace mp_coro::experimental

namespace mp_coro::detail {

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

/// Found by argument-dependent lookup from `stop_promise::await_transform`: a sender awaited in any of the library's
/// coroutine types.
template<experimental::explicit_sender S, typename P>
[[nodiscard]] experimental::sender_awaiter<S> await_transform_hook(S&& s, P& promise)
{
  return experimental::sender_awaiter<S>(std::forward<S>(s), promise.get_env());
}

}  // namespace mp_coro::detail
