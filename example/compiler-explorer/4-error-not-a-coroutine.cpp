// Ill-formed: a call that uses the default argument where no coroutine encloses it.
// The context would be lost silently, so the caller's context makes it a compile error.
#include <mp-coro/frame_context.h>
#include <mp-coro/task.h>

using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::task;

task<int> leaf(int x, frame_context = current_coroutine_context()) { co_return x; }

// OK: a plain function may declare the default and pass on what it received
task<int> twice(int x, frame_context ctx = current_coroutine_context()) { return leaf(2 * x, ctx); }

// error: a plain function has no coroutine context to give
task<int> wrapper(int x) { return leaf(x); }
