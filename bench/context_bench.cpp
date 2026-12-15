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

// Micro-benchmarks for docs/coroutine-context/measurements.md.
//
// "mp_coro::task" is the target: the caller context and the stopped completion of the proposal. Built twice when the
// compiler implements the language rules: as is ("language"), and with the library's emulation forced (the
// `_emulated` executable, "emulated"). The other task types are the rejected frame-hook design (variant A,
// bench/rejected_variant_a/), kept only for comparison.
//
// A. Creation-time context: a chain of `depth` nested `co_await f(...)` calls, every coroutine `noinline`
//    (separately compiled), with each allocation channel. Reported: ns per coroutine call and global-heap
//    allocations per chain.
// B. Cancellation: the same chain whose leaf observes a stop. A stop as an exception, rethrown at every level (about
//    what a library pays for a body that unwinds itself without the language features), against the "stopped"
//    completion (no exception). The baseline of C++26 as it is, `unhandled_stopped()`, is measured in cancel_bench.
// C. The price of cancellation support on the happy path: the chain with `co_await stop_if_requested` in every frame,
// no stop. E. Frame sizes of the chains of A (bytes per frame, as allocated, including the 8-byte resource footer).

#include "rejected_variant_a/frame_hook_task.h"
#include "run_inline.h"
#include <mp-coro/frame_context.h>
#include <mp-coro/stop.h>
#include <mp-coro/task.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <new>
#include <vector>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"  // the replaced `operator new` is `malloc`-based
#endif

// ---- global heap counter ----
static std::atomic<long> global_allocations{0};
static std::size_t last_global_allocation = 0;
void* operator new(std::size_t n)
{
  global_allocations.fetch_add(1, std::memory_order_relaxed);
  last_global_allocation = n;
  if (void* p = std::malloc(n)) return p;
  throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace variant_a = mp_coro::rejected_variant_a;  // only for comparison
using variant_a::frame_context;

// ---- the chains: identical bodies, different creation-time channels ----

// mp_coro::task with an empty context: its frames come from `operator new`
[[gnu::noinline]] mp_coro::task<int> plain_chain(int d, mp_coro::frame_context)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await plain_chain(d - 1, mp_coro::frame_context{});
}

// mp_coro::task with the caller context
#if MP_CORO_LANG_COROUTINE_CONTEXT
[[gnu::noinline]] mp_coro::task<int> target_chain(int d, mp_coro::frame_context = mp_coro::current_coroutine_context())
{
  if (d == 0) co_return 1;
  co_return 1 + co_await target_chain(d - 1);
}
#else
// WORKAROUND(no compiler support): the context is read from the promise and passed on by hand
[[gnu::noinline]] mp_coro::task<int> target_chain(int d, mp_coro::frame_context)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await target_chain(d - 1, co_await mp_coro::current_context);
}
#endif
constexpr const char* context_mode = MP_CORO_LANG_COROUTINE_CONTEXT ? "language" : "emulated";
constexpr const char* stopped_mode = MP_CORO_LANG_AWAIT_STOPPED ? "language" : "emulated";

using new_task = variant_a::basic_task<int, variant_a::default_new_policy>;
[[gnu::noinline]] new_task new_chain(int d)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await new_chain(d - 1);
}

using arg_task = variant_a::basic_task<int, variant_a::allocator_arg_policy>;
[[gnu::noinline]] arg_task arg_chain(std::allocator_arg_t, std::pmr::polymorphic_allocator<> a, int d)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await arg_chain(std::allocator_arg, a, d - 1);
}

using tls_task = variant_a::basic_task<int, variant_a::thread_local_policy>;
[[gnu::noinline]] tls_task tls_chain(int d)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await tls_chain(d - 1);
}

using ctx_task = variant_a::task<int>;
[[gnu::noinline]] ctx_task ctx_chain(int d, frame_context)
{
  if (d == 0) co_return 1;
  const frame_context ctx = co_await variant_a::current_context;  // the emulation: read the promise's context()
  co_return 1 + co_await ctx_chain(d - 1, ctx);
}

// What the compiler would generate for `ctx_direct_chain(d - 1)` with the intrinsic in the default argument: the
// caller's context passed straight on. Here the caller's context is its own parameter, so it is forwarded as is.
[[gnu::noinline]] ctx_task ctx_direct_chain(int d, frame_context ctx)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await ctx_direct_chain(d - 1, ctx);
}

// ---- cancellation ----

struct cancelled {};
bool cancel_flag = false;

[[gnu::noinline]] mp_coro::task<int> throwing_chain(int d, mp_coro::frame_context ctx)
{
  if (d == 0) {
    if (cancel_flag) throw cancelled{};
    co_return 1;
  }
  co_return 1 + co_await throwing_chain(d - 1, ctx);
}

[[gnu::noinline]] new_task stoppable_chain(int d)
{
  if (d == 0) {
    co_await variant_a::stop_if_requested;
    co_return 1;
  }
  co_return 1 + co_await stoppable_chain(d - 1);
}

[[gnu::noinline]] new_task checkpoint_every_frame(int d)
{
  co_await variant_a::stop_if_requested;
  if (d == 0) co_return 1;
  co_return 1 + co_await checkpoint_every_frame(d - 1);
}

