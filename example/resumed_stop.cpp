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

// Three ways for "stopped" to travel up a chain of coroutines, side by side:
//
//   frame:    this branch's model (stop.h): the leaf calls `promise.unhandled_stopped()`, no coroutine is resumed,
//             the owner destroys the suspended frames later
//   awaiter:  the alternative (resumed_stop.h): the leaf resumes the coroutine, `await_stopped()` makes every
//             level unwind itself (emulated with an exception)
//   stdexec:  `std::execution::task` (stdexec::task): `set_stopped` calls `unhandled_stopped()` in the
//             sender-awaitable, the coroutine is never resumed
//
// Each chain has three levels, each with a local whose destructor prints; the leaf sees the stop.
// Then: senders awaited in a `resumed::task`, a `resumed::task` as a sender, and `when_all` sibling cancellation.

#include <exec/single_thread_context.hpp>
#include <mp-coro/experimental/context_task.h>
#include <mp-coro/experimental/resumed_stop_stdexec.h>
#include <stdexec/execution.hpp>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

#if defined(__GNUC__) && !defined(__clang__)
// GCC 15 reports stdexec::task's sized `operator delete` as mismatched with its `operator new` (a false positive)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

namespace ex = mp_coro::experimental;
namespace rs = mp_coro::experimental::resumed;

namespace {

std::thread::id main_thread;

const char* thread_name() { return std::this_thread::get_id() == main_thread ? "main thread" : "other thread"; }

struct trace {
  const char* name;
  explicit trace(const char* n) : name(n) {}
  trace(trace&&) = delete;
  ~trace() { std::printf("    ~%s (%s)\n", name, thread_name()); }
};

// ---- frame model (this branch) ----

template<typename T>
using ftask = ex::basic_task<T, ex::default_new_policy>;

ftask<int> f_leaf()
{
  trace t("leaf");
  co_await ex::stop_if_requested;
  co_return 1;
}
ftask<int> f_middle()
{
  trace t("middle");
  co_return 1 + co_await f_leaf();
}
ftask<int> f_top()
{
  trace t("top");
  co_return 1 + co_await f_middle();
}

// ---- awaiter model (the alternative) ----

rs::task<int> r_leaf()
{
  trace t("leaf");
  co_await rs::stop_if_requested;
  co_return 1;
}
rs::task<int> r_middle()
{
  trace t("middle");
  co_return 1 + co_await r_leaf();
}
rs::task<int> r_top()
{
  trace t("top");
  co_return 1 + co_await r_middle();
}

// ---- std::execution::task ----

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
  ex::inplace_stop_source stopped;
  stopped.request_stop();

  std::puts("frame model:");
  {
    auto t = f_top();
    const auto r = std::move(t).run_inline(stopped.get_token());
    std::printf("    run_inline returned %s\n", r ? "a value" : "stopped");
    std::puts("    destroying the root task");
  }
  std::puts("awaiter model:");
  {
    auto t = r_top();
    const auto r = std::move(t).run_inline(stopped.get_token());
    std::printf("    run_inline returned %s\n", r ? "a value" : "stopped");
    std::puts("    destroying the root task");
  }
  std::puts("std::execution::task:");
  {
    const auto r = stdexec::sync_wait(s_top());
    std::printf("    sync_wait returned %s\n", r ? "a value" : "stopped");
  }
}

// ---- a stop requested from another thread ----

ftask<int> f_waiter()
{
  trace t("waiter");
  co_await ex::until_stopped{};
  co_return 0;
}
ftask<int> f_waiter_parent()
{
  trace t("parent");
  co_return co_await f_waiter();
}

rs::task<int> r_waiter()
{
  trace t("waiter");
  co_await rs::until_stopped{};
  co_return 0;
}
rs::task<int> r_waiter_parent()
{
  trace t("parent");
  co_return co_await r_waiter();
}

void stop_from_another_thread()
{
  {
    std::puts("frame model, stop requested on another thread:");
    ex::inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    const auto r = ex::sync_await(f_waiter_parent(), src.get_token());
    stopper.join();
    std::printf("    sync_await returned %s\n", r ? "a value" : "stopped");
  }
  {
    std::puts("awaiter model, stop requested on another thread:");
    ex::inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    const auto r = rs::sync_await(r_waiter_parent(), src.get_token());
    stopper.join();
    std::printf("    sync_await returned %s\n", r ? "a value" : "stopped");
  }
}

// ---- senders in a resumed::task, and a resumed::task as a sender ----

rs::task<int> awaits_senders(exec::single_thread_context& ctx)
{
  int v = co_await stdexec::just(40);
  co_await stdexec::schedule(ctx.get_scheduler());
  std::printf("    after schedule: on the %s\n", thread_name());
  v += co_await (stdexec::just(1) | stdexec::then([](int i) { return i + 1; }));
  co_return v;
}

rs::task<int> awaits_just_stopped()
{
  trace t("awaits just_stopped");
  co_await stdexec::just_stopped();
  co_return 0;
}

stdexec::task<int> std_task_awaiting_resumed_task()
{
  // the other direction inside a coroutine: std::execution::task awaits a resumed::task through its sender
  co_return co_await rs::as_sender(r_middle()) + 100;
}

stdexec::task<int> five() { co_return 5; }

rs::task<int> resumed_task_awaiting_std_task()
{
  // and a resumed::task awaits a std::execution::task (a sender)
  co_return co_await five() + 1000;
}

rs::task<int> fails_on(exec::single_thread_context& ctx)
{
  co_await stdexec::schedule(ctx.get_scheduler());
  throw std::runtime_error("sibling failed");
}

void interop()
{
  exec::single_thread_context ctx;
  std::puts("senders awaited in a resumed::task:");
  {
    const auto r = stdexec::sync_wait(rs::as_sender(awaits_senders(ctx)));
    std::printf("    value %d\n", r ? std::get<0>(*r) : -1);
  }
  {
    const auto r = stdexec::sync_wait(rs::as_sender(awaits_just_stopped()));
    std::printf("    co_await just_stopped(): %s\n", r ? "a value" : "stopped");
  }
  std::puts("std::execution::task and resumed::task awaiting each other:");
  {
    const auto r = stdexec::sync_wait(std_task_awaiting_resumed_task());
    std::printf("    value %d\n", r ? std::get<0>(*r) : -1);
  }
  {
    const auto r = stdexec::sync_wait(rs::as_sender(resumed_task_awaiting_std_task()));
    std::printf("    value %d\n", r ? std::get<0>(*r) : -1);
  }
  std::puts("when_all: the sibling fails, the waiting resumed::task is stopped and unwinds:");
  try {
    (void)stdexec::sync_wait(stdexec::when_all(rs::as_sender(r_waiter_parent()), rs::as_sender(fails_on(ctx))));
    std::puts("    no exception (wrong)");
  } catch (const std::runtime_error& e) {
    std::printf("    when_all failed with: %s\n", e.what());
  }
  std::puts("when_all: the sibling completes as stopped:");
  {
    const auto r =
      stdexec::sync_wait(stdexec::when_all(rs::as_sender(r_waiter_parent()), rs::as_sender(awaits_just_stopped())));
    std::printf("    when_all: %s\n", r ? "a value" : "stopped");
  }
}

}  // namespace

int main()
{
  main_thread = std::this_thread::get_id();
  destructor_order();
  stop_from_another_thread();
  interop();
}
