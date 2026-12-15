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

// Cancellation compared with the mechanisms in use today, for docs/coroutine-context/measurements.md.
//
// A chain of `depth` nested `co_await f(d - 1)` calls (`depth + 1` coroutines, every one `noinline`) whose leaf
// observes a cancellation and reports it up:
//   - exception:   the leaf throws, every level rethrows from its `await_resume` (`exception_ptr` in the promise)
//   - error_code:  the leaf returns `errc::operation_canceled` as a value and every level checks it and returns it
//                  (Capy's style: `auto [ec, n] = co_await ...; if (ec) co_return ...;`)
//   - stdexec:     `std::execution::task` (stdexec's `stdexec::task`), the leaf awaits `just_stopped()`, every level
//                  is completed as stopped through `unhandled_stopped()`; the root is `sync_wait`. Without scheduler
//                  affinity (`inline_scheduler` as its start scheduler), which `mp_coro::task` does not have either
//   - mp_coro::task: the target design: the leaf's `co_await stop_if_requested` sees the stop token and resumes the
//                  coroutine, `await_stopped()` makes every level unwind itself. "language" with the Clang prototype;
//                  the `_emulated` executable forces the library's emulation (an exception per level)
//   - as generated: the same design written as the compiler would generate it: after the resumption the caller
//                  checks the child's stopped flag and leaves like `co_return` (a minimal task, no exception)
//   - variant A:   the rejected frame-hook design (bench/rejected_variant_a/): `unhandled_stopped()` up to the root,
//                  no coroutine resumed; only for comparison
// Every variant is also run with nothing cancelled (the same chain completing with a value), so the cost of the
// cancellation itself is the difference. Exception and error_code use the task type of variant A
// (`basic_task<..., default_new_policy>`), so they differ from it only in how the cancellation travels.

#include "rejected_variant_a/frame_hook_task.h"
#include "run_inline.h"
#include <mp-coro/inplace_stop_token.h>
#include <mp-coro/stop.h>
#include <mp-coro/task.h>
#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <system_error>
#include <vector>

#if __has_include(<stdexec/execution.hpp>)
#include <stdexec/execution.hpp>
#define MP_CORO_BENCH_STDEXEC 1
#endif

namespace variant_a = mp_coro::rejected_variant_a;  // only for comparison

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
bool cancel = false;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

template<typename T>
using task = variant_a::basic_task<T, variant_a::default_new_policy>;

// ---- exception ----

struct cancelled {};

[[gnu::noinline]] task<int> throwing_chain(int d)
{
  if (d == 0) {
    if (cancel) throw cancelled{};
    co_return 1;
  }
  co_return 1 + co_await throwing_chain(d - 1);
}

int run_throwing(int d)
{
  try {
    return *throwing_chain(d).run_inline();
  } catch (const cancelled&) {
    return -1;
  }
}

// ---- error_code as a value (Capy) ----

struct io_result {
  std::error_code ec;
  int value = 0;
};

[[gnu::noinline]] task<io_result> ec_chain(int d)
{
  if (d == 0) {
    if (cancel) co_return io_result{std::make_error_code(std::errc::operation_canceled), 0};
    co_return io_result{{}, 1};
  }
  const io_result r = co_await ec_chain(d - 1);
  if (r.ec) co_return r;
  co_return io_result{{}, r.value + 1};
}

int run_ec(int d)
{
  const io_result r = *ec_chain(d).run_inline();
  return r.ec ? -1 : r.value;
}

// ---- variant A (rejected): the stopped completion through the frame ----

mp_coro::inplace_stop_source stopped_source;
mp_coro::inplace_stop_source live_source;

[[gnu::noinline]] task<int> stoppable_chain(int d)
{
  if (d == 0) {
    co_await variant_a::stop_if_requested;
    co_return 1;
  }
  co_return 1 + co_await stoppable_chain(d - 1);
}

int run_stopped(int d)
{
  const auto r = stoppable_chain(d).run_inline(cancel ? stopped_source.get_token() : live_source.get_token());
  return r ? *r : -1;
}

// ---- the target: mp_coro::task ----

constexpr const char* stopped_mode = MP_CORO_LANG_AWAIT_STOPPED ? "language" : "emulated";

[[gnu::noinline]] mp_coro::task<int> target_chain(int d, mp_coro::frame_context ctx)
{
  if (d == 0) {
    co_await mp_coro::stop_if_requested;
    co_return 1;
  }
  co_return 1 + co_await target_chain(d - 1, ctx);
}

int run_target(int d)
{
  const auto r = bench::run_inline(target_chain(d, mp_coro::frame_context{}),
                                   cancel ? stopped_source.get_token() : live_source.get_token());
  return r ? *r : -1;
}

// ---- "stopped" on the awaiter, as the compiler would generate it ----
// A minimal task: the promise keeps a stopped flag; after every resumption the caller reads the child's flag
// (what `await_stopped()` returns) and, if set, leaves like `co_return` and marks itself stopped.

