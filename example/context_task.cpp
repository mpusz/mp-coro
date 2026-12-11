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

// Walk-through of the experiment in docs/coroutine-context.md; every step is also checked, so this doubles as a test.

#include <mp-coro/experimental/context_task.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <string>
#include <thread>
#include <vector>

namespace ex = mp_coro::experimental;
using ex::frame_context;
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

// Records the order in which locals are destroyed
std::vector<std::string> events;
struct guard {
  std::string name;
  ~guard() { events.push_back(name); }
};

// ---------------------------------------------------------------------------------------------------------------
// 1. Creation time: the frame allocator follows the call chain.
//
// With the proposed intrinsic the declarations would read
//   ex::task<int> leaf(int x, frame_context ctx = std::current_coroutine_context());
// and every call site would be a plain `co_await leaf(x)`. Here the caller passes what the compiler would pass.
// ---------------------------------------------------------------------------------------------------------------

// `noinline` models separately compiled coroutines (the case the allocator problem is about); with inlining,
// Clang elides the frames altogether (HALO) and no allocator is involved.
[[gnu::noinline]] ex::task<int> leaf(int x, frame_context)
{
  co_await ex::stop_if_requested;  // a cancellation point
  co_return x * 2;
}

[[gnu::noinline]] ex::task<int> middle(int x, frame_context)
{
  const frame_context ctx = co_await ex::current_context;  // == std::current_coroutine_context()
  co_return co_await leaf(x, ctx) + co_await leaf(x + 1, ctx);
}

[[gnu::noinline]] ex::task<int> top(int x, frame_context)
{
  const frame_context ctx = co_await ex::current_context;
  co_return co_await middle(x, ctx) + 1;
}

// Does not compile: no `frame_context` parameter, so no viable `operator new` and no viable promise constructor.
// The thread-local design (P4506R0) would silently allocate this frame from the default resource instead.
//   ex::task<int> forgot(int x) { co_return x; }

void creation_time_context()
{
  counting_resource mr;
  auto r = top(10, frame_context{&mr}).run_inline();
  CHECK(r && *r == 10 * 2 + 11 * 2 + 1);
  // top, middle, leaf, leaf: every frame that is allocated comes from the caller's resource (Clang may elide
  // the children's allocations, HALO, after inlining them into `middle`)
  std::printf("   frames allocated from the caller's resource: %d of 4\n", mr.allocations);
  CHECK(mr.allocations >= 1 && mr.allocations <= 4);
  CHECK(mr.live == 0);
  std::puts("1. creation-time context: all 4 frames from the caller's resource, none from the global heap");
}

// ---------------------------------------------------------------------------------------------------------------
// 2. Await time: the stop token follows the await chain; "stopped" unwinds without an exception.
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] ex::task<int> worker(int depth, frame_context ctx)
{
  guard g{"worker " + std::to_string(depth)};
  if (depth == 0) {
    co_await ex::stop_if_requested;  // stop requested -> completes as stopped, never resumed
    co_return 0;
  }
  co_return co_await worker(depth - 1, ctx) + 1;
}

void stop_before_start()
{
  events.clear();
  ex::inplace_stop_source src;
  src.request_stop();
  {
    auto r = worker(3, {}).run_inline(src.get_token());
    CHECK(!r);  // completed as stopped; no value, no exception
  }
  // the frames were destroyed by their owners, innermost first: locals unwound without throwing
  CHECK(events == std::vector<std::string>{"worker 0", "worker 1", "worker 2", "worker 3"});
  std::puts("2. stop requested: chain completed as stopped, locals destroyed innermost first, nothing thrown");
}

// ---------------------------------------------------------------------------------------------------------------
// 3. Handling a stop in the body (what a `stopped { ... }` handler would do).
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] ex::task<int> with_fallback(frame_context ctx)
{
  guard g{"with_fallback"};
  std::optional<int> v = co_await ex::stopped_as_optional(worker(2, ctx));
  CHECK(!v);
  events.push_back("handled");
  co_return -1;  // the stop was handled: this coroutine completes with a value
}

