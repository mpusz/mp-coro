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

// The caller context and the stopped completion of `mp_coro::task`, `sync_await`, `when_all` and `spawn`.
// Built twice when the compiler implements the language rules: as is, and with the library's emulation forced
// (`MP_CORO_LANG_...=0`); with other compilers only the emulation is built.

#include <mp-coro/env.h>
#include <mp-coro/frame_context.h>
#include <mp-coro/spawn.h>
#include <mp-coro/stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <mp-coro/when_all.h>
#include <mp-coro/when_any.h>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using mp_coro::frame_context;
using mp_coro::inplace_stop_source;
using mp_coro::task;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

// The same tests in both modes. With the language rule the caller context is a default argument; without it the
// caller passes it explicitly, which is what the compiler generates.
#if MP_CORO_LANG_COROUTINE_CONTEXT
#define CALLER_CONTEXT_AS(name) [[maybe_unused]] frame_context name = mp_coro::current_coroutine_context()
#define WITH_CONTEXT(...) (__VA_ARGS__)
#else
#define CALLER_CONTEXT_AS(name) [[maybe_unused]] frame_context name
#define WITH_CONTEXT(...) (__VA_ARGS__ __VA_OPT__(, ) co_await mp_coro::current_context)
#endif
#define CALLER_CONTEXT CALLER_CONTEXT_AS(ctx)

