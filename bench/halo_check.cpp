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

// HALO check: with inlining allowed, how many coroutine frames of a three-level chain still reach the global heap?
// The benchmark disables inlining on purpose; this program shows what the compiler does when it can see through.

#include "rejected_variant_a/frame_hook_task.h"
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"  // the replaced `operator new` is `malloc`-based
#endif

static std::atomic<long> global_allocations{0};
void* operator new(std::size_t n)
{
  global_allocations.fetch_add(1, std::memory_order_relaxed);
  if (void* p = std::malloc(n)) return p;
  throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace variant_a = mp_coro::rejected_variant_a;  // only for comparison
using new_task = variant_a::basic_task<int, variant_a::default_new_policy>;

static new_task leaf(int x) { co_return x + 1; }
static new_task middle(int x) { co_return co_await leaf(x) + co_await leaf(x + 1); }
static new_task top(int x) { co_return co_await middle(x); }

static mp_coro::task<int> task_leaf(int x, mp_coro::frame_context) { co_return x + 1; }
static mp_coro::task<int> task_middle(int x, mp_coro::frame_context ctx)
{
  co_return co_await task_leaf(x, ctx) + co_await task_leaf(x + 1, ctx);
}
static mp_coro::task<int> task_top(int x, mp_coro::frame_context ctx) { co_return co_await task_middle(x, ctx); }

int main(int argc, char**)
{
  long before = global_allocations.load();
  const int r1 = *top(argc).run_inline();
  const long variant_a_frames = global_allocations.load() - before;

  before = global_allocations.load();
  auto t = task_top(argc, mp_coro::frame_context{});
  const int r2 = mp_coro::sync_await(t).value();
  const long task_frames = global_allocations.load() - before;  // includes the `sync_await` frame

  std::printf("variant A (rejected): %ld of 4 frames on the heap\n", variant_a_frames);
  std::printf("mp_coro::task:        %ld of 4 frames on the heap\n", task_frames - 1);  // minus the `sync_await` frame
  return r1 + r2 == 2 * (2 * argc + 3) ? 0 : 1;
}
