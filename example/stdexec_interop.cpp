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


// `mp_coro::task` and std::execution (stdexec), side by side and together.
//
// A stop travels differently in the two:
//   mp_coro::task:          the leaf resumes its coroutine; `await_stopped()` makes it, and every coroutine above it,
//                           leave its scopes, run `return_stopped()` and complete as stopped
//   std::execution::task:   `set_stopped()` calls `unhandled_stopped()` in the sender-awaitable; no coroutine is
//                           resumed, the frames are destroyed later by their owners
//
// Then: senders awaited in a task, a task as a sender, and `stdexec::when_all` stopping a task. Last, the environment
// of a pipeline: a task takes its allocator and its stop token from the senders around it and passes them on to the
// senders it awaits.
// Needs a compiler with the language features (the Clang prototype) and stdexec.

#include <exec/single_thread_context.hpp>
#include <mp-coro/experimental/stdexec.h>
#include <mp-coro/inplace_stop_token.h>
#include <mp-coro/stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <stdexec/execution.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <thread>

using mp_coro::task;
using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::experimental::as_sender;

namespace {

std::thread::id main_thread;

const char* thread_name() { return std::this_thread::get_id() == main_thread ? "main thread" : "other thread"; }

struct trace {
  const char* name;
  explicit trace(const char* n) : name(n) {}
  trace(trace&&) = delete;
  ~trace() { std::printf("    ~%s (%s)\n", name, thread_name()); }
};

// ---- the same chain twice ----

task<int> leaf(frame_context = current_coroutine_context())
{
  trace t("leaf");
  co_await mp_coro::stop_if_requested;
  co_return 1;
}
task<int> middle(frame_context = current_coroutine_context())
{
  trace t("middle");
  co_return 1 + co_await leaf();
}
task<int> top(frame_context = current_coroutine_context())
{
  trace t("top");
  co_return 1 + co_await middle();
}

stdexec::task<int> s_leaf()
{
  trace t("leaf");
  co_await stdexec::just_stopped();
  co_return 1;
}
stdexec::task<int> s_middle()
{
  trace t("middle");
  co_return 1 + co_await s_leaf();
}
stdexec::task<int> s_top()
{
  trace t("top");
  co_return 1 + co_await s_middle();
}

void destructor_order()
{
  std::puts("mp_coro::task, stop requested:");
  {
    mp_coro::inplace_stop_source stopped;
    stopped.request_stop();
    const auto r = mp_coro::sync_await(top(frame_context{}), stopped.get_token());
    std::printf("    sync_await returned %s\n", r ? "a value" : "stopped");
  }
  std::puts("std::execution::task, the leaf awaits just_stopped():");
  {
    const auto r = stdexec::sync_wait(s_top());
    std::printf("    sync_wait returned %s\n", r ? "a value" : "stopped");
  }
}

// ---- a stop requested from another thread ----

task<int> waiter(frame_context = current_coroutine_context())
{
  trace t("waiter");
  co_await mp_coro::until_stopped{};
  co_return 0;
}
task<int> waiter_parent(frame_context = current_coroutine_context())
{
  trace t("parent");
  co_return co_await waiter();
}

void stop_from_another_thread()
{
  std::puts("mp_coro::task, stop requested on another thread:");
  mp_coro::inplace_stop_source src;
  std::thread stopper([&] { src.request_stop(); });
  const auto r = mp_coro::sync_await(waiter_parent(frame_context{}), src.get_token());
  stopper.join();
  std::printf("    sync_await returned %s\n", r ? "a value" : "stopped");
}

// ---- senders in a task, and a task as a sender ----

task<int> awaits_senders(exec::single_thread_context& ctx, frame_context = current_coroutine_context())
{
  int v = co_await stdexec::just(40);
  co_await stdexec::schedule(ctx.get_scheduler());
  std::printf("    after schedule: on the %s\n", thread_name());
  v += co_await (stdexec::just(1) | stdexec::then([](int i) { return i + 1; }));
  co_return v;
}

task<int> awaits_just_stopped(frame_context = current_coroutine_context())
{
  trace t("awaits just_stopped");
  co_await stdexec::just_stopped();  // completes this task as stopped, like any other stop
  co_return 0;
}

stdexec::task<int> std_task_awaiting_task()
{
  // std::execution::task awaits an mp_coro::task through its sender. Its promise has no `context()`, so it names
  // the context: `frame_context{}` is `operator new`.
  co_return co_await as_sender(middle(frame_context{})) + 100;
}

stdexec::task<int> five() { co_return 5; }

task<int> task_awaiting_std_task(frame_context = current_coroutine_context())
{
  // and an mp_coro::task awaits a std::execution::task (a sender)
  co_return co_await five() + 1000;
}

task<int> fails_on(exec::single_thread_context& ctx, frame_context = current_coroutine_context())
{
  co_await stdexec::schedule(ctx.get_scheduler());
  throw std::runtime_error("sibling failed");
}

void interop()
{
  exec::single_thread_context ctx;
  std::puts("senders awaited in an mp_coro::task:");
  {
    const auto r = stdexec::sync_wait(as_sender(awaits_senders(ctx, frame_context{})));
    std::printf("    value %d\n", r ? std::get<0>(*r) : -1);
  }
  {
    const auto r = stdexec::sync_wait(as_sender(awaits_just_stopped(frame_context{})));
    std::printf("    co_await just_stopped(): %s\n", r ? "a value" : "stopped");
  }
  std::puts("std::execution::task and mp_coro::task awaiting each other:");
  {
    const auto r = stdexec::sync_wait(std_task_awaiting_task());
    std::printf("    value %d\n", r ? std::get<0>(*r) : -1);
  }
  {
    const auto r = stdexec::sync_wait(as_sender(task_awaiting_std_task(frame_context{})));
    std::printf("    value %d\n", r ? std::get<0>(*r) : -1);
  }
  std::puts("stdexec::when_all: the sibling fails, the waiting task is stopped and unwinds:");
  try {
    (void)stdexec::sync_wait(
      stdexec::when_all(as_sender(waiter_parent(frame_context{})), as_sender(fails_on(ctx, frame_context{}))));
    std::puts("    no exception (wrong)");
  } catch (const std::runtime_error& e) {
    std::printf("    when_all failed with: %s\n", e.what());
  }
  std::puts("stdexec::when_all: the sibling completes as stopped:");
  {
    const auto r = stdexec::sync_wait(
      stdexec::when_all(as_sender(waiter_parent(frame_context{})), as_sender(awaits_just_stopped(frame_context{}))));
    std::printf("    when_all: %s\n", r ? "a value" : "stopped");
  }
}

// ---- the environment of a pipeline ----

// Counts what it hands out, from a buffer on the stack.
class arena : public std::pmr::memory_resource {
  std::array<std::byte, 4096> buffer_;
  std::pmr::monotonic_buffer_resource upstream_{buffer_.data(), buffer_.size(), std::pmr::null_memory_resource()};
public:
  int allocations = 0;
private:
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    ++allocations;
    return upstream_.allocate(n, a);
  }
  void do_deallocate(void*, std::size_t, std::size_t) override {}
  [[nodiscard]] bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

// A sender written only against std::execution: it completes with `set_stopped()` once the stop token of its
// receiver's environment is stopped, a stand-in for a pending I/O operation.
struct waits_until_stopped {
  using sender_concept = stdexec::sender_t;
  using completion_signatures = stdexec::completion_signatures<stdexec::set_stopped_t()>;