namespace {

// Coroutines of one test may unwind on different threads at the same time (a stop from another thread).
std::vector<std::string> events;
std::mutex events_mutex;

void record(std::string event)
{
  const std::scoped_lock lock(events_mutex);
  events.push_back(std::move(event));
}

struct trace {
  std::string name;
  explicit trace(std::string n) : name(std::move(n)) {}
  trace(trace&&) = delete;
  ~trace() { record("~" + name); }
};

class counting_resource : public std::pmr::memory_resource {
public:
  int allocations = 0, live = 0;
private:
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    ++allocations;
    ++live;
    return std::pmr::new_delete_resource()->allocate(n, a);
  }
  void do_deallocate(void* p, std::size_t n, std::size_t a) override
  {
    --live;
    std::pmr::new_delete_resource()->deallocate(p, n, a);
  }
  [[nodiscard]] bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

// ---- the caller context ----

// `noinline` keeps every frame on the heap: with inlining Clang elides them (HALO), which is right but leaves
// nothing to count.
[[gnu::noinline]] task<int> leaf(CALLER_CONTEXT)
{
  trace t("leaf");
  co_await mp_coro::stop_if_requested;
  record("leaf after stop_if_requested");
  co_return ctx.resource != nullptr ? 1 : 100;
}

#if MP_CORO_LANG_COROUTINE_CONTEXT
// Only a potentially evaluated use needs an enclosing coroutine: generic code may ask about a call anywhere.
static_assert(std::is_same_v<decltype(leaf()), task<int>>);
static_assert(requires { leaf(); });

// A default member initializer is checked where it is used: aggregate initialization in a coroutine takes its context.
struct remembers_the_context {
  frame_context ctx = mp_coro::current_coroutine_context();
};

task<bool> an_aggregate_remembers(CALLER_CONTEXT)
{
  const remembers_the_context r{};
  co_return r.ctx.resource == ctx.resource;
}

void a_default_member_initializer_takes_the_context_of_the_coroutine()
{
  counting_resource mr;
  CHECK(mp_coro::sync_await(an_aggregate_remembers(frame_context{&mr})));
}
#endif

[[gnu::noinline]] task<int> middle(CALLER_CONTEXT)
{
  trace t("middle");
  const int v = co_await leaf WITH_CONTEXT();
  record("middle after leaf");
  co_return v + 1;
}

// a plain function that returns a task: it takes the context and passes it on
task<int> middle_wrapper(CALLER_CONTEXT) { return middle(ctx); }

[[gnu::noinline]] task<int> top(CALLER_CONTEXT)
{
  trace t("top");
  const int v = co_await middle_wrapper WITH_CONTEXT();
  record("top after middle");
  co_return v + 1;
}

void every_frame_comes_from_the_root_context()
{
  events.clear();
  counting_resource mr;
  CHECK(mp_coro::sync_await(top(frame_context{&mr})) == 3);
  CHECK(mr.allocations == 3);  // top, middle, leaf (the wrapper is not a coroutine)
  CHECK(mr.live == 0);
}

void an_empty_context_allocates_with_operator_new() { CHECK(mp_coro::sync_await(top(frame_context{})) == 102); }

// A task coroutine without a `frame_context` parameter is ill-formed, so a context is never dropped halfway down:
//   task<int> no_context_parameter() { co_return co_await leaf(frame_context{}); }  // static_assert fails

// A coroutine lambda gets the context like any coroutine: its default argument is evaluated in the caller.
[[gnu::noinline]] task<int> calls_a_lambda(CALLER_CONTEXT)
{
  auto lambda = [](int x, CALLER_CONTEXT_AS(lambda_ctx)) -> task<int> {
    co_await mp_coro::stop_if_requested;
    co_return lambda_ctx.resource != nullptr ? x : -x;
  };
  co_return co_await lambda WITH_CONTEXT(7);
}

void a_coroutine_lambda_gets_the_context()
{
  counting_resource mr;
  CHECK(mp_coro::sync_await(calls_a_lambda(frame_context{&mr})) == 7);
  CHECK(mr.allocations >= 1 && mr.allocations <= 2);  // the lambda's frame may be elided into the caller's
  CHECK(mr.live == 0);
}

// ---- the stopped completion ----

void sync_await_returns_an_optional_for_what_may_stop()
{
  static_assert(std::is_same_v<decltype(mp_coro::sync_await(top(frame_context{}))), std::optional<int>>);
  static_assert(std::is_same_v<decltype(mp_coro::sync_await(std::suspend_never{})), void>);
}

void stop_unwinds_every_level_innermost_first_before_the_root_returns()
{
  events.clear();
  inplace_stop_source src;
  src.request_stop();
  CHECK(!mp_coro::sync_await(top(frame_context{}), src.get_token()));
  // no level ran the code after its await
  CHECK((events == std::vector<std::string>{"~leaf", "~middle", "~top"}));
}

task<int> handles_the_stop(CALLER_CONTEXT)
{
  trace t("handler");
  const auto r = co_await mp_coro::stopped_as_optional(middle WITH_CONTEXT());
  record(r ? "handler: value" : "handler: stopped");
  co_return r ? *r : -1;
}

void a_stop_can_be_handled_around_one_await()
{
  events.clear();
  inplace_stop_source src;
  src.request_stop();
  CHECK(mp_coro::sync_await(handles_the_stop(frame_context{}), src.get_token()) == -1);
  CHECK((events == std::vector<std::string>{"~leaf", "~middle", "handler: stopped", "~handler"}));
}

// WORKAROUND(GCC 16): with a `co_await` among the initializers of a braced initialization, GCC evaluates the later
// initializers before the await completes (the left-to-right order of [dcl.init.list] is lost), and here frees a
// frame twice. Reproduced without mp_coro (an `await_resume` that throws).
#if !defined(__GNUC__) || defined(__clang__)
#define MP_CORO_TEST_BRACED_INIT_AWAIT 1
#endif

#if MP_CORO_TEST_BRACED_INIT_AWAIT

// A stop in the middle of a full-expression: the temporaries already made, and the subobjects of an aggregate already
// initialized, are destroyed once, as for an exception, and nothing after the await is evaluated. Braced
// initialization fixes the order of evaluation (left to right), which a function call would leave unspecified.
struct pair_of_traces {
  trace first;
  int value;
  trace second;
};

struct uses_temporaries {
  int value;
  uses_temporaries(const trace&, int v, const trace&) : value(v) {}
};

task<int> one_unless_stopped(CALLER_CONTEXT)
{
  co_await mp_coro::stop_if_requested;
  co_return 1;
}

task<int> stops_between_temporaries(CALLER_CONTEXT)
{
  co_return uses_temporaries{trace("temporary 1"), co_await one_unless_stopped WITH_CONTEXT(), trace("temporary 2")}
    .value;
}

task<int> stops_inside_an_aggregate(CALLER_CONTEXT)
{
  const pair_of_traces p{trace("subobject 1"), co_await one_unless_stopped WITH_CONTEXT(), trace("subobject 2")};
  co_return p.value;
}

task<int> stops_inside_a_nested_expression(CALLER_CONTEXT)
{
  co_return uses_temporaries{trace("outer"), (trace("inner"), co_await one_unless_stopped WITH_CONTEXT()),
                             trace("never")}
    .value;
}

void a_stop_inside_a_full_expression_destroys_what_it_made()
{
  inplace_stop_source src;
  src.request_stop();
  events.clear();
  CHECK(!mp_coro::sync_await(stops_between_temporaries(frame_context{}), src.get_token()));
  CHECK((events == std::vector<std::string>{"~temporary 1"}));
  events.clear();
  CHECK(!mp_coro::sync_await(stops_inside_an_aggregate(frame_context{}), src.get_token()));
  CHECK((events == std::vector<std::string>{"~subobject 1"}));
  events.clear();
  CHECK(!mp_coro::sync_await(stops_inside_a_nested_expression(frame_context{}), src.get_token()));
  CHECK((events == std::vector<std::string>{"~inner", "~outer"}));
}

#endif  // MP_CORO_TEST_BRACED_INIT_AWAIT

// an immovable leaf that is its own awaiter, as an I/O leaf that registers a stop callback usually is
task<int> handles_the_stop_of_an_immovable_leaf(CALLER_CONTEXT)
{
  const auto r = co_await mp_coro::stopped_as_optional(mp_coro::until_stopped{});
  co_return r ? 1 : -1;
}

void an_immovable_awaiter_can_be_handled_around_one_await()
{
  inplace_stop_source src;
  src.request_stop();
  CHECK(mp_coro::sync_await(handles_the_stop_of_an_immovable_leaf(frame_context{}), src.get_token()) == -1);
}

task<int> throws(CALLER_CONTEXT)
{
  trace t("thrower");
  co_await mp_coro::stop_if_requested;
  throw std::runtime_error("boom");
}

task<int> awaits_thrower(CALLER_CONTEXT) { co_return co_await throws WITH_CONTEXT(); }

void exceptions_still_travel_as_exceptions()
{
  bool caught = false;
  try {
    (void)mp_coro::sync_await(awaits_thrower(frame_context{}));
  } catch (const std::runtime_error&) {
    caught = true;
  }
  CHECK(caught);
}

task<int> waits_for_stop(CALLER_CONTEXT)
{
  trace t("waiter");
  co_await mp_coro::until_stopped{};
  record("waiter after await");  // never reached
  co_return 0;
}

task<int> awaits_waiter(CALLER_CONTEXT) { co_return co_await waits_for_stop WITH_CONTEXT(); }

void a_stop_from_another_thread_resumes_and_unwinds_there()
{
  for (int i = 0; i < 200; ++i) {
    inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    const auto r = mp_coro::sync_await(awaits_waiter(frame_context{}), src.get_token());
    stopper.join();
    CHECK(!r);
  }
}

void a_stop_requested_before_the_leaf_suspends()
{
  inplace_stop_source src;
  src.request_stop();
  CHECK(!mp_coro::sync_await(awaits_waiter(frame_context{}), src.get_token()));
}

// a leaf that reports "stopped" without a stop token
struct stopped_now {
  static constexpr bool await_ready() noexcept { return true; }
  static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
  static constexpr bool await_stopped() noexcept { return true; }
  static constexpr void await_resume() noexcept {}
};

// a leaf that declares statically that it never stops: no check, no `return_stopped()` needed
struct never_stops {
  static constexpr bool await_ready() noexcept { return true; }
  static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
  static constexpr bool await_stopped() noexcept { return false; }
  static constexpr int await_resume() noexcept { return 3; }
};
static_assert(mp_coro::may_stop<stopped_now>);
static_assert(!mp_coro::may_stop<never_stops>);
static_assert(!mp_coro::may_stop<std::suspend_always>);
// a group may stop only when one of its operations may
static_assert(mp_coro::may_stop<decltype(mp_coro::when_all(std::suspend_never{}, stopped_now{}))>);
static_assert(!mp_coro::may_stop<decltype(mp_coro::when_all(never_stops{}, never_stops{}))>);
static_assert(mp_coro::may_stop<decltype(mp_coro::when_all(std::declval<std::vector<task<void>>&>()))>);
// A task moved into a group is started without a coroutine around it; any other awaitable gets one.
static_assert(std::same_as<decltype(mp_coro::detail::make_synchronized_task<mp_coro::detail::when_all_sync>(
                             std::declval<task<int>>())),
                           mp_coro::detail::connected_task<mp_coro::detail::when_all_sync, int>>);
static_assert(
  mp_coro::specialization_of<
    decltype(mp_coro::detail::make_synchronized_task<mp_coro::detail::when_all_sync>(std::declval<task<int>&>())),
    mp_coro::detail::synchronized_task>);
static_assert(mp_coro::may_stop<decltype(mp_coro::when_all(std::declval<std::vector<task<int>>>()))>);
static_assert(mp_coro::may_stop<decltype(mp_coro::when_all(std::declval<std::vector<task<int>>&>()))>);
// the same answers in a coroutine with a promise, after its `await_transform` (in the emulation it wraps an awaiter
// that may stop)
using task_promise = task<int>::promise_type;
static_assert(mp_coro::may_stop<stopped_now, task_promise>);
static_assert(!mp_coro::may_stop<never_stops, task_promise>);
static_assert(!mp_coro::may_stop<std::suspend_always, task_promise>);
static_assert(mp_coro::may_stop<task<int>, task_promise>);
// `stop_if_requested` has an `await_transform` of its own in the library's promises: it is awaitable only there
static_assert(mp_coro::may_stop<mp_coro::stop_if_requested_t, task_promise>);
static_assert(!mp_coro::may_stop<mp_coro::stop_if_requested_t>);

task<int> stops_by_itself(CALLER_CONTEXT)
{
  trace t("self-stopping");
  co_await stopped_now{};
  co_return co_await never_stops{};
}

void a_chain_may_stop_without_a_stop_token()
{
  events.clear();
  CHECK(!mp_coro::sync_await(stops_by_itself(frame_context{})));
  CHECK((events == std::vector<std::string>{"~self-stopping"}));
}

task<int> catch_all_and_the_stop(CALLER_CONTEXT)
{
  trace t("catcher");
  try {
    co_await mp_coro::stop_if_requested;
  } catch (...) {
    record("catch (...) entered");
    co_return 5;
  }
  co_return 0;
}

void catch_all_and_the_stop_in_each_mode()
{
  events.clear();
  inplace_stop_source src;
  src.request_stop();
  // in both modes the task completes as stopped
  CHECK(!mp_coro::sync_await(catch_all_and_the_stop(frame_context{}), src.get_token()));
#if MP_CORO_LANG_AWAIT_STOPPED
  CHECK((events == std::vector<std::string>{"~catcher"}));  // no handler sees the stop
#else
  // WORKAROUND(no compiler support): the emulated stop is an exception, so `catch (...)` is entered
  CHECK((events == std::vector<std::string>{"catch (...) entered", "~catcher"}));
#endif
}

// A `catch (...)` that swallowed the emulated stop, then a real failure: the failure is not lost.
task<int> catch_all_then_fail(CALLER_CONTEXT)
{
  try {
    co_await mp_coro::stop_if_requested;
  } catch (...) {
    throw std::runtime_error("failed after the stop");
  }
  co_return 0;
}

void a_failure_after_a_swallowed_stop_is_not_lost()
{
  inplace_stop_source src;
  src.request_stop();
#if MP_CORO_LANG_AWAIT_STOPPED
  CHECK(!mp_coro::sync_await(catch_all_then_fail(frame_context{}), src.get_token()));  // no handler sees the stop
#else
  // WORKAROUND(no compiler support): the handler sees the emulated stop, and what it throws is reported
  bool thrown = false;
  try {
    (void)mp_coro::sync_await(catch_all_then_fail(frame_context{}), src.get_token());
  } catch (const std::runtime_error&) {
    thrown = true;
  }
  CHECK(thrown);
#endif
}

// ---- when_all ----

task<int> fails(CALLER_CONTEXT)
{
  co_await std::suspend_never{};
  throw std::runtime_error("sibling failed");
}

void when_all_a_failure_stops_the_siblings()
{
  events.clear();
  bool caught = false;
  try {
    (void)mp_coro::sync_await(mp_coro::when_all(waits_for_stop(frame_context{}), fails(frame_context{})));
  } catch (const std::runtime_error&) {
    caught = true;
  }
  CHECK(caught);
  CHECK((events == std::vector<std::string>{"~waiter"}));
}

// resumes the awaiting coroutine on another thread, later; it cannot be stopped
struct resume_later {
  static bool await_ready() noexcept { return false; }
  static void await_suspend(std::coroutine_handle<> h)
  {
    std::thread([h] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      h.resume();
    }).detach();
  }
  static void await_resume() noexcept {}
};

