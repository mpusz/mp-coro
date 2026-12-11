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

#include <mp-coro/inplace_stop_token.h>
#include <mp-coro/task.h>
#include <coroutine>
#include <optional>
#include <utility>

namespace bench {

/// Runs a chain that completes synchronously, on this thread, as its root: no frame of its own and no
/// synchronization, unlike `sync_await`, so that only the chain is measured. Empty if the chain completed as stopped.
template<typename T>
[[nodiscard]] std::optional<T> run_inline(mp_coro::task<T>&& t, mp_coro::inplace_stop_token token = {})
{
  t.set_stop_token(token);
  auto aw = std::move(t).operator co_await();
  aw.await_suspend(std::noop_coroutine()).resume();
  if (aw.await_stopped()) return std::nullopt;
  return aw.await_resume();
}

}  // namespace bench
