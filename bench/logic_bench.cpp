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

// The same business logic written as coroutines and as senders, for docs/coroutine-context/. Coroutines have two costs
// that senders avoid: cancellation (which the proposal addresses) and a frame allocation per call. This measures the
// second, and how far each way of managing it gets towards the sender pipeline.
//
// The logic: a call tree of depth D. Every level makes two calls, the second depending on the result of the first,
// and computes on the results:
//
//   level<D>(x):  a = level<D-1>(x);  b = level<D-1>(a ^ D);  return mix(a, b, D)
//   level<0>(x):  return x * 3 + 1
//
// so a tree of depth D makes 2^(D+1) - 1 calls. Every version has the same structure, made of templates on D:
//   - plain functions: the synchronous floor
//   - senders: `level<D-1>(x) | let_value([](int a) { return level<D-1>(a ^ D) | then(mix); })`, started by a
//     receiver on the stack
//   - the same senders type-erased (`exec::any_sender`) at every level, `noinline`: what a function compiled
//     separately returns
//   - mp_coro::task, every coroutine `noinline`, frames from the global heap or from a bump arena (`frame_context`)
//   - mp_coro::task, inlinable: the compiler may elide the frame allocations (HALO)
//   - std::execution::task (stdexec's `stdexec::task`), `noinline`, under `sync_wait`, frames from the global heap or
//     from the same bump arena through `allocator_arg_t` (`polymorphic_allocator` as the environment's allocator),
//     and from the arena without scheduler affinity (`inline_scheduler` as its start scheduler), which
//     `mp_coro::task` does not have either
// Reported: ns per call of `level` (the tree's time divided by its number of calls), and the global-heap allocations
// per tree in parentheses.

#include "run_inline.h"
#include <exec/any_sender_of.hpp>
#include <mp-coro/experimental/stdexec.h>
#include <mp-coro/task.h>
#include <stdexec/execution.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <new>
#include <utility>

#if defined(__GNUC__) && !defined(__clang__)
// GCC reports stdexec::task's sized `operator delete` as mismatched with its `operator new` (a false positive)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