task<int> fails_later(CALLER_CONTEXT)
{
  co_await resume_later{};
  throw std::logic_error("failed later");
}

void when_all_rethrows_the_exception_that_arrived_first()
{
  bool runtime_error_caught = false;
  try {
    // the first argument fails last
    (void)mp_coro::sync_await(mp_coro::when_all(fails_later(frame_context{}), fails(frame_context{})));
  } catch (const std::runtime_error&) {
    runtime_error_caught = true;
  } catch (const std::logic_error&) {
  }
  CHECK(runtime_error_caught);
}

void when_all_a_stopped_child_stops_the_siblings_and_the_group()
{
  events.clear();
  CHECK(!mp_coro::sync_await(mp_coro::when_all(waits_for_stop(frame_context{}), stops_by_itself(frame_context{}))));
  CHECK(events.size() == 2);
}

void when_all_the_awaiting_coroutine_stop_token_reaches_every_child()
{
  for (int i = 0; i < 100; ++i) {
    inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    CHECK(!mp_coro::sync_await(mp_coro::when_all(waits_for_stop(frame_context{}), awaits_waiter(frame_context{})),
                               src.get_token()));
    stopper.join();
  }
}

void when_all_completes_with_values()
{
  const auto r = mp_coro::sync_await(mp_coro::when_all(top(frame_context{}), top(frame_context{})));
  CHECK(r && std::get<0>(*r) == 102 && std::get<1>(*r) == 102);
}

