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


// The library's tools against their standard counterparts used through interoperation, for
// docs/coroutine-context/measurements.md ("The standard adaptors over a task"). test/stdexec_interop_test.cpp checks that each pair behaves the
// same; this measures what the standard path costs. Reported: ns per operation, the `mp_coro` tool and its standard
// counterpart over `as_sender`. The groups (`when_all`, `when_any`) are in bench/group_bench.cpp.
//   - stop token:          `co_await get_stop_token` / `co_await read_env(get_stop_token)`, inside a task
//   - stopped_as_optional: a child task completing with a value, and one completing as stopped, awaited inside a task
//   - sync root:           `sync_await(t)` / `sync_wait(as_sender(t))`
//   - created in connect:  `as_sender(factory)` / `read_env(get_allocator) | let_value(...)`, under `sync_wait`
//   - spawn:               `mp_coro::spawn(t)` / `spawn(as_sender(t) | upon_error(...), counting_scope)`
// "mp_coro::task" is "language" with the Clang prototype; the `_emulated` executable forces the library's emulation.

#include "run_inline.h"
#include <mp-coro/experimental/stdexec.h>
#include <mp-coro/spawn.h>
#include <mp-coro/stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <stdexec/execution.hpp>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory_resource>
#include <tuple>

using mp_coro::frame_context;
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
constexpr int per_task = 64;  // operations awaited inside one task, so that its own cost is spread

void row(const char* name, double ours, double standard)
{
  std::printf("%-30s | %9.1f ns | %9.1f ns | %5.2fx\n", name, ours, standard, standard / ours);
}

// ---- the operations ----

[[gnu::noinline]] task<int> value_of(int v, frame_context) { co_return v; }

[[gnu::noinline]] task<int> stops_by_itself(frame_context)
{
  co_await stdexec::just_stopped();
  co_return -1;  // never reached
}

[[gnu::noinline]] task<void> sets(int* out, frame_context)
{
  ++*out;
  co_return;
}

// ---- the stop token ----

[[gnu::noinline]] task<int> reads_token_natively(frame_context)
{
  int n = 0;
  for (int i = 0; i < per_task; ++i) n += (co_await mp_coro::get_stop_token).stop_possible() ? 1 : 0;
  co_return n;
}

[[gnu::noinline]] task<int> reads_token_through_read_env(frame_context)
{
  int n = 0;
  for (int i = 0; i < per_task; ++i) n += (co_await stdexec::read_env(stdexec::get_stop_token)).stop_possible() ? 1 : 0;
  co_return n;
}

// ---- stopped_as_optional ----

[[gnu::noinline]] task<int> optional_values_natively(frame_context ctx)
{
  int n = 0;
  for (int i = 0; i < per_task; ++i) n += *co_await mp_coro::stopped_as_optional(value_of(1, ctx));
  co_return n;
}

[[gnu::noinline]] task<int> optional_values_through_std(frame_context ctx)
{
  int n = 0;
  for (int i = 0; i < per_task; ++i) n += *co_await stdexec::stopped_as_optional(as_sender(value_of(1, ctx)));
  co_return n;
}

[[gnu::noinline]] task<int> optional_stops_natively(frame_context ctx)
{
  int n = 0;
  for (int i = 0; i < per_task; ++i) n += (co_await mp_coro::stopped_as_optional(stops_by_itself(ctx))) ? 0 : 1;
  co_return n;
}

[[gnu::noinline]] task<int> optional_stops_through_std(frame_context ctx)
{
  int n = 0;
  for (int i = 0; i < per_task; ++i)
    n += (co_await stdexec::stopped_as_optional(as_sender(stops_by_itself(ctx)))) ? 0 : 1;
  co_return n;
}

// ---- created in `connect`, from the pipeline's allocator ----

using pmr_allocator = std::pmr::polymorphic_allocator<std::byte>;

auto pipeline_env() { return stdexec::prop{stdexec::get_allocator, pmr_allocator(std::pmr::new_delete_resource())}; }