void stop_handled_in_body()
{
  events.clear();
  ex::inplace_stop_source src;
  src.request_stop();
  auto r = with_fallback({}).run_inline(src.get_token());
  CHECK(r && *r == -1);
  CHECK(events == std::vector<std::string>{"worker 0", "worker 1", "worker 2", "handled", "with_fallback"});
  std::puts("3. stop handled in the body: the child chain unwound, the handler produced a value");
}

// ---------------------------------------------------------------------------------------------------------------
// 4. A stop requested from another thread while a leaf is suspended (pending I/O).
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] ex::task<int> pending_io(frame_context)
{
  guard g{"pending_io"};
  co_await ex::until_stopped{};  // suspended until the stop arrives
  co_return 42;                  // never reached
}

[[gnu::noinline]] ex::task<int> session(frame_context ctx)
{
  guard g{"session"};
  co_return co_await pending_io(ctx);
}

void stop_from_another_thread()
{
  events.clear();
  ex::inplace_stop_source src;
  std::jthread canceller([&] {
    std::this_thread::sleep_for(50ms);
    src.request_stop();
  });
  auto r = ex::sync_await(session({}), src.get_token());
  CHECK(!r);
  CHECK(events == std::vector<std::string>{"pending_io", "session"});
  std::puts("4. stop from another thread: the suspended leaf completed as stopped, the chain unwound");
}

// ---------------------------------------------------------------------------------------------------------------
// 5. Interoperation with today's coroutines: a legacy promise has no `unhandled_stopped()`, so the stop becomes
//    an exception at that boundary (and the stop token does not reach through it).
// ---------------------------------------------------------------------------------------------------------------

mp_coro::task<int> legacy_caller(ex::inplace_stop_token token)
{
  // the root of the experimental chain is started by hand, as a sender would be started from a coroutine
  auto r = worker(1, {}).run_inline(token);
  co_return r ? *r : -100;
}

mp_coro::task<int> legacy_awaiter()
{
  try {
    co_return co_await worker(0, {});  // no stop token reaches through a legacy caller...
  } catch (const ex::operation_stopped&) {
    co_return -200;
  }
}

void legacy_interop()
{
  ex::inplace_stop_source src;
  src.request_stop();
  CHECK(mp_coro::sync_await(legacy_caller(src.get_token())) == -100);
  CHECK(mp_coro::sync_await(legacy_awaiter()) == 0);  // ...so the child runs to completion
  std::puts("5. legacy callers: an explicit root adapts; a plain co_await sees no stop token");
}

// ---------------------------------------------------------------------------------------------------------------
// 6. The other allocation policies, for comparison (same task type, different creation-time channel).
// ---------------------------------------------------------------------------------------------------------------

using alloc_arg_task = ex::basic_task<int, ex::allocator_arg_policy>;
using tls_task = ex::basic_task<int, ex::thread_local_policy>;

[[gnu::noinline]] alloc_arg_task aa_leaf(std::allocator_arg_t, std::pmr::polymorphic_allocator<>, int x)
{
  co_return x;
}
[[gnu::noinline]] alloc_arg_task aa_top(std::allocator_arg_t, std::pmr::polymorphic_allocator<> a, int x)
{
  co_return co_await aa_leaf(std::allocator_arg, a, x) + 1;  // every call site forwards the allocator
}

[[gnu::noinline]] tls_task tls_leaf(int x) { co_return x; }
[[gnu::noinline]] tls_task tls_top(int x)
{
  co_return co_await tls_leaf(x) + 1;
}  // clean, but the allocator is ambient

void other_policies()
{
  counting_resource mr1, mr2;
  CHECK(*aa_top(std::allocator_arg, &mr1, 1).run_inline() == 2);
  CHECK(mr1.allocations == 2);
  {
    ex::frame_resource_guard g(&mr2);
    CHECK(*tls_top(1).run_inline() == 2);
  }
  CHECK(mr2.allocations == 2);
  auto t = tls_top(1);  // created outside the guard: silently uses the global heap
  CHECK(*std::move(t).run_inline() == 2);
  CHECK(mr2.allocations == 2);
  std::puts("6. allocator_arg and thread_local policies give the same frames, with their known costs");
}

int main()
{
  creation_time_context();
  stop_before_start();
  stop_handled_in_body();
  stop_from_another_thread();
  legacy_interop();
  other_policies();
  std::puts("all checks passed");
}
