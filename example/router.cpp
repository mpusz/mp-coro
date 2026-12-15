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

// Callbacks: an HTTP-like router stores its handlers in a polymorphic function wrapper and calls the matching one
// from the coroutine that serves a request. `std::function` loses the default argument
// `frame_context = current_coroutine_context()`; `mp_coro::experimental::function` gives it back, so the router's
// call names no context and every handler's frame comes from the request's arena. Needs the language feature.

#include <mp-coro/experimental/with_coroutine_context.h>
#include <mp-coro/frame_context.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory_resource>
#include <string>
#include <utility>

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

struct request {
  std::string path;
};

struct response {
  int status;
  std::string body;
};

// ---------------------------------------------------------------- the framework

class router {
public:
  // stores a std::function<task<response>(const request&, frame_context)>
  using handler = mp_coro::experimental::function<task<response>(const request&)>;

  void get(std::string path, handler h) { routes_.emplace(std::move(path), std::move(h)); }

  [[gnu::noinline]] task<response> dispatch(const request& req, frame_context = current_coroutine_context())
  {
    if (auto it = routes_.find(req.path); it != routes_.end())
      co_return co_await it->second(req);  // the handler's frame comes from this coroutine's context
    co_return response{404, "not found"};
  }

private:
  std::map<std::string, handler, std::less<>> routes_;
};

// ---------------------------------------------------------------- the user
// (`noinline` stands for code compiled elsewhere; inlined frames may be elided)

[[gnu::noinline]] task<std::string> load_items(frame_context = current_coroutine_context()) { co_return "[apple, pear]"; }

[[gnu::noinline]] task<response> handle_items(const request&, frame_context = current_coroutine_context())
{
  co_return response{200, co_await load_items()};
}

// counts what it serves
struct request_arena : std::pmr::memory_resource {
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
  router r;
  r.get("/items", handle_items);
  r.get("/health", [](const request&, frame_context) -> task<response> { co_return response{204, ""}; });

  struct {
    const char* path;
    int frames;  // dispatch + handler + what the handler awaits
  } const cases[] = {{"/items", 3}, {"/health", 2}, {"/nope", 1}};

  for (const auto [path, frames] : cases) {
    request_arena arena;  // one arena per request, named once, at the root
    const auto res = mp_coro::sync_await(r.dispatch(request{path}, frame_context{&arena}));
    CHECK(res.has_value());
    CHECK(arena.frames == frames);
    std::printf("%-8s -> %d %s (frames from the request's arena: %d)\n", path, res->status, res->body.c_str(),
                arena.frames);
  }
}
