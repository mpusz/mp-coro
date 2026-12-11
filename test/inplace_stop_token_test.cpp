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

// Checks of the in-library `inplace_stop_source`/`inplace_stop_token`/`inplace_stop_callback`
// (or of the standard ones, when the standard library provides them). Run it under ASan and TSan too.

#include <mp-coro/experimental/inplace_stop_token.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <vector>

namespace ex = mp_coro::experimental;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

namespace {

struct counter {
  int* n;
  void operator()() const noexcept { ++*n; }
};

void basics()
{
  static_assert(sizeof(ex::inplace_stop_token) == sizeof(void*), "a token is one pointer");
  static_assert(std::is_nothrow_copy_constructible_v<ex::inplace_stop_token>);
  static_assert(!std::is_move_constructible_v<ex::inplace_stop_source>);
  static_assert(!std::is_move_constructible_v<ex::inplace_stop_callback<counter>>);

  ex::inplace_stop_token none;
  CHECK(!none.stop_possible() && !none.stop_requested());
  int n = 0;
  {
    ex::inplace_stop_callback cb(none, counter{&n});
  }  // never runs, never registers
  CHECK(n == 0);

  ex::inplace_stop_source src;
  const auto t = src.get_token();
  CHECK(t.stop_possible() && !t.stop_requested() && t == src.get_token() && t != none);
  {
    ex::inplace_stop_callback a(t, counter{&n});
    ex::inplace_stop_callback b(t, counter{&n});
    {
      ex::inplace_stop_callback removed(t, counter{&n});
    }  // deregistered before the stop
    CHECK(src.request_stop());
    CHECK(n == 2);
    CHECK(!src.request_stop());  // only the first request runs callbacks
  }
  CHECK(t.stop_requested());
  ex::inplace_stop_callback late(t, counter{&n});  // registered after the stop: runs in the constructor
  CHECK(n == 3);
  std::puts("basics: ok");
}

void callback_destroys_itself()
{
  // the frame that owns the callback is destroyed from inside the callback (what a stopped coroutine does)
  ex::inplace_stop_source src;
  struct self_destroy {
    std::optional<ex::inplace_stop_callback<self_destroy>>* owner;
    void operator()() const noexcept { owner->reset(); }
  };
  std::optional<ex::inplace_stop_callback<self_destroy>> cb;
  cb.emplace(src.get_token(), self_destroy{&cb});
  int n = 0;
  ex::inplace_stop_callback other(src.get_token(), counter{&n});
  src.request_stop();
  CHECK(!cb.has_value() && n == 1);
  std::puts("callback destroying itself: ok");
}

void callback_destroys_another()
{
  // callbacks run in reverse order of registration, so `killer` runs first and destroys `victim`
  ex::inplace_stop_source src;
  int n = 0;
  std::optional<ex::inplace_stop_callback<counter>> victim;
  victim.emplace(src.get_token(), counter{&n});
  struct kill {
    std::optional<ex::inplace_stop_callback<counter>>* v;
    void operator()() const noexcept { v->reset(); }
  };
  ex::inplace_stop_callback killer(src.get_token(), kill{&victim});
  src.request_stop();
  CHECK(!victim.has_value() && n == 0);
  std::puts("callback destroying another not yet run: ok");
}

void concurrent_register_and_stop()
{
  // many threads register and deregister while another one requests the stop: every callback that was
  // registered when the stop arrived runs exactly once, and a destructor waits for a running callback
  constexpr int rounds = 2000;
  constexpr int threads = 4;
  for (int r = 0; r < rounds; ++r) {
    ex::inplace_stop_source src;
    std::atomic<int> ran{0};
    std::atomic<bool> go{false};
    struct bump {
      std::atomic<int>* ran;
      void operator()() const noexcept { ran->fetch_add(1, std::memory_order_relaxed); }
    };
    std::vector<std::jthread> ts;
    for (int i = 0; i < threads; ++i)
      ts.emplace_back([&] {
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        for (int k = 0; k < 4; ++k) {
          const auto cb = std::make_unique<ex::inplace_stop_callback<bump>>(src.get_token(), bump{&ran});
        }
      });
    std::jthread stopper([&] {
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      src.request_stop();
    });
    go.store(true, std::memory_order_release);
    ts.clear();
    stopper.join();
    CHECK(src.get_token().stop_requested());
    CHECK(ran.load() <= threads * 4);
  }
  std::puts("concurrent register, deregister and stop: ok");
}

void destructor_waits_for_callback_on_another_thread()
{
  ex::inplace_stop_source src;
  std::atomic<bool> in_callback{false};
  std::atomic<bool> finished{false};
  struct slow {
    std::atomic<bool>* in;
    std::atomic<bool>* fin;
    void operator()() const noexcept
    {
      in->store(true);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      fin->store(true);
    }
  };
  auto cb = std::make_unique<ex::inplace_stop_callback<slow>>(src.get_token(), slow{&in_callback, &finished});
  std::jthread stopper([&] { src.request_stop(); });
  while (!in_callback.load()) std::this_thread::yield();
  cb.reset();  // must block until the callback returned on the stopper thread
  CHECK(finished.load());
  std::puts("destructor waits for a callback running on another thread: ok");
}

}  // namespace

int main()
{
  basics();
  callback_destroys_itself();
  callback_destroys_another();
  concurrent_register_and_stop();
  destructor_waits_for_callback_on_another_thread();
}