  template<typename Rcvr>
  struct operation {
    struct on_stop {
      operation* self;
      void operator()() const noexcept
      {
        // whoever comes second (this callback or `start`) completes
        if (self->state.exchange(fired, std::memory_order_acq_rel) == started)
          stdexec::set_stopped(std::move(self->rcvr));
      }
    };
    using operation_state_concept = stdexec::operation_state_t;
    enum : int { initial, started, fired };
    Rcvr rcvr;
    std::atomic<int> state{initial};
    std::optional<stdexec::stop_callback_for_t<stdexec::stop_token_of_t<stdexec::env_of_t<Rcvr>>, on_stop>> callback;

    explicit operation(Rcvr r) : rcvr(std::move(r)) {}
    operation(operation&&) = delete;
    void start() & noexcept
    {
      callback.emplace(stdexec::get_stop_token(stdexec::get_env(rcvr)), on_stop{this});
      if (state.exchange(started, std::memory_order_acq_rel) == fired) stdexec::set_stopped(std::move(rcvr));
    }
  };

  template<typename Rcvr>
  [[nodiscard]] operation<Rcvr> connect(Rcvr rcvr) &&
  {
    return operation<Rcvr>(std::move(rcvr));
  }
};

// `noinline` keeps every frame on the heap: with inlining Clang elides the frame of a child awaited directly (HALO),
// which is right but leaves nothing to count.
[[gnu::noinline]] task<int> leaf_of_pipeline(arena& a, frame_context = current_coroutine_context())
{
  // a sender awaited in a task reads the task's environment: the pipeline's allocator, passed on
  const auto alloc = co_await stdexec::read_env(stdexec::get_allocator);
  std::printf("    leaf: get_allocator is the arena: %s\n", alloc.resource() == &a ? "yes" : "no");
  co_return 1;
}

task<int> pipeline_task(arena& a, exec::single_thread_context& ctx, frame_context = current_coroutine_context())
{
  trace t("pipeline task");
  int v = co_await leaf_of_pipeline(a);  // a child task: its frame from the same arena, by the language feature
  // a sender that creates a task in turn: `connect` reads the allocator from this task's environment
  v += co_await as_sender([&](frame_context c) { return leaf_of_pipeline(a, c); });
  co_await stdexec::schedule(ctx.get_scheduler());
  std::printf("    a sender waits for the pipeline's stop on the %s\n", thread_name());
  co_await waits_until_stopped{};  // the pipeline's stop token, passed on through the task's environment
  co_return v;                     // never reached
}

void pipeline_environment()
{
  std::puts("the environment of a pipeline: allocator and stop token in, and on to the senders awaited inside:");
  exec::single_thread_context ctx;
  arena a;
  stdexec::inplace_stop_source src;
  std::jthread canceller([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    src.request_stop();
  });
  const auto r = stdexec::sync_wait(stdexec::write_env(
    as_sender([&](frame_context c) { return pipeline_task(a, ctx, c); }),  // the task is created in `connect`
    stdexec::env{stdexec::prop{stdexec::get_allocator, std::pmr::polymorphic_allocator<std::byte>(&a)},
                 stdexec::prop{stdexec::get_stop_token, src.get_token()}}));
  // the root of each of the two operations, the task, and the two leaves
  std::printf("    pipeline: %s; frames from the arena: %d of 5\n", r ? "a value" : "stopped", a.allocations);
}

}  // namespace

int main()
{
  main_thread = std::this_thread::get_id();
  destructor_order();
  stop_from_another_thread();
  interop();
  pipeline_environment();
}
