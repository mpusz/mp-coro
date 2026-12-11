// The MIT License (MIT)
//
// Copyright (c) 2021 Mateusz Pusz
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


// The library's `when_all` and `when_any` against std::execution's (`stdexec::when_all`, `exec::when_any` over
// `as_sender`): the same scenarios, the same outcomes. Needs stdexec.

#include <exec/when_any.hpp>
#include <mp-coro/experimental/stdexec.h>
#include <mp-coro/inplace_stop_token.h>
#include <mp-coro/stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <mp-coro/when_all.h>
#include <mp-coro/when_any.h>
#include <stdexec/execution.hpp>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <thread>
#include <tuple>

using mp_coro::frame_context;
using mp_coro::task;
using mp_coro::experimental::as_sender;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

// With the language rule the caller context is a default argument; without it the caller passes it explicitly.
#if MP_CORO_LANG_COROUTINE_CONTEXT
#define CALLER_CONTEXT [[maybe_unused]] frame_context ctx = mp_coro::current_coroutine_context()
#define WITH_CONTEXT(...) (__VA_ARGS__)
#else
#define CALLER_CONTEXT [[maybe_unused]] frame_context ctx
#define WITH_CONTEXT(...) (__VA_ARGS__ __VA_OPT__(, ) co_await mp_coro::current_context)
#endif

