// mp_coro only (a library choice, not a language feature): a task coroutine without a
// `frame_context` parameter does not compile, so a chain cannot drop the context halfway.
#include <mp-coro/frame_context.h>
#include <mp-coro/task.h>

mp_coro::task<int> forgot(int x) { co_return x; }  // error: static_assert in the promise