// ---- when_any ----

task<int> value_of(int v, CALLER_CONTEXT) { co_return v; }

void when_any_the_first_value_wins_and_stops_the_others()
{
  events.clear();
  const std::optional<int> r = mp_coro::sync_await(
    mp_coro::when_any(waits_for_stop(frame_context{}), value_of(7, frame_context{}), awaits_waiter(frame_context{})));
  CHECK(r && *r == 7);
  CHECK(events.size() == 2);  // both waiters were stopped and unwound
}

void when_any_the_first_exception_wins()
{
  bool caught = false;
  try {
    (void)mp_coro::sync_await(mp_coro::when_any(waits_for_stop(frame_context{}), fails(frame_context{})));
  } catch (const std::runtime_error&) {
    caught = true;
  }
  CHECK(caught);
}

void when_any_a_stop_that_comes_first_wins()
{
  CHECK(!mp_coro::sync_await(mp_coro::when_any(stops_by_itself(frame_context{}), waits_for_stop(frame_context{}))));
}

void when_any_the_awaiting_coroutine_stop_token_stops_the_group()
{
  for (int i = 0; i < 100; ++i) {
    inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    CHECK(!mp_coro::sync_await(mp_coro::when_any(waits_for_stop(frame_context{}), awaits_waiter(frame_context{})),
                               src.get_token()));
    stopper.join();
  }
}

