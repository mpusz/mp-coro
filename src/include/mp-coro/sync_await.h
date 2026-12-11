// The MIT License (MIT)
//
// Copyright (c) 2021 Mateusz Pusz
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

#include <mp-coro/bits/synchronized_task.h>
#include <mp-coro/concepts.h>
#include <mp-coro/stop.h>
#include <mp-coro/trace.h>
#include <latch>
#include <utility>

namespace mp_coro {

/// Blocks until `awaitable` completes. When it may complete as stopped (its awaiter declares `await_stopped()`), the
/// result is a `std::optional`, empty when it stopped, whether `token` requested the stop or the operation stopped by
/// itself (`std::this_thread::sync_wait` returns an optional for the same reason).
template<awaitable A>
[[nodiscard]] decltype(auto) sync_await(A&& awaitable, inplace_stop_token token = {})
{
  struct sync {
    std::latch latch{1};
    void notify_awaitable_completed() { latch.count_down(); }
  };

  TRACE_FUNC();
  auto sync_task = detail::make_synchronized_task<sync>(std::forward<A>(awaitable));
  sync work_done;
  sync_task.start(work_done, token);
  work_done.latch.wait();
  // the frame of `sync_task` is destroyed when this function returns, so a value result is
  // moved out of it rather than returned as a reference into it
  if constexpr (may_stop<A>) {
    using R = decltype(std::move(sync_task).get());
    if (sync_task.stopped()) return stopped_optional<R>{};
    if constexpr (std::is_void_v<R>) {
      std::move(sync_task).get();
      return stopped_optional<R>{std::in_place};
    } else
      return stopped_optional<R>{std::move(sync_task).get()};
  } else
    return std::move(sync_task).get();
}

}  // namespace mp_coro
