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

// The library's `when_all` and `when_any` against std::execution's used through interoperation
// (`stdexec::when_all` / `exec::when_any` over `as_sender`), for docs/coroutine-context.md. Every group runs inside
// an `mp_coro::task`, so the columns differ only in the group. Reported: ns per group of `n` operations.
//   - when_all: `n` operations completing with a value
//   - when_any: `n - 1` operations suspended until a stop is requested, then one completing with a value: the
//     group asks the others to stop, and they unwind
// "mp_coro::task" is "language" with the Clang prototype; the `_emulated` executable forces the library's
// emulation. The last column is std::execution alone (`stdexec::task` operations, `sync_wait` as the root).

#include "run_inline.h"
#include <exec/when_any.hpp>
#include <mp-coro/experimental/stdexec.h>
#include <mp-coro/stop.h>
#include <mp-coro/task.h>
#include <mp-coro/when_all.h>
#include <mp-coro/when_any.h>
#include <stdexec/execution.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <tuple>
#include <utility>

#if defined(__GNUC__) && !defined(__clang__)
// GCC reports stdexec::task's sized `operator delete` as mismatched with its `operator new` (a false positive)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

using mp_coro::task;
using mp_coro::experimental::as_sender;

namespace {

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

int sink = 0;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

constexpr const char* stopped_mode = MP_CORO_LANG_AWAIT_STOPPED ? "language" : "emulated";

// ---- the operations ----

[[gnu::noinline]] task<int> value_of(int v, mp_coro::frame_context) { co_return v; }

[[gnu::noinline]] task<int> waits_for_stop(mp_coro::frame_context)
{
  co_await mp_coro::until_stopped{};
  co_return -1;  // never reached
}

[[gnu::noinline]] stdexec::task<int> std_value_of(int v) { co_return v; }

template<std::size_t>
using int_t = int;

template<typename Tuple>
int sum(const Tuple& t)
{
  return std::apply([](auto... v) { return (0 + ... + v); }, t);
}

// ---- when_all ----

template<std::size_t... I>
[[gnu::noinline]] task<int> native_all(std::index_sequence<I...>, mp_coro::frame_context ctx)
{
  co_return sum(co_await mp_coro::when_all(value_of(int{I}, ctx)...));
}

template<std::size_t... I>
[[gnu::noinline]] task<int> interop_all(std::index_sequence<I...>, mp_coro::frame_context ctx)
{
  co_return sum(co_await stdexec::when_all(as_sender(value_of(int{I}, ctx))...));
}

template<std::size_t... I>
int std_all(std::index_sequence<I...>)
{
  return sum(*stdexec::sync_wait(stdexec::when_all(std_value_of(int{I})...)));
}

// ---- when_any: n - 1 operations wait for the stop, the last one completes ----

template<std::size_t... I>
[[gnu::noinline]] task<int> native_any(std::index_sequence<I...>, mp_coro::frame_context ctx)
{
  co_return co_await mp_coro::when_any((void(I), waits_for_stop(ctx))..., value_of(42, ctx));
}

template<std::size_t... I>
[[gnu::noinline]] task<int> interop_any(std::index_sequence<I...>, mp_coro::frame_context ctx)
{
  co_return co_await exec::when_any((void(I), as_sender(waits_for_stop(ctx)))..., as_sender(value_of(42, ctx)));
}

template<std::size_t N>
void run()
{
  const int runs = std::max(2000, 200'000 / static_cast<int>(N));
  constexpr auto all = std::make_index_sequence<N>{};
  constexpr auto others = std::make_index_sequence<N - 1>{};
  constexpr int expected_sum = static_cast<int>(N * (N - 1) / 2);

  CHECK(*bench::run_inline(native_all(all, mp_coro::frame_context{})) == expected_sum);
  CHECK(*bench::run_inline(interop_all(all, mp_coro::frame_context{})) == expected_sum);
  CHECK(std_all(all) == expected_sum);
  CHECK(*bench::run_inline(native_any(others, mp_coro::frame_context{})) == 42);
  CHECK(*bench::run_inline(interop_any(others, mp_coro::frame_context{})) == 42);

  const double a1 =
    best_ns_per_run(runs, [&] { sink += *bench::run_inline(native_all(all, mp_coro::frame_context{})); });
  const double a2 =
    best_ns_per_run(runs, [&] { sink += *bench::run_inline(interop_all(all, mp_coro::frame_context{})); });
  const double a3 = best_ns_per_run(runs, [&] { sink += std_all(all); });
  const double b1 =
    best_ns_per_run(runs, [&] { sink += *bench::run_inline(native_any(others, mp_coro::frame_context{})); });
  const double b2 =
    best_ns_per_run(runs, [&] { sink += *bench::run_inline(interop_any(others, mp_coro::frame_context{})); });
  std::printf("%5zu | %10.1f ns | %24.1f ns | %18.1f ns | %10.1f ns | %24.1f ns\n", N, a1, a2, a3, b1, b2);
}

}  // namespace

int main()
{
  std::printf(
    "G. groups: ns per group of n operations, mp_coro::task (%s)\n"
    "    n | when_all: native | stdexec::when_all over as_sender | std::execution alone | when_any: native | "
    "exec::when_any over as_sender\n",
    stopped_mode);
  run<2>();
  run<4>();
  run<16>();
  std::printf("\n(sink %d)\n", sink);
}