void when_any_of_a_range()
{
  std::vector<task<int>> v;
  v.push_back(waits_for_stop(frame_context{}));
  v.push_back(value_of(3, frame_context{}));
  const std::optional<int> r = mp_coro::sync_await(mp_coro::when_any(std::move(v)));
  CHECK(r && *r == 3);
}

// ---- spawn ----

void a_spawned_operation_may_stop()
{
  events.clear();
  // completes as stopped: nothing to report, no `std::terminate()`
  mp_coro::spawn([](CALLER_CONTEXT_AS(lambda_ctx)) -> task<void> {
    (void)co_await stops_by_itself WITH_CONTEXT();
  }(frame_context{}));
  CHECK((events == std::vector<std::string>{"~self-stopping"}));
}

// ---- the await-time environment: the protocol of `std::execution`, in both directions ----

// A leaf written only against the protocol of `std::execution`, as one written for `std::execution::task` would be:
// it reads `get_stop_token(get_env(h.promise()))` and knows nothing of this library's promises.
class standard_leaf {
  struct on_stop {
    standard_leaf* self;
    void operator()() const noexcept
    {
      self->stopped_ = true;
      // whoever comes second (this callback or `await_suspend`) resumes the coroutine
      if (self->state_.exchange(fired, std::memory_order_acq_rel) == suspended) self->handle_.resume();
    }
  };
  using token_type = mp_coro::inplace_stop_token;  // also the stop token of `std::execution::task`
  enum : int { initial, suspended, fired };
  std::atomic<int> state_{initial};
  bool stopped_ = false;
  std::coroutine_handle<> handle_;
  std::optional<mp_coro::stop_callback_for_t<token_type, on_stop>> callback_;
public:
  standard_leaf() = default;
  standard_leaf(standard_leaf&&) = delete;