int created_by_factory()
{
  return std::get<0>(
    *stdexec::sync_wait(stdexec::write_env(as_sender([](frame_context c) { return value_of(1, c); }), pipeline_env())));
}

int created_by_let_value()
{
  return std::get<0>(*stdexec::sync_wait(stdexec::write_env(
    stdexec::read_env(stdexec::get_allocator) |
      stdexec::let_value([](const pmr_allocator& a) { return as_sender(value_of(1, frame_context{a.resource()})); }),
    pipeline_env())));
}

}  // namespace

int main()
{
  const auto terminating = [](std::exception_ptr) noexcept { std::terminate(); };

  // every pair gives the same result before it is measured
  CHECK(*bench::run_inline(reads_token_natively(frame_context{})) == 0);  // no stop token from `run_inline`
  CHECK(*bench::run_inline(reads_token_through_read_env(frame_context{})) == 0);
  CHECK(*bench::run_inline(optional_values_natively(frame_context{})) == per_task);
  CHECK(*bench::run_inline(optional_values_through_std(frame_context{})) == per_task);
  CHECK(*bench::run_inline(optional_stops_natively(frame_context{})) == per_task);
  CHECK(*bench::run_inline(optional_stops_through_std(frame_context{})) == per_task);
  CHECK(*mp_coro::sync_await(value_of(1, frame_context{})) == 1);
  CHECK(std::get<0>(*stdexec::sync_wait(as_sender(value_of(1, frame_context{})))) == 1);
  CHECK(created_by_factory() == 1 && created_by_let_value() == 1);

  std::printf("H. the library's tools against their standard counterparts: ns per operation, mp_coro::task (%s)\n",
              stopped_mode);
  std::printf("%-30s | %12s | %12s | %s\n", "tool", "mp_coro", "standard", "standard / mp_coro");

  constexpr int task_runs = 20'000;
  constexpr int root_runs = 200'000;

  row("stop token",
      best_ns_per_run(task_runs, [] { sink += *bench::run_inline(reads_token_natively(frame_context{})); }) / per_task,
      best_ns_per_run(task_runs, [] { sink += *bench::run_inline(reads_token_through_read_env(frame_context{})); }) /
        per_task);
  row("stopped_as_optional, value",
      best_ns_per_run(task_runs, [] { sink += *bench::run_inline(optional_values_natively(frame_context{})); }) /
        per_task,
      best_ns_per_run(task_runs, [] { sink += *bench::run_inline(optional_values_through_std(frame_context{})); }) /
        per_task);
  row(
    "stopped_as_optional, stopped",
    best_ns_per_run(task_runs, [] { sink += *bench::run_inline(optional_stops_natively(frame_context{})); }) / per_task,
    best_ns_per_run(task_runs, [] { sink += *bench::run_inline(optional_stops_through_std(frame_context{})); }) /
      per_task);
  row("sync root", best_ns_per_run(root_runs, [] { sink += *mp_coro::sync_await(value_of(1, frame_context{})); }),
      best_ns_per_run(root_runs,
                      [] { sink += std::get<0>(*stdexec::sync_wait(as_sender(value_of(1, frame_context{})))); }));
  row("created in connect", best_ns_per_run(root_runs, [] { sink += created_by_factory(); }),
      best_ns_per_run(root_runs, [] { sink += created_by_let_value(); }));

  int ours = 0;
  int standard = 0;
  const double spawn_ours = best_ns_per_run(task_runs, [&] {
    for (int i = 0; i < per_task; ++i) mp_coro::spawn(sets(&ours, frame_context{}));
  });
  const double spawn_std = best_ns_per_run(task_runs, [&] {
    stdexec::counting_scope scope;
    for (int i = 0; i < per_task; ++i)
      stdexec::spawn(as_sender(sets(&standard, frame_context{})) | stdexec::upon_error(terminating), scope.get_token());
    stdexec::sync_wait(scope.join());
  });
  CHECK(ours == standard && ours > 0);
  row("spawn", spawn_ours / per_task, spawn_std / per_task);

  std::printf("\n(sink %d)\n", sink);
}
