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

// Interoperation of the experimental task with std::execution (stdexec): a task awaiting senders, and a task
// used as a sender. Every step is checked; the program aborts on the first failure.

#include <exec/single_thread_context.hpp>
#include <mp-coro/experimental/stdexec_interop.h>
#include <stdexec/execution.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ex = mp_coro::experimental;
using ex::frame_context;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

namespace {

std::vector<std::string> events;

struct guard {
  std::string name;
  ~guard() { events.push_back(name); }
};

// ---------------------------------------------------------------------------------------------------------------
// 1. A task awaits senders.
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] ex::task<int> add_one(frame_context)
{
  co_return co_await (stdexec::just(41) | stdexec::then([](int x) { return x + 1; }));
}

[[gnu::noinline]] ex::task<bool> sees_stop_token(frame_context)
{
  // the sender reads the task's stop token from the environment of the awaiting promise
  co_return co_await (stdexec::read_env(stdexec::get_stop_token) |
                      stdexec::then([](ex::inplace_stop_token t) { return t.stop_requested(); }));
}

[[gnu::noinline]] ex::task<int> awaits_stopped(frame_context)
{
  guard g{"awaits_stopped"};
  co_await stdexec::just_stopped();  // `set_stopped` -> `unhandled_stopped()`: completes as stopped, no exception
  co_return 1;                       // never reached
}

[[gnu::noinline]] ex::task<int> awaits_error(frame_context)
{
  co_await stdexec::just_error(std::make_exception_ptr(std::runtime_error("boom")));
  co_return 1;  // never reached
}

[[gnu::noinline]] ex::task<int> handles_stopped(frame_context ctx)
{
  const std::optional<int> v = co_await ex::stopped_as_optional(awaits_stopped(ctx));
  co_return v ? *v : -1;
}

void task_awaits_senders()
{
  CHECK(*add_one({}).run_inline() == 42);

  CHECK(*sees_stop_token({}).run_inline() == false);
  ex::inplace_stop_source src;
  src.request_stop();
  CHECK(*sees_stop_token({}).run_inline(src.get_token()) == true);

  events.clear();
  CHECK(!awaits_stopped({}).run_inline().has_value());
  CHECK(events == std::vector<std::string>{"awaits_stopped"});

  try {
    (void)awaits_error({}).run_inline();
    CHECK(false);
  } catch (const std::runtime_error& e) {
    CHECK(std::string(e.what()) == "boom");
  }

  CHECK(*handles_stopped({}).run_inline() == -1);
  std::puts("1. a task awaits senders: value, stop token from the promise's environment, stopped, error");
}

// ---------------------------------------------------------------------------------------------------------------
// 2. A task as a sender.
// ---------------------------------------------------------------------------------------------------------------

[[gnu::noinline]] ex::task<int> leaf(int x, frame_context) { co_return x + 1; }

[[gnu::noinline]] ex::task<int> chain(int x, frame_context ctx) { co_return co_await leaf(x, ctx) * 2; }

[[gnu::noinline]] ex::task<int> throws(frame_context)
{
  throw std::logic_error("thrown in a task");
  co_return 0;
}

[[gnu::noinline]] ex::task<int> pending_io(frame_context)
{
  guard g{"pending_io"};
  co_await ex::until_stopped{};  // completes as stopped when the receiver's stop token fires
  co_return 42;                  // never reached
}

[[gnu::noinline]] ex::task<int> session(frame_context ctx)
{
  guard g{"session"};
  co_return co_await pending_io(ctx);
}

void task_as_sender()
{
  {
    auto [v] = stdexec::sync_wait(ex::as_sender(chain(20, {}))).value();
    CHECK(v == 42);
  }
  {
    // a sender pipeline around the task, running on another thread
    exec::single_thread_context worker;
    auto r = stdexec::sync_wait(stdexec::starts_on(worker.get_scheduler(), ex::as_sender(chain(1, {}))) |
                                stdexec::then([](int x) { return x + 100; }));
    CHECK(std::get<0>(r.value()) == 104);
  }
  {
    try {
      (void)stdexec::sync_wait(ex::as_sender(throws({})));
      CHECK(false);
    } catch (const std::logic_error& e) {
      CHECK(std::string(e.what()) == "thrown in a task");
    }
  }
  {
    // `when_all` requests a stop on its other children when one fails: the stop reaches the suspended leaf of
    // the task through the receiver's stop token (on this thread, inside `when_all`), and the chain unwinds
    events.clear();
    try {
      (void)stdexec::sync_wait(
        stdexec::when_all(ex::as_sender(session({})),
                          stdexec::just() | stdexec::then([] { throw std::runtime_error("sibling failed"); })));
      CHECK(false);
    } catch (const std::runtime_error& e) {
      CHECK(std::string(e.what()) == "sibling failed");
    }
    CHECK(events == std::vector<std::string>{"pending_io", "session"});
  }
  {
    // a stop requested from another thread while the task is suspended in its leaf
    events.clear();
    stdexec::inplace_stop_source src;
    std::jthread canceller([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      src.request_stop();
    });
    auto r = stdexec::sync_wait(
      stdexec::write_env(ex::as_sender(session({})), stdexec::prop{stdexec::get_stop_token, src.get_token()}));
    CHECK(!r.has_value());
    CHECK(events == std::vector<std::string>{"pending_io", "session"});
  }
  {
    // a task as a sender awaited by another task
    auto outer = [](frame_context ctx) -> ex::task<int> { co_return co_await ex::as_sender(chain(4, ctx)) + 1; };
    CHECK(*outer({}).run_inline() == 11);
  }
  std::puts("2. a task as a sender: value, on another thread, error, stop from when_all and from another thread");
}

}  // namespace

int main()
{
  task_awaits_senders();
  task_as_sender();
}