  static constexpr bool await_ready() noexcept { return false; }
  template<typename P>
  bool await_suspend(std::coroutine_handle<P> h) noexcept
  {
    handle_ = h;
    const token_type token = mp_coro::get_stop_token(mp_coro::get_env(h.promise()));
    if (token.stop_possible()) callback_.emplace(token, on_stop{this});
    return state_.exchange(suspended, std::memory_order_acq_rel) != fired;  // false: stop already requested
  }
  [[nodiscard]] bool await_stopped() const noexcept { return stopped_; }
  static constexpr void await_resume() noexcept {}
};

task<int> awaits_standard_leaf(CALLER_CONTEXT)
{
  trace t("standard leaf");
  co_await standard_leaf{};
  co_return 0;  // never reached
}

void a_standard_awaiter_reads_the_stop_token_of_a_task()
{
  {
    inplace_stop_source src;
    src.request_stop();
    CHECK(!mp_coro::sync_await(awaits_standard_leaf(frame_context{}), src.get_token()));
  }
  for (int i = 0; i < 200; ++i) {
    inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    const auto r = mp_coro::sync_await(awaits_standard_leaf(frame_context{}), src.get_token());
    stopper.join();
    CHECK(!r);
  }
}

// A coroutine type of another library, whose environment has a `std::stop_token`: a task awaited there reads that
// token and forwards it to an `inplace_stop_token` of its own.
struct foreign {
  struct env {
    std::stop_token token;
    [[nodiscard]] std::stop_token query(mp_coro::get_stop_token_t) const noexcept { return token; }
  };
  struct promise_type {
    std::stop_token token;
    std::optional<bool> completed_with_value;
    explicit promise_type(const std::stop_token& t) : token(t) {}
    foreign get_return_object() { return {std::coroutine_handle<promise_type>::from_promise(*this)}; }
    static std::suspend_never initial_suspend() noexcept { return {}; }
    static std::suspend_always final_suspend() noexcept { return {}; }
    void return_value(bool v) { completed_with_value = v; }
    [[noreturn]] static void unhandled_exception() { std::terminate(); }
    [[nodiscard]] env get_env() const noexcept { return {token}; }
  };
  std::coroutine_handle<promise_type> h;
};

foreign foreign_caller(std::stop_token)
{
  // this promise has neither a context to give nor `return_stopped()`: the stop is handled around the await
  const auto r = co_await mp_coro::stopped_as_optional(awaits_waiter(frame_context{}));
  co_return r.has_value();
}