namespace {

std::atomic<int> unwound{0};

struct counts_unwinding {
  counts_unwinding() = default;
  counts_unwinding(counts_unwinding&&) = delete;
  ~counts_unwinding() { ++unwound; }
};

task<int> value_of(int v, CALLER_CONTEXT) { co_return v; }

task<int> waits_for_stop(CALLER_CONTEXT)
{
  counts_unwinding c;
  co_await mp_coro::until_stopped{};
  co_return -1;  // never reached
}

task<int> fails(CALLER_CONTEXT)
{
  co_await std::suspend_never{};
  throw std::runtime_error("failed");
}

task<int> stops_by_itself(CALLER_CONTEXT)
{
  co_await stdexec::just_stopped();
  co_return -2;  // never reached
}

enum class outcome { value, error, stopped };

// `sync_await` on the native group
template<typename A>
outcome native(A&& group, mp_coro::inplace_stop_token token = {})
{
  try {
    return mp_coro::sync_await(std::forward<A>(group), token) ? outcome::value : outcome::stopped;
  } catch (const std::runtime_error&) {
    return outcome::error;
  }
}

// `sync_wait` on the std::execution group; the stop token reaches it through the environment
template<typename S>
outcome std_execution(S&& group, stdexec::inplace_stop_token token = {})
{
  try {
    return stdexec::sync_wait(stdexec::write_env(std::forward<S>(group), stdexec::prop{stdexec::get_stop_token, token}))
             ? outcome::value
             : outcome::stopped;
  } catch (const std::runtime_error&) {
    return outcome::error;
  }
}

void when_all_values()
{
  const auto r = mp_coro::sync_await(mp_coro::when_all(value_of(1, frame_context{}), value_of(2, frame_context{})));
  const auto s = stdexec::sync_wait(
    stdexec::when_all(as_sender(value_of(1, frame_context{})), as_sender(value_of(2, frame_context{}))));
  CHECK(r && s && *r == *s);
}

void when_all_a_failure_stops_the_siblings()
{
  unwound = 0;
  CHECK(native(mp_coro::when_all(waits_for_stop(frame_context{}), fails(frame_context{}))) == outcome::error);
  CHECK(std_execution(stdexec::when_all(as_sender(waits_for_stop(frame_context{})),
                                        as_sender(fails(frame_context{})))) == outcome::error);
  CHECK(unwound == 2);
}

void when_all_a_stopped_child_stops_the_group()
{
  unwound = 0;
  CHECK(native(mp_coro::when_all(waits_for_stop(frame_context{}), stops_by_itself(frame_context{}))) ==
        outcome::stopped);
  CHECK(std_execution(stdexec::when_all(as_sender(waits_for_stop(frame_context{})),
                                        as_sender(stops_by_itself(frame_context{})))) == outcome::stopped);
  CHECK(unwound == 2);
}

void when_all_a_stop_from_another_thread()
{
  for (int i = 0; i < 50; ++i) {
    {
      mp_coro::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(native(mp_coro::when_all(waits_for_stop(frame_context{}), waits_for_stop(frame_context{})),
                   src.get_token()) == outcome::stopped);
      stopper.join();
    }
    {
      stdexec::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(std_execution(
              stdexec::when_all(as_sender(waits_for_stop(frame_context{})), as_sender(waits_for_stop(frame_context{}))),
              src.get_token()) == outcome::stopped);
      stopper.join();
    }
  }
}

void when_any_the_first_value_wins()
{
  unwound = 0;
  const auto r = mp_coro::sync_await(mp_coro::when_any(waits_for_stop(frame_context{}), value_of(7, frame_context{})));
  const auto s = stdexec::sync_wait(
    exec::when_any(as_sender(waits_for_stop(frame_context{})), as_sender(value_of(7, frame_context{}))));
  CHECK(r && s && *r == 7 && std::get<0>(*s) == 7);
  CHECK(unwound == 2);
}

void when_any_the_first_error_wins()
{
  CHECK(native(mp_coro::when_any(waits_for_stop(frame_context{}), fails(frame_context{}))) == outcome::error);
  CHECK(std_execution(exec::when_any(as_sender(waits_for_stop(frame_context{})), as_sender(fails(frame_context{})))) ==
        outcome::error);
}

void when_any_a_stop_that_comes_first_wins()
{
  CHECK(native(mp_coro::when_any(stops_by_itself(frame_context{}), waits_for_stop(frame_context{}))) ==
        outcome::stopped);
  CHECK(std_execution(exec::when_any(as_sender(stops_by_itself(frame_context{})),
                                     as_sender(waits_for_stop(frame_context{})))) == outcome::stopped);
}

void when_any_a_stop_from_another_thread()
{
  for (int i = 0; i < 50; ++i) {
    {
      mp_coro::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(native(mp_coro::when_any(waits_for_stop(frame_context{}), waits_for_stop(frame_context{})),
                   src.get_token()) == outcome::stopped);
      stopper.join();
    }
    {
      stdexec::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(std_execution(
              exec::when_any(as_sender(waits_for_stop(frame_context{})), as_sender(waits_for_stop(frame_context{}))),
              src.get_token()) == outcome::stopped);
      stopper.join();
    }
  }
}

// The two worlds mixed: a native group of a task that awaits a std::execution group, and the other way.
task<int> awaits_std_group(CALLER_CONTEXT)
{
  const auto [a, b] =
    co_await stdexec::when_all(as_sender(value_of WITH_CONTEXT(1)), as_sender(value_of WITH_CONTEXT(2)));
  co_return a + b;
}

task<int> awaits_native_group(CALLER_CONTEXT)
{
  const auto [a, b] = co_await mp_coro::when_all(value_of WITH_CONTEXT(4), value_of WITH_CONTEXT(5));
  co_return a + b;
}

void mixed()
{
  const auto r =
    mp_coro::sync_await(mp_coro::when_any(awaits_std_group(frame_context{}), waits_for_stop(frame_context{})));
  CHECK(r && *r == 3);
  const auto s = stdexec::sync_wait(
    exec::when_any(as_sender(awaits_native_group(frame_context{})), as_sender(waits_for_stop(frame_context{}))));
  CHECK(s && std::get<0>(*s) == 9);
}

}  // namespace

int main()
{
  when_all_values();
  when_all_a_failure_stops_the_siblings();
  when_all_a_stopped_child_stops_the_group();
  when_all_a_stop_from_another_thread();
  when_any_the_first_value_wins();
  when_any_the_first_error_wins();
  when_any_a_stop_that_comes_first_wins();
  when_any_a_stop_from_another_thread();
  mixed();
  std::puts("stdexec_interop_test: all passed");
}
