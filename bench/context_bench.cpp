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

// Micro-benchmarks for docs/coroutine-context.md.
//
// A. Creation-time context: a chain of `depth` nested `co_await f(...)` calls, every coroutine `noinline`
//    (separately compiled), with each allocation channel. Reported: ns per coroutine call and global-heap
//    allocations per chain.
// B. Cancellation: the same chain whose leaf observes a stop. Today's way (an exception, rethrown at every level)
//    against the "stopped" completion (no exception, frames destroyed by their owners).
// C. The price of cancellation support on the happy path: the chain with `co_await stop_if_requested` in every frame,
// no stop. E. Frame sizes of the chains of A (bytes per frame, as allocated, including the 8-byte resource footer).

#include <mp-coro/experimental/context_task.h>
#include <mp-coro/task.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <new>
#include <vector>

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

namespace ex = mp_coro::experimental;
using ex::frame_context;

// ---- the chains: identical bodies, different creation-time channels ----

[[gnu::noinline]] mp_coro::task<int> legacy_chain(int d)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await legacy_chain(d - 1);
}

using new_task = ex::basic_task<int, ex::default_new_policy>;
[[gnu::noinline]] new_task new_chain(int d)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await new_chain(d - 1);
}

using arg_task = ex::basic_task<int, ex::allocator_arg_policy>;
[[gnu::noinline]] arg_task arg_chain(std::allocator_arg_t, std::pmr::polymorphic_allocator<> a, int d)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await arg_chain(std::allocator_arg, a, d - 1);
}

using tls_task = ex::basic_task<int, ex::thread_local_policy>;
[[gnu::noinline]] tls_task tls_chain(int d)
{
  if (d == 0) co_return 1;
  co_return 1 + co_await tls_chain(d - 1);
}

using ctx_task = ex::task<int>;
[[gnu::noinline]] ctx_task ctx_chain(int d, frame_context)
{
  if (d == 0) co_return 1;
  const frame_context ctx = co_await ex::current_context;  // the emulation: read the promise's context()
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

[[gnu::noinline]] mp_coro::task<int> throwing_chain(int d)
{
  if (d == 0) {
    if (cancel_flag) throw cancelled{};
    co_return 1;
  }
  co_return 1 + co_await throwing_chain(d - 1);
}

[[gnu::noinline]] new_task stoppable_chain(int d)
{
  if (d == 0) {
    co_await ex::stop_if_requested;
    co_return 1;
  }
  co_return 1 + co_await stoppable_chain(d - 1);
}

[[gnu::noinline]] new_task checkpoint_every_frame(int d)
{
  co_await ex::stop_if_requested;
  if (d == 0) co_return 1;
  co_return 1 + co_await checkpoint_every_frame(d - 1);
}

// ---- roots for the legacy chains (an experimental task can be run inline; a legacy one cannot) ----

using root_task = ex::basic_task<int, ex::default_new_policy>;

[[gnu::noinline]] root_task legacy_root(int d) { co_return co_await legacy_chain(d); }

[[gnu::noinline]] root_task throwing_root(int d)
{
  try {
    co_return co_await throwing_chain(d);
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
  std::puts(
    "depth | legacy mp_coro::task | default new | allocator_arg | thread_local | caller context (1a) | caller context, "
    "passed on (1a, as generated)");
  for (const int d : depths) {
    const int calls = d + 1;  // coroutines per chain (the legacy chain needs one more: an experimental root)
    const int runs = std::max(2000, 2'000'000 / calls);

    auto legacy = [&] { sink += *legacy_root(d).run_inline(); };
    auto dnew = [&] { sink += *new_chain(d).run_inline(); };
    auto arg = [&] {
      sink += *arg_chain(std::allocator_arg, pool, d).run_inline();
      arena.reset();
    };
    auto tls = [&] {
      {
        ex::frame_resource_guard g(pool);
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

    CHECK_EQ(*arg_chain(std::allocator_arg, pool, d).run_inline(), d + 1);
    CHECK_EQ(*ctx_chain(d, frame_context{pool}).run_inline(), d + 1);
    CHECK_EQ(*ctx_direct_chain(d, frame_context{pool}).run_inline(), d + 1);
    arena.reset();

    std::printf(
      "%5d | %9.2f ns (%4ld) | %6.2f ns (%4ld) | %7.2f ns (%2ld) | %6.2f ns (%2ld) | %8.2f ns (%2ld) | %8.2f ns "
      "(%2ld)\n",
      d, best_ns_per_run(runs, legacy) / (calls + 1), allocations_per_run(legacy), best_ns_per_run(runs, dnew) / calls,
      allocations_per_run(dnew), best_ns_per_run(runs, arg) / calls, allocations_per_run(arg),
      best_ns_per_run(runs, tls) / calls, allocations_per_run(tls), best_ns_per_run(runs, ctx) / calls,
      allocations_per_run(ctx), best_ns_per_run(runs, direct) / calls, allocations_per_run(direct));
  }

  std::puts("\nB. cancellation of a chain whose leaf sees the stop: ns per cancelled chain");
  std::puts("depth | exception (today) | stopped completion | ratio");
  ex::inplace_stop_source src;
  src.request_stop();
  const ex::inplace_stop_token stopped_token = src.get_token();
  cancel_flag = true;
  for (const int d : depths) {
    const int runs = std::max(1000, 200'000 / (d + 1));
    CHECK_EQ(*throwing_root(d).run_inline(), -1);
    CHECK_EQ(stoppable_chain(d).run_inline(stopped_token).has_value(), false);
    const double e = best_ns_per_run(runs, [&] { sink += *throwing_root(d).run_inline(); });
    const double s = best_ns_per_run(runs, [&] { sink += stoppable_chain(d).run_inline(stopped_token) ? 1 : 0; });
    std::printf("%5d | %14.1f ns | %15.1f ns | %5.1fx\n", d, e, s, e / s);
  }
  cancel_flag = false;

  std::puts("\nC. happy path: ns per coroutine call, no stop requested");
  std::puts("depth | no stop check | stop_if_requested in every frame | + stop token from a live stop_source");
  ex::inplace_stop_source live;
  const ex::inplace_stop_token live_token = live.get_token();
  for (const int d : depths) {
    const int calls = d + 1;
    const int runs = std::max(2000, 2'000'000 / calls);
    const double a = best_ns_per_run(runs, [&] { sink += *new_chain(d).run_inline(); });
    const double b = best_ns_per_run(runs, [&] { sink += *checkpoint_every_frame(d).run_inline(); });
    const double c = best_ns_per_run(runs, [&] { sink += *checkpoint_every_frame(d).run_inline(live_token); });
    std::printf("%5d | %10.2f ns | %22.2f ns | %33.2f ns\n", d, a / calls, b / calls, c / calls);
  }

  std::puts("\nE. frame size of one link of each chain (bytes, as allocated; the policies add an 8-byte footer)");
  {
    {
      auto t = legacy_chain(0);
    }
    const std::size_t legacy_size = last_global_allocation;
    {
      auto t = new_chain(0);
    }
    const std::size_t new_size = last_global_allocation;
    {
      auto t = arg_chain(std::allocator_arg, pool, 0);
    }
    const std::size_t arg_size = arena.last_allocation;
    {
      ex::frame_resource_guard g(pool);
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
    std::puts("legacy mp_coro::task | default new | allocator_arg | thread_local | caller context (1a) | passed on");
    std::printf("%zu | %zu | %zu | %zu | %zu | %zu\n", legacy_size, new_size, arg_size, tls_size, ctx_size,
                direct_size);
  }
  std::printf("\n(sink %d)\n", sink);
}