// ---- global heap counter ----
static std::atomic<long> global_allocations{0};
void* operator new(std::size_t n)
{
  global_allocations.fetch_add(1, std::memory_order_relaxed);
  if (void* p = std::malloc(n)) return p;
  throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using mp_coro::frame_context;
using mp_coro::task;

constexpr int mix(int a, int b, int d) noexcept { return (a * 7 + b) ^ (d << 3); }

// ---- plain functions ----
template<int D>
[[gnu::noinline]] int plain(int x)
{
  if constexpr (D == 0)
    return x * 3 + 1;
  else {
    const int a = plain<D - 1>(x);
    const int b = plain<D - 1>(a ^ D);
    return mix(a, b, D);
  }
}

// ---- senders ----
template<int D>
auto sender(int x)
{
  if constexpr (D == 0)
    return stdexec::just(x * 3 + 1);
  else
    return sender<D - 1>(x) | stdexec::let_value([](int a) {
             return sender<D - 1>(a ^ D) | stdexec::then([a](int b) { return mix(a, b, D); });
           });
}

// the same senders, type-erased at every level, as a function compiled separately has to return them
using any_int_sender = exec::any_sender<exec::any_receiver<stdexec::completion_signatures<
  stdexec::set_value_t(int), stdexec::set_error_t(std::exception_ptr), stdexec::set_stopped_t()>>>;

template<int D>
[[gnu::noinline]] any_int_sender erased(int x)
{
  if constexpr (D == 0)
    return stdexec::just(x * 3 + 1);
  else
    return erased<D - 1>(x) | stdexec::let_value([](int a) {
             return erased<D - 1>(a ^ D) | stdexec::then([a](int b) { return mix(a, b, D); });
           });
}

struct int_receiver {
  using receiver_concept = stdexec::receiver_t;
  int* out;
  void set_value(int v) && noexcept { *out = v; }
  void set_error(std::exception_ptr) && noexcept { std::abort(); }
  void set_stopped() && noexcept { std::abort(); }
};

template<typename S>
int run_sender(S&& s)
{
  int r = 0;
  auto op = stdexec::connect(std::forward<S>(s), int_receiver{&r});
  stdexec::start(op);
  return r;
}

// ---- mp_coro::task, noinline ----
template<int D>
[[gnu::noinline]] task<int> coro(int x, frame_context ctx)
{
  if constexpr (D == 0)
    co_return x * 3 + 1;
  else {
    const int a = co_await coro<D - 1>(x, ctx);
    const int b = co_await coro<D - 1>(a ^ D, ctx);
    co_return mix(a, b, D);
  }
}

// ---- mp_coro::task, inlinable ----
template<int D>
task<int> coro_inline(int x, frame_context ctx)
{
  if constexpr (D == 0)
    co_return x * 3 + 1;
  else {
    const int a = co_await coro_inline<D - 1>(x, ctx);
    const int b = co_await coro_inline<D - 1>(a ^ D, ctx);
    co_return mix(a, b, D);
  }
}

// ---- std::execution::task ----
template<int D>
[[gnu::noinline]] stdexec::task<int> std_coro(int x)
{
  if constexpr (D == 0)
    co_return x * 3 + 1;
  else {
    const int a = co_await std_coro<D - 1>(x);
    const int b = co_await std_coro<D - 1>(a ^ D);
    co_return mix(a, b, D);
  }
}

// ---- std::execution::task, frames from the same arena through allocator_arg_t ----
struct pmr_task_env {
  using allocator_type = std::pmr::polymorphic_allocator<std::byte>;
};
template<typename T>
using pmr_std_task = stdexec::task<T, pmr_task_env>;

// the same without scheduler affinity: `mp_coro::task` has none either
struct pmr_inline_task_env {
  using allocator_type = std::pmr::polymorphic_allocator<std::byte>;
  using start_scheduler_type = stdexec::inline_scheduler;
};

template<int D>
[[gnu::noinline]] stdexec::task<int, pmr_inline_task_env> std_coro_inline_sched(std::allocator_arg_t,
                                                                                pmr_task_env::allocator_type alloc,
                                                                                int x)
{
  if constexpr (D == 0)
    co_return x * 3 + 1;
  else {
    const int a = co_await std_coro_inline_sched<D - 1>(std::allocator_arg, alloc, x);
    const int b = co_await std_coro_inline_sched<D - 1>(std::allocator_arg, alloc, a ^ D);
    co_return mix(a, b, D);
  }
}

template<int D>
[[gnu::noinline]] pmr_std_task<int> std_coro_arena(std::allocator_arg_t, pmr_task_env::allocator_type alloc, int x)
{
  if constexpr (D == 0)
    co_return x * 3 + 1;
  else {
    const int a = co_await std_coro_arena<D - 1>(std::allocator_arg, alloc, x);
    const int b = co_await std_coro_arena<D - 1>(std::allocator_arg, alloc, a ^ D);
    co_return mix(a, b, D);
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

// A bump-pointer arena reset after every tree
class arena_resource : public std::pmr::memory_resource {
  alignas(std::max_align_t) std::byte buf_[1 << 20];
  std::size_t used_ = 0;
public:
  void reset() noexcept { used_ = 0; }
private:
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    used_ = (used_ + a - 1) & ~(a - 1);
    if (used_ + n > sizeof(buf_)) throw std::bad_alloc{};
    void* p = buf_ + used_;
    used_ += n;
    return p;
  }
  void do_deallocate(void*, std::size_t, std::size_t) override {}
  bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

volatile int input = 5;
int sink = 0;

#define CHECK_EQ(a, b)                                                       \
  do {                                                                       \
    if ((a) != (b)) {                                                        \
      std::fprintf(stderr, "%s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      std::abort();                                                          \
    }                                                                        \
  } while (false)

template<int D>
void row(arena_resource& arena)
{
  constexpr int calls = (2 << D) - 1;
  const int runs = 2'000'000 / calls + 1000;
  const int expected = plain<D>(input);

  auto f_plain = [] { sink += plain<D>(input); };
  auto f_sender = [] { sink += run_sender(sender<D>(input)); };
  auto f_erased = [] { sink += run_sender(erased<D>(input)); };
  auto f_heap = [] { sink += *bench::run_inline(coro<D>(input, frame_context{})); };
  auto f_arena = [&arena] {
    sink += *bench::run_inline(coro<D>(input, frame_context{&arena}));
    arena.reset();
  };
  auto f_inline = [] { sink += *bench::run_inline(coro_inline<D>(input, frame_context{})); };
  auto f_std = [] { sink += std::get<0>(*stdexec::sync_wait(std_coro<D>(input))); };
  auto f_std_arena = [&arena] {
    sink += std::get<0>(
      *stdexec::sync_wait(std_coro_arena<D>(std::allocator_arg, pmr_task_env::allocator_type(&arena), input)));
    arena.reset();
  };
  auto f_std_inline_sched = [&arena] {
    sink += std::get<0>(
      *stdexec::sync_wait(std_coro_inline_sched<D>(std::allocator_arg, pmr_task_env::allocator_type(&arena), input)));
    arena.reset();
  };

  CHECK_EQ(run_sender(sender<D>(input)), expected);
  CHECK_EQ(run_sender(erased<D>(input)), expected);
  CHECK_EQ(*bench::run_inline(coro<D>(input, frame_context{})), expected);
  CHECK_EQ(*bench::run_inline(coro_inline<D>(input, frame_context{})), expected);
  CHECK_EQ(std::get<0>(*stdexec::sync_wait(std_coro<D>(input))), expected);
  CHECK_EQ(std::get<0>(
             *stdexec::sync_wait(std_coro_arena<D>(std::allocator_arg, pmr_task_env::allocator_type(&arena), input))),
           expected);
  arena.reset();

  auto cell = [&](auto& f) {
    const long allocs = allocations_per_run(f);
    std::printf(" | %6.2f ns (%4ld)", best_ns_per_run(runs, f) / calls, allocs);
  };
  std::printf("%5d | %5d", D, calls);
  cell(f_plain);
  cell(f_sender);
  cell(f_erased);
  cell(f_heap);
  cell(f_std);
  cell(f_arena);
  cell(f_std_arena);
  cell(f_std_inline_sched);
  cell(f_inline);
  std::puts("");
}

int main()
{
  static arena_resource arena;
  std::printf(
    "L. the same logic as coroutines and as senders: ns per call of `level` (global-heap allocations per tree)\n");
  std::printf(
    "depth | calls | plain functions    | senders            | senders, erased    | heap: mp_coro::task "
    "| std::execution::task | arena: mp_coro::task | std::execution::task | the same, no affinity "
    "| mp_coro::task, HALO\n");
  row<1>(arena);
  row<2>(arena);
  row<4>(arena);
  row<6>(arena);
  row<8>(arena);
  std::printf("\n(sink %d)\n", sink);
}