[[gnu::noinline]] mp_coro::task<int> target_stoppable_chain(int d, mp_coro::frame_context ctx)
{
  if (d == 0) {
    co_await mp_coro::stop_if_requested;
    co_return 1;
  }
  co_return 1 + co_await target_stoppable_chain(d - 1, ctx);
}

[[gnu::noinline]] mp_coro::task<int> target_checkpoint_every_frame(int d, mp_coro::frame_context ctx)
{
  co_await mp_coro::stop_if_requested;
  if (d == 0) co_return 1;
  co_return 1 + co_await target_checkpoint_every_frame(d - 1, ctx);
}

// ---- the root that catches the exception ----

[[gnu::noinline]] mp_coro::task<int> throwing_root(int d, mp_coro::frame_context ctx)
{
  try {
    co_return co_await throwing_chain(d, ctx);
  } catch (const cancelled&) {
    co_return -1;
  }
}

// ---- harness ----

template<typename F>
double best_ns_per_run(int runs, F&& f)
{
  double best = 1e300;
  for (int rep = 0; rep < 15; ++rep) {
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < runs; ++i) f();
    const auto t1 = std::chrono::steady_clock::now();
    best = std::min(best, std::chrono::duration<double, std::nano>(t1 - t0).count() / runs);
  }
  return best;
}

template<typename F>
long allocations_per_run(F&& f)
{
  const long before = global_allocations.load();
  f();
  return global_allocations.load() - before;
}

// A bump-pointer arena reset after every chain: the "frame allocator as simple as a stack" of P4223R2.
// Identical for every channel, so the differences between channels are the cost of the channel itself.
class arena_resource : public std::pmr::memory_resource {
  alignas(std::max_align_t) std::byte buf_[1 << 16];
  std::size_t used_ = 0;
public:
  std::size_t last_allocation = 0;
  void reset() noexcept { used_ = 0; }
private:
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    last_allocation = n;
    used_ = (used_ + a - 1) & ~(a - 1);
    if (used_ + n > sizeof(buf_)) throw std::bad_alloc{};
    void* p = buf_ + used_;
    used_ += n;
    return p;
  }
  void do_deallocate(void*, std::size_t, std::size_t) override {}
  bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

