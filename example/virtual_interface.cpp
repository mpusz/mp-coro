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

// A virtual interface: the caller sees only the base class, the implementations are compiled elsewhere (here:
// `noinline`). The interface declares the context once, with its default; an override repeats the same default for
// calls through its own type; a definition leaves the parameter unnamed, because the promise finds it. The call names
// no context. Needs the language feature.

#include <mp-coro/frame_context.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <memory_resource>
#include <string>
#include <string_view>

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

// storage.h
struct storage {
  virtual ~storage() = default;
  virtual task<std::string> load(std::string_view key, frame_context = current_coroutine_context()) = 0;
};

// memory_storage.h
struct memory_storage : storage {
  task<std::string> load(std::string_view key, frame_context = current_coroutine_context()) override;
};

// memory_storage.cpp
[[gnu::noinline]] task<std::string> memory_storage::load(std::string_view key, frame_context)
{
  co_return "value of " + std::string(key);  // the coroutine body never names the context
}

// the caller
task<std::size_t> config_size(storage& s, frame_context = current_coroutine_context())
{
  const std::string v = co_await s.load("config");
  co_return v.size();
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
  const std::unique_ptr<storage> s = std::make_unique<memory_storage>();
  counting_resource arena;
  const auto n = mp_coro::sync_await(config_size(*s, frame_context{&arena}));
  CHECK(n && *n == 15);
  std::printf("size %zu, frames from the arena: %d (config_size + load)\n", *n, arena.frames);
}
