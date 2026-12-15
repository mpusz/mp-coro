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

// A lambda in a <ranges> pipeline: a coroutine starts one task per id and awaits them together. The lambda that makes
// the tasks is not a coroutine. With `[=]` or `[&]` it captures the context of the enclosing coroutine, as it would
// capture `this`, and the default argument `frame_context = current_coroutine_context()` takes that. With `[]` the
// call does not compile; there the context is passed on explicitly, by a capture or by `std::bind_back`. Needs the
// language feature.

#include <mp-coro/frame_context.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <mp-coro/when_all.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory_resource>
#include <ranges>
#include <span>
#include <vector>

using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::task;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

task<int> price(int id, frame_context = current_coroutine_context()) { co_return 10 * id; }

// a capture-default: the lambda captures the context of total_implicit
task<int> total_implicit(std::span<const int> ids, frame_context = current_coroutine_context())
{
  auto prices = co_await mp_coro::when_all(ids | std::views::transform([=](int id) { return price(id); }) |
                                           std::ranges::to<std::vector>());
  co_return std::ranges::fold_left(prices, 0, std::plus{});
}

// an explicit capture
task<int> total_captured(std::span<const int> ids, frame_context = current_coroutine_context())
{
  auto prices = co_await mp_coro::when_all(
    ids | std::views::transform([ctx = current_coroutine_context()](int id) { return price(id, ctx); }) |
    std::ranges::to<std::vector>());
  co_return std::ranges::fold_left(prices, 0, std::plus{});
}

// std::bind_back: the context is the last parameter
task<int> total_bound(std::span<const int> ids, frame_context = current_coroutine_context())
{
  auto prices = co_await mp_coro::when_all(ids | std::views::transform(std::bind_back(price, current_coroutine_context())) |
                                           std::ranges::to<std::vector>());
  co_return std::ranges::fold_left(prices, 0, std::plus{});
}

struct counting_resource : std::pmr::memory_resource {
  int frames = 0;
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    ++frames;
    return std::pmr::new_delete_resource()->allocate(n, a);
  }
  void do_deallocate(void* p, std::size_t n, std::size_t a) override
  {
    std::pmr::new_delete_resource()->deallocate(p, n, a);
  }
  bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

int main()
{
  const std::vector ids{1, 2, 3, 4};

  counting_resource a;
  const auto captured = mp_coro::sync_await(total_captured(ids, frame_context{&a}));
  CHECK(captured && *captured == 100);
  CHECK(a.frames >= 5);  // total + 4 x price (the group may allocate too)
  std::printf("captured:  total %d, frames from the arena: %d\n", *captured, a.frames);

  counting_resource b;
  const auto bound = mp_coro::sync_await(total_bound(ids, frame_context{&b}));
  CHECK(bound && *bound == 100);
  CHECK(b.frames == a.frames);
  std::printf("bind_back: total %d, frames from the arena: %d\n", *bound, b.frames);

  counting_resource c;
  const auto implicit = mp_coro::sync_await(total_implicit(ids, frame_context{&c}));
  CHECK(implicit && *implicit == 100);
  CHECK(c.frames == a.frames);
  std::printf("[=]:       total %d, frames from the arena: %d\n", *implicit, c.frames);
}
