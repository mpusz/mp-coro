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


// The caller context and the stopped completion, written the way the proposal would have them written. Needs a
// compiler with the language rules: the Clang prototype spells the proposed `std::current_coroutine_context()` as
// `__builtin_current_coroutine_context()`. Every step is checked, so this doubles as a test.

#include <mp-coro/frame_context.h>
#include <mp-coro/inplace_stop_token.h>
#include <mp-coro/stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <mp-coro/when_all.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using mp_coro::frame_context;
using mp_coro::task;
using namespace std::chrono_literals;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

// A memory resource that counts what it serves
class counting_resource : public std::pmr::memory_resource {
  std::pmr::memory_resource* upstream_ = std::pmr::new_delete_resource();
public:
  int allocations = 0, live = 0;
private:
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    ++allocations;
    ++live;
    return upstream_->allocate(n, a);
  }
  void do_deallocate(void* p, std::size_t n, std::size_t a) override
  {
    --live;
    upstream_->deallocate(p, n, a);
  }
  bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

// Records the order in which locals are destroyed (from any thread)
std::vector<std::string> events;
std::mutex events_mutex;
struct guard {
  std::string name;
  ~guard()
  {
    const std::scoped_lock lock(events_mutex);
    events.push_back(name);
  }
};

// ---------------------------------------------------------------------------------------------------------------
// 1. Creation time: the frame allocator follows the call chain, and no call site names it.
// ---------------------------------------------------------------------------------------------------------------

// `noinline` models separately compiled coroutines (the case the allocator problem is about); with inlining,
// Clang elides the frames altogether (HALO) and no allocator is involved.
[[gnu::noinline]] task<int> leaf(int x, frame_context = __builtin_current_coroutine_context())
{
  co_await mp_coro::stop_if_requested;  // a cancellation point
  co_return x * 2;
}

[[gnu::noinline]] task<int> middle(int x, frame_context = __builtin_current_coroutine_context())
{
  co_return co_await leaf(x) + co_await leaf(x + 1);  // the compiler passes this coroutine's context
}

// A plain function that returns a task is not a coroutine: it takes the context and passes it on. Its default
// argument is evaluated in the coroutine that calls it.
task<int> middle_twice(int x, frame_context ctx = __builtin_current_coroutine_context()) { return middle(2 * x, ctx); }

[[gnu::noinline]] task<int> top(int x, frame_context = __builtin_current_coroutine_context())
{
  co_return co_await middle(x) + co_await middle_twice(x) + 1;
}

// Does not compile: a plain function has no coroutine context to give.
//   task<int> wrapper(int x) { return middle(x); }
//   error: '__builtin_current_coroutine_context()' used in 'wrapper', which is not a coroutine
//
// Compiles, and allocates with `operator new`: a coroutine without a `frame_context` parameter.
//   task<int> plain(int x) { co_return x; }

void creation_time_context()
{
  counting_resource mr;
  // the root names the context once
  const std::optional<int> r = mp_coro::sync_await(top(10, frame_context{&mr}));
  CHECK(r && *r == (10 * 2 + 11 * 2) + (20 * 2 + 21 * 2) + 1);
  // top, 2 x middle, 4 x leaf: every frame comes from the root's resource
  CHECK(mr.allocations == 7);
  CHECK(mr.live == 0);
  std::puts("1. creation-time context: all 7 frames from the caller's resource, no call site names it");
}

// ---------------------------------------------------------------------------------------------------------------
// 2. Await time: the stop token follows the await chain; "stopped" unwinds without an exception.
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] task<int> worker(int depth, frame_context = __builtin_current_coroutine_context())
{
  guard g{"worker " + std::to_string(depth)};
  if (depth == 0) {
    co_await mp_coro::stop_if_requested;  // stop requested: this coroutine leaves every scope, then return_stopped()
    co_return 0;
  }
  co_return co_await worker(depth - 1) + 1;  // a stopped child stops this coroutine too
}