struct stopped_t {};
constexpr stopped_t stopped{};
struct stop_check_t {};
constexpr stop_check_t stop_check{};

class gen_task {
public:
  struct promise_type {
    std::coroutine_handle<> continuation = std::noop_coroutine();
    mp_coro::inplace_stop_token token{};
    bool stopped = false;
    int value = 0;

    static std::suspend_always initial_suspend() noexcept { return {}; }
    static auto final_suspend() noexcept
    {
      struct final_awaiter : std::suspend_always {
        static std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept
        {
          return h.promise().continuation;
        }
      };
      return final_awaiter{};
    }
    gen_task get_return_object() noexcept { return gen_task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
    void return_value(int v) noexcept { value = v; }
    void return_value(stopped_t) noexcept { stopped = true; }
    [[noreturn]] static void unhandled_exception() noexcept { std::abort(); }

    auto await_transform(stop_check_t) const noexcept
    {
      struct ready {
        bool stop;
        static constexpr bool await_ready() noexcept { return true; }
        static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
        [[nodiscard]] constexpr bool await_resume() const noexcept { return stop; }
      };
      return ready{token.stop_requested()};
    }
    template<typename A>
    A&& await_transform(A&& a) const noexcept
    {
      return std::forward<A>(a);
    }
  };

  struct result {
    bool stopped;
    int value;
  };

  gen_task(gen_task&& other) noexcept : h_(std::exchange(other.h_, nullptr)) {}
  ~gen_task()
  {
    if (h_) h_.destroy();
  }

  auto operator co_await() && noexcept
  {
    struct awaiter {
      std::coroutine_handle<promise_type> child;
      static constexpr bool await_ready() noexcept { return false; }
      std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> caller) const noexcept
      {
        child.promise().continuation = caller;
        child.promise().token = caller.promise().token;
        return child;
      }
      [[nodiscard]] result await_resume() const noexcept { return {child.promise().stopped, child.promise().value}; }
    };
    return awaiter{h_};
  }

  [[nodiscard]] result run_inline(mp_coro::inplace_stop_token token) &&
  {
    h_.promise().token = token;
    h_.resume();
    return {h_.promise().stopped, h_.promise().value};
  }

private:
  std::coroutine_handle<promise_type> h_;
  explicit gen_task(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}
};

[[gnu::noinline]] gen_task generated_chain(int d)
{
  if (d == 0) {
    if (co_await stop_check) co_return stopped;
    co_return 1;
  }
  const gen_task::result r = co_await generated_chain(d - 1);
  if (r.stopped) co_return stopped;  // the check the compiler would generate after the resumption
  co_return 1 + r.value;
}

int run_generated(int d)
{
  const auto r = generated_chain(d).run_inline(cancel ? stopped_source.get_token() : live_source.get_token());
  return r.stopped ? -1 : r.value;
}

// ---- std::execution::task (stdexec) ----

#ifdef MP_CORO_BENCH_STDEXEC
// without scheduler affinity, as `mp_coro::task`
struct no_affinity_env {
  using start_scheduler_type = stdexec::inline_scheduler;
};

[[gnu::noinline]] stdexec::task<int, no_affinity_env> stdexec_chain(int d)
{
  if (d == 0) {
    if (cancel) co_await stdexec::just_stopped();
    co_return 1;
  }
  co_return 1 + co_await stdexec_chain(d - 1);
}

int run_stdexec(int d)
{
  const auto r = stdexec::sync_wait(stdexec_chain(d));
  return r ? std::get<0>(*r) : -1;
}
#endif

}  // namespace

int main()
{
  stopped_source.request_stop();
  const std::vector<int> depths{1, 4, 16, 64};

  std::puts("D. cancellation against today's mechanisms: ns per chain, cancelled (completed with a value)");
  std::printf(
    "depth | exception | error_code (Capy) | std::execution::task (stdexec) | mp_coro::task (%s) | as generated | "
    "variant A (rejected)\n",
    stopped_mode);
  for (const int d : depths) {
    const int runs = std::max(1000, 200'000 / (d + 1));
    struct variant {
      int (*run)(int);
    };
    std::vector<variant> variants{{run_throwing}, {run_ec}};
#ifdef MP_CORO_BENCH_STDEXEC
    variants.push_back({run_stdexec});
#else
    variants.push_back({nullptr});
#endif
    variants.push_back({run_target});
    variants.push_back({run_generated});
    variants.push_back({run_stopped});

    std::printf("%5d", d);
    for (const auto& v : variants) {
      if (!v.run) {
        std::printf(" | n/a ns (n/a ns)");
        continue;
      }
      cancel = true;
      CHECK(v.run(d) == -1);
      const double c = best_ns_per_run(runs, [&] { sink += v.run(d); });
      cancel = false;
      CHECK(v.run(d) == d + 1);
      const double n = best_ns_per_run(runs, [&] { sink += v.run(d); });
      std::printf(" | %.1f ns (%.1f ns)", c, n);
    }
    std::puts("");
  }
  std::printf("\n(sink %d)\n", sink);
}
