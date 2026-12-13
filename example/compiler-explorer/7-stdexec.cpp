// std::execution meets the stopped completion (needs stdexec next to mp-coro).
// mp_coro emulates the proposed branch of `as_awaitable`: a sender that completes with
// set_stopped() resumes the task, which unwinds as from any other stop. For comparison,
// std::execution::task today: unhandled_stopped() destroys the frames from outside.
// The output is the same (same order, same thread); what differs is who runs the cleanup:
// only the resumed body could later run a `stopped { }` block or co_await in cleanup.
#include <mp-coro/experimental/stdexec.h>
#include <mp-coro/frame_context.h>
#include <mp-coro/task.h>
#include <stdexec/execution.hpp>
#include <cstdio>

using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::task;
using mp_coro::experimental::as_sender;

struct guard {
  const char* name;
  ~guard() { std::printf("  ~%s\n", name); }
};

task<int> leaf(frame_context = current_coroutine_context())
{
  guard g{"leaf"};
  int v = co_await stdexec::just(40);  // a sender's value
  co_await stdexec::just_stopped();    // a sender's stop: this task completes as stopped
  co_return v;                         // not reached
}

task<int> parent(frame_context = current_coroutine_context())
{
  guard g{"parent"};
  co_return 1 + co_await leaf();  // the stop unwinds this level too
}

stdexec::task<int> s_leaf()
{
  guard g{"s_leaf"};
  co_await stdexec::just_stopped();
  co_return 0;
}

stdexec::task<int> s_parent()
{
  guard g{"s_parent"};
  co_return 1 + co_await s_leaf();
}

int main()
{
  std::puts("mp_coro::task as a sender (proposed behavior, emulated):");
  auto r = stdexec::sync_wait(as_sender(parent(frame_context{})));
  std::printf("  -> %s\n", r ? "a value" : "stopped");

  std::puts("std::execution::task (C++26 behavior):");
  auto s = stdexec::sync_wait(s_parent());
  std::printf("  -> %s\n", s ? "a value" : "stopped");
}