void stop_before_start()
{
  events.clear();
  mp_coro::inplace_stop_source src;
  src.request_stop();
  const std::optional<int> r = mp_coro::sync_await(worker(3, frame_context{}), src.get_token());
  CHECK(!r);  // completed as stopped: no value, no exception
  // each level unwound itself when it was resumed, innermost first
  CHECK(events == std::vector<std::string>{"worker 0", "worker 1", "worker 2", "worker 3"});
  std::puts("2. stop requested: the chain completed as stopped, locals destroyed innermost first, nothing thrown");
}

// ---------------------------------------------------------------------------------------------------------------
// 3. Handling a stop in the body (what a `stopped { ... }` handler would do).
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] task<int> with_fallback(frame_context = __builtin_current_coroutine_context())
{
  guard g{"with_fallback"};
  try {
    const std::optional<int> v = co_await mp_coro::stopped_as_optional(worker(2));
    CHECK(!v);
    events.push_back("handled");
  } catch (...) {
    events.push_back("catch (...)");  // never: a stop is not an exception
  }
  co_return -1;  // the stop was handled: this coroutine completes with a value
}

void stop_handled_in_body()
{
  events.clear();
  mp_coro::inplace_stop_source src;
  src.request_stop();
  const std::optional<int> r = mp_coro::sync_await(with_fallback(frame_context{}), src.get_token());
  CHECK(r && *r == -1);
  CHECK(events == std::vector<std::string>{"worker 0", "worker 1", "worker 2", "handled", "with_fallback"});
  std::puts("3. stop handled in the body: the child chain unwound, the handler produced a value");
}

// ---------------------------------------------------------------------------------------------------------------
// 4. A stop requested from another thread while a leaf is suspended (pending I/O).
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] task<int> pending_io(frame_context = __builtin_current_coroutine_context())
{
  guard g{"pending_io"};
  co_await mp_coro::until_stopped{};  // suspended until the stop arrives
  co_return 42;                       // never reached
}

[[gnu::noinline]] task<int> session(frame_context = __builtin_current_coroutine_context())
{
  guard g{"session"};
  co_return co_await pending_io();
}

void stop_from_another_thread()
{
  events.clear();
  mp_coro::inplace_stop_source src;
  std::jthread canceller([&] {
    std::this_thread::sleep_for(50ms);
    src.request_stop();
  });
  const std::optional<int> r = mp_coro::sync_await(session(frame_context{}), src.get_token());
  CHECK(!r);
  CHECK(events == std::vector<std::string>{"pending_io", "session"});
  std::puts("4. stop from another thread: the suspended leaf resumed and the chain unwound on that thread");
}

// ---------------------------------------------------------------------------------------------------------------
// 5. A group: one operation that fails or stops asks the others to stop (as `std::execution::when_all` does).
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] task<int> fails(frame_context = __builtin_current_coroutine_context())
{
  throw std::runtime_error("no connection");
  co_return 0;
}

[[gnu::noinline]] task<int> first_of_two(frame_context = __builtin_current_coroutine_context())
{
  // `pending_io()` waits for a stop that nobody outside requests: the failure of `fails()` requests it
  const auto [a, b] = co_await mp_coro::when_all(pending_io(), fails());
  co_return a + b;  // never reached
}

void group_stops_the_siblings()
{
  events.clear();
  try {
    (void)mp_coro::sync_await(first_of_two(frame_context{}));
    CHECK(false);
  } catch (const std::runtime_error& ex) {
    CHECK(std::string(ex.what()) == "no connection");  // the error wins over the stop of the sibling
  }
  CHECK(events == std::vector<std::string>{"pending_io"});
  std::puts("5. a group: the failure stopped the sibling, and the error was reported");
}

int main()
{
  creation_time_context();
  stop_before_start();
  stop_handled_in_body();
  stop_from_another_thread();
  group_stops_the_siblings();
  std::puts("all checks passed");
}