void a_task_reads_the_stop_token_of_another_coroutine_type()
{
  {
    events.clear();
    std::stop_source src;
    const foreign f = foreign_caller(src.get_token());  // runs until the leaf suspends
    CHECK(!f.h.done());
    src.request_stop();  // the chain unwinds on this thread, inside `request_stop()`
    CHECK(f.h.done());
    CHECK(f.h.promise().completed_with_value == false);
    CHECK((events == std::vector<std::string>{"~waiter"}));
    f.h.destroy();
  }
  {
    std::stop_source src;
    src.request_stop();  // already requested: the leaf does not suspend
    const foreign f = foreign_caller(src.get_token());
    CHECK(f.h.done());
    CHECK(f.h.promise().completed_with_value == false);
    f.h.destroy();
  }
}

#if !MP_CORO_LANG_AWAIT_STOPPED && !MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE
// WORKAROUND(no compiler support): a coroutine type that does not ask `await_stopped()` gets an exception. With the
// language, awaiting a task in a coroutine whose promise has no `return_stopped()` does not compile, and a compiler
// with the rule rejects it also when the library's emulation is forced.
struct legacy {
  struct promise_type {
    int value = 0;
    legacy get_return_object() { return {std::coroutine_handle<promise_type>::from_promise(*this)}; }
    static std::suspend_never initial_suspend() noexcept { return {}; }
    static std::suspend_always final_suspend() noexcept { return {}; }
    void return_value(int v) { value = v; }
    static void unhandled_exception() { std::terminate(); }
  };
  std::coroutine_handle<promise_type> h;
};

legacy legacy_caller()
{
  try {
    co_return co_await stops_by_itself(frame_context{});  // this promise has no context to give
  } catch (const mp_coro::operation_stopped&) {
    co_return -2;
  }
}

void emulation_a_coroutine_without_return_stopped_gets_an_exception()
{
  const auto l = legacy_caller();
  CHECK(l.h.promise().value == -2);
  l.h.destroy();
}
#endif

}  // namespace

int main()
{
  every_frame_comes_from_the_root_context();
  an_empty_context_allocates_with_operator_new();
  a_coroutine_lambda_gets_the_context();
  sync_await_returns_an_optional_for_what_may_stop();
  stop_unwinds_every_level_innermost_first_before_the_root_returns();
#if MP_CORO_LANG_COROUTINE_CONTEXT
  a_default_member_initializer_takes_the_context_of_the_coroutine();
#endif
  a_stop_can_be_handled_around_one_await();
  an_immovable_awaiter_can_be_handled_around_one_await();
#if MP_CORO_TEST_BRACED_INIT_AWAIT
  a_stop_inside_a_full_expression_destroys_what_it_made();
#endif
  exceptions_still_travel_as_exceptions();
  a_stop_from_another_thread_resumes_and_unwinds_there();
  a_stop_requested_before_the_leaf_suspends();
  a_chain_may_stop_without_a_stop_token();
  catch_all_and_the_stop_in_each_mode();
  a_failure_after_a_swallowed_stop_is_not_lost();
  when_all_a_failure_stops_the_siblings();
  when_all_rethrows_the_exception_that_arrived_first();
  when_all_a_stopped_child_stops_the_siblings_and_the_group();
  when_all_the_awaiting_coroutine_stop_token_reaches_every_child();
  when_all_completes_with_values();
  when_any_the_first_value_wins_and_stops_the_others();
  when_any_the_first_exception_wins();
  when_any_a_stop_that_comes_first_wins();
  when_any_the_awaiting_coroutine_stop_token_stops_the_group();
  when_any_of_a_range();
  a_spawned_operation_may_stop();
  a_standard_awaiter_reads_the_stop_token_of_a_task();
  a_task_reads_the_stop_token_of_another_coroutine_type();
#if !MP_CORO_LANG_AWAIT_STOPPED && !MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE
  emulation_a_coroutine_without_return_stopped_gets_an_exception();
#endif
  std::printf("coroutine_context_test (context: %s, stopped: %s): all passed\n",
              MP_CORO_LANG_COROUTINE_CONTEXT ? "language" : "emulated",
              MP_CORO_LANG_AWAIT_STOPPED ? "language" : "emulated");
}
