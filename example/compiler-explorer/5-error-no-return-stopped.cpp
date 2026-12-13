// Ill-formed: a coroutine whose promise has no `return_stopped()` awaits something that may stop.
// Today an awaiter has no way to report a stop. Under the proposal, an awaiter that may report one
// cannot be awaited where the promise has nowhere to put it: the program does not compile.
#include <mp-coro/frame_context.h>
#include <mp-coro/stop.h>
#include <mp-coro/task.h>
#include <coroutine>
#include <exception>

using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::task;

// a fire-and-forget coroutine type that knows nothing of the proposal
struct fire_and_forget {
  struct promise_type {
    fire_and_forget get_return_object() { return {}; }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() {}
    void unhandled_exception() { std::terminate(); }
  };
};

task<int> may_stop(frame_context = current_coroutine_context()) { co_return 1; }

fire_and_forget ok()
{
  // OK: the adaptor handles the stop and cannot stop itself
  (void)co_await mp_coro::stopped_as_optional(may_stop(frame_context{}));
}

fire_and_forget bad()
{
  // error: the task's awaiter may stop, and this promise has no return_stopped()
  (void)co_await may_stop(frame_context{});
}
