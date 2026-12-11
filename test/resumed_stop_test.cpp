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

// Tests of the emulated "stopped signalled on the awaiter" design (resumed_stop.h).

#include <mp-coro/experimental/resumed_stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ex = mp_coro::experimental;
namespace rs = mp_coro::experimental::resumed;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

namespace {

std::vector<std::string> events;

struct trace {
  std::string name;
  explicit trace(std::string n) : name(std::move(n)) {}
  trace(trace&&) = delete;
  ~trace() { events.push_back("~" + name); }
};

rs::task<int> leaf()
{
  trace t("leaf");
  co_await rs::stop_if_requested;
  events.push_back("leaf after stop_if_requested");
  co_return 1;
}

rs::task<int> middle()
{
  trace t("middle");
  const int v = co_await leaf();
  events.push_back("middle after leaf");
  co_return v + 1;
}

rs::task<int> top()
{
  trace t("top");
  const int v = co_await middle();
  events.push_back("top after middle");
  co_return v + 1;
}

void completes_with_a_value()
{
  events.clear();
  ex::inplace_stop_source src;
  CHECK(top().run_inline(src.get_token()) == 3);
}

void stop_unwinds_every_level_innermost_first_before_the_root_returns()
{
  events.clear();
  ex::inplace_stop_source src;
  src.request_stop();
  auto t = top();
  const auto r = std::move(t).run_inline(src.get_token());
  CHECK(!r);
  // every level ran its destructors when it was resumed, before `run_inline` returned and before `t` is destroyed;
  // no level ran the code after its await
  CHECK((events == std::vector<std::string>{"~leaf", "~middle", "~top"}));
}

rs::task<int> handles_the_stop()
{
  trace t("handler");
  const auto r = co_await rs::stopped_as_optional(middle());
  events.push_back(r ? "handler: value" : "handler: stopped");
  co_return r ? *r : -1;
}

void a_stop_can_be_handled_around_one_await()
{
  events.clear();
  ex::inplace_stop_source src;
  src.request_stop();
  CHECK(handles_the_stop().run_inline(src.get_token()) == -1);
  CHECK((events == std::vector<std::string>{"~leaf", "~middle", "handler: stopped", "~handler"}));
}

rs::task<int> throws()
{
  trace t("thrower");
  co_await rs::stop_if_requested;
  throw std::runtime_error("boom");
}

rs::task<int> awaits_thrower() { co_return co_await throws(); }

void exceptions_still_travel_as_exceptions()
{
  events.clear();
  bool caught = false;
  try {
    (void)awaits_thrower().run_inline();
  } catch (const std::runtime_error&) {
    caught = true;
  }
  CHECK(caught);
}

rs::task<int> waits_for_stop()
{
  trace t("waiter");
  co_await rs::until_stopped{};
  events.push_back("waiter after await");  // never reached
  co_return 0;
}

rs::task<int> awaits_waiter() { co_return co_await waits_for_stop(); }

void a_stop_from_another_thread_resumes_and_unwinds_there()
{
  for (int i = 0; i < 200; ++i) {
    ex::inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    const auto r = rs::sync_await(awaits_waiter(), src.get_token());
    stopper.join();
    CHECK(!r);
  }
}

void a_stop_requested_before_the_leaf_suspends()
{
  ex::inplace_stop_source src;
  src.request_stop();
  CHECK(!rs::sync_await(awaits_waiter(), src.get_token()));
}

// a leaf that reports "stopped" without a stop token: completes as stopped right away
struct stopped_now {
  static constexpr bool await_ready() noexcept { return true; }
  static constexpr void await_suspend(std::coroutine_handle<>) noexcept {}
  static constexpr bool await_stopped() noexcept { return true; }
  static constexpr void await_resume() noexcept {}
};

rs::task<int> stops_by_itself()
{
  trace t("self-stopping");
  co_await stopped_now{};
  co_return 0;
}

mp_coro::task<int> legacy_caller()
{
  try {
    co_return co_await stops_by_itself();
  } catch (const ex::operation_stopped&) {
    co_return -2;
  }
}

void a_legacy_caller_gets_an_exception()
{
  events.clear();
  CHECK(mp_coro::sync_await(legacy_caller()) == -2);
  CHECK((events == std::vector<std::string>{"~self-stopping"}));
}

rs::task<int> swallows()
{
  try {
    co_await rs::stop_if_requested;
  } catch (...) {
    // the emulation's limit: the stop is an exception here, and `catch (...)` can intercept it
    co_return 5;
  }
  co_return 0;
}

void documented_limit_catch_all_intercepts_the_stop()
{
  ex::inplace_stop_source src;
  src.request_stop();
  // the body returned a value, but the promise was already marked stopped: the task reports stopped
  CHECK(!swallows().run_inline(src.get_token()));
}

}  // namespace

int main()
{
  completes_with_a_value();
  stop_unwinds_every_level_innermost_first_before_the_root_returns();
  a_stop_can_be_handled_around_one_await();
  exceptions_still_travel_as_exceptions();
  a_stop_from_another_thread_resumes_and_unwinds_there();
  a_stop_requested_before_the_leaf_suspends();
  a_legacy_caller_gets_an_exception();
  documented_limit_catch_all_intercepts_the_stop();
  std::puts("resumed_stop_test: all passed");
}
