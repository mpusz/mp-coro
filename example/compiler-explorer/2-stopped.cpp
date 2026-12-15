// The stopped completion: an awaiter whose `await_stopped()` returns true after the resumption completes the
// awaiting coroutine as stopped: `promise.return_stopped()`, then every scope is left (destructors
// run, no `catch` is entered), then `final_suspend`. Each level above does the same by itself.
#include <mp-coro/frame_context.h>
#include <mp-coro/inplace_stop_token.h>
#include <mp-coro/stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <cstdio>
#include <optional>

using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::task;

struct guard {
  const char* name;
  ~guard() { std::printf("  ~%s\n", name); }
};

[[gnu::noinline]] task<int> leaf(frame_context = current_coroutine_context())
{
  guard g{"leaf"};
  co_await mp_coro::stop_if_requested;  // a cancellation point: reports the stop
  co_return 1;                          // not reached
}

[[gnu::noinline]] task<int> middle(frame_context = current_coroutine_context())
{
  guard g{"middle"};
  try {
    co_return 1 + co_await leaf();  // nothing written for the stop: it unwinds this level too
  } catch (...) {
    std::puts("  catch (...)");  // never: a stop is not an exception
  }
  co_return -100;  // not reached
}

[[gnu::noinline]] task<int> top(frame_context = current_coroutine_context())
{
  guard g{"top"};
  // handles the stop of one await (what a future `stopped { }` block would do)
  if (std::optional<int> v = co_await mp_coro::stopped_as_optional(middle())) co_return *v;
  std::puts("  top: middle completed as stopped, using a fallback");
  co_return -1;
}

int main()
{
  mp_coro::inplace_stop_source src;
  src.request_stop();

  std::puts("awaiting middle() directly:");
  std::optional<int> r = mp_coro::sync_await(middle(frame_context{}), src.get_token());
  std::printf("  -> %s\n", r ? "a value" : "stopped");

  std::puts("awaiting top(), which handles the stop:");
  r = mp_coro::sync_await(top(frame_context{}), src.get_token());
  std::printf("  -> %d\n", *r);
}