int sink = 0;
#define CHECK_EQ(a, b)                                                       \
  do {                                                                       \
    if ((a) != (b)) {                                                        \
      std::fprintf(stderr, "%s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      std::abort();                                                          \
    }                                                                        \
  } while (false)

int main()
{
  static arena_resource arena;
  std::pmr::memory_resource* const pool = &arena;
  const std::vector<int> depths{1, 4, 16, 64};

  std::puts("A. creation-time context: ns per coroutine call (global-heap allocations per chain)");
  std::puts("   default new = glibc malloc; the three channels all allocate from the same bump arena");
  std::printf(
    "depth | mp_coro::task, empty context | mp_coro::task, caller context (%s) | variant A (rejected): default new | "
    "allocator_arg | thread_local | caller context | caller context, passed on (as generated)\n",
    context_mode);
  for (const int d : depths) {
    const int calls = d + 1;  // coroutines per chain
    const int runs = std::max(2000, 2'000'000 / calls);

    auto plain = [&] { sink += *bench::run_inline(plain_chain(d, mp_coro::frame_context{})); };
    auto target = [&] {
      sink += *bench::run_inline(target_chain(d, mp_coro::frame_context{pool}));
      arena.reset();
    };
    auto dnew = [&] { sink += *new_chain(d).run_inline(); };
    auto arg = [&] {
      sink += *arg_chain(std::allocator_arg, pool, d).run_inline();
      arena.reset();
    };
    auto tls = [&] {
      {
        variant_a::frame_resource_guard g(pool);
        sink += *tls_chain(d).run_inline();
      }
      arena.reset();
    };
    auto ctx = [&] {
      sink += *ctx_chain(d, frame_context{pool}).run_inline();
      arena.reset();
    };
    auto direct = [&] {
      sink += *ctx_direct_chain(d, frame_context{pool}).run_inline();
      arena.reset();
    };

    CHECK_EQ(*bench::run_inline(target_chain(d, mp_coro::frame_context{pool})), d + 1);
    CHECK_EQ(allocations_per_run(target), 0);
    CHECK_EQ(*arg_chain(std::allocator_arg, pool, d).run_inline(), d + 1);
    CHECK_EQ(*ctx_chain(d, frame_context{pool}).run_inline(), d + 1);
    CHECK_EQ(*ctx_direct_chain(d, frame_context{pool}).run_inline(), d + 1);
    arena.reset();

    std::printf(
      "%5d | %9.2f ns (%4ld) | %9.2f ns (%2ld) | %6.2f ns (%4ld) | %7.2f ns (%2ld) | %6.2f ns (%2ld) | %8.2f ns (%2ld) "
      "| %8.2f ns (%2ld)\n",
      d, best_ns_per_run(runs, plain) / calls, allocations_per_run(plain), best_ns_per_run(runs, target) / calls,
      allocations_per_run(target), best_ns_per_run(runs, dnew) / calls, allocations_per_run(dnew),
      best_ns_per_run(runs, arg) / calls, allocations_per_run(arg), best_ns_per_run(runs, tls) / calls,
      allocations_per_run(tls), best_ns_per_run(runs, ctx) / calls, allocations_per_run(ctx),
      best_ns_per_run(runs, direct) / calls, allocations_per_run(direct));
  }

  std::puts("\nB. cancellation of a chain whose leaf sees the stop: ns per cancelled chain");
  std::printf("depth | exception (today) | mp_coro::task, stopped (%s) | variant A (rejected), stopped | ratio\n",
              stopped_mode);
  mp_coro::inplace_stop_source src;
  src.request_stop();
  const mp_coro::inplace_stop_token stopped_token = src.get_token();
  cancel_flag = true;
  for (const int d : depths) {
    const int runs = std::max(1000, 200'000 / (d + 1));
    CHECK_EQ(*bench::run_inline(throwing_root(d, mp_coro::frame_context{})), -1);
    CHECK_EQ(bench::run_inline(target_stoppable_chain(d, mp_coro::frame_context{}), stopped_token).has_value(), false);
    CHECK_EQ(stoppable_chain(d).run_inline(stopped_token).has_value(), false);
    const double e =
      best_ns_per_run(runs, [&] { sink += *bench::run_inline(throwing_root(d, mp_coro::frame_context{})); });
    const double t = best_ns_per_run(runs, [&] {
      sink += bench::run_inline(target_stoppable_chain(d, mp_coro::frame_context{}), stopped_token) ? 1 : 0;
    });
    const double s = best_ns_per_run(runs, [&] { sink += stoppable_chain(d).run_inline(stopped_token) ? 1 : 0; });
    std::printf("%5d | %14.1f ns | %24.1f ns | %19.1f ns | %5.1fx\n", d, e, t, s, e / t);
  }
  cancel_flag = false;

  std::puts("\nC. happy path: ns per coroutine call, no stop requested");
  std::printf(
    "depth | mp_coro::task (%s): no stop check | stop_if_requested in every frame | + live stop token | frame hook "
    "(A): no stop check | stop_if_requested in every frame | + live stop token\n",
    stopped_mode);
  mp_coro::inplace_stop_source live;
  const mp_coro::inplace_stop_token live_token = live.get_token();
  for (const int d : depths) {
    const int calls = d + 1;
    const int runs = std::max(2000, 2'000'000 / calls);
    const double ta =
      best_ns_per_run(runs, [&] { sink += *bench::run_inline(plain_chain(d, mp_coro::frame_context{})); });
    const double tb = best_ns_per_run(
      runs, [&] { sink += *bench::run_inline(target_checkpoint_every_frame(d, mp_coro::frame_context{})); });
    const double tc = best_ns_per_run(runs, [&] {
      sink += *bench::run_inline(target_checkpoint_every_frame(d, mp_coro::frame_context{}), live_token);
    });
    const double a = best_ns_per_run(runs, [&] { sink += *new_chain(d).run_inline(); });
    const double b = best_ns_per_run(runs, [&] { sink += *checkpoint_every_frame(d).run_inline(); });
    const double c = best_ns_per_run(runs, [&] { sink += *checkpoint_every_frame(d).run_inline(live_token); });
    std::printf("%5d | %31.2f ns | %29.2f ns | %13.2f ns | %24.2f ns | %29.2f ns | %13.2f ns\n", d, ta / calls,
                tb / calls, tc / calls, a / calls, b / calls, c / calls);
  }

  std::puts("\nE. frame size of one link of each chain (bytes, as allocated; each includes an 8-byte resource footer)");
  {
    {
      auto t = plain_chain(0, mp_coro::frame_context{});
    }
    const std::size_t plain_size = last_global_allocation;
    {
      auto t = target_chain(0, mp_coro::frame_context{pool});
    }
    const std::size_t target_size = arena.last_allocation;
    {
      auto t = new_chain(0);
    }
    const std::size_t new_size = last_global_allocation;
    {
      auto t = arg_chain(std::allocator_arg, pool, 0);
    }
    const std::size_t arg_size = arena.last_allocation;
    {
      variant_a::frame_resource_guard g(pool);
      auto t = tls_chain(0);
    }
    const std::size_t tls_size = arena.last_allocation;
    {
      auto t = ctx_chain(0, frame_context{pool});
    }
    const std::size_t ctx_size = arena.last_allocation;
    {
      auto t = ctx_direct_chain(0, frame_context{pool});
    }
    const std::size_t direct_size = arena.last_allocation;
    arena.reset();
    std::printf(
      "mp_coro::task, empty context | mp_coro::task, caller context (%s) | variant A (rejected): default new | "
      "allocator_arg | "
      "thread_local | caller context | passed on\n",
      context_mode);
    std::printf("%zu | %zu | %zu | %zu | %zu | %zu | %zu\n", plain_size, target_size, new_size, arg_size, tls_size,
                ctx_size, direct_size);
  }
  std::printf("\n(sink %d)\n", sink);
}
