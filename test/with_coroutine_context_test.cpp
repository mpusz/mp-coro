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

// `with_coroutine_context<W<Sig>>`: the caller's context through a polymorphic function wrapper.
// Every frame is counted by the arena it should come from. Needs the language feature.
//
// Must not compile (checked by hand, `-DEXPECT_ERROR_...`):
//   - OUTSIDE_COROUTINE: a call that relies on the default outside a coroutine;
//   - PLAIN_STD_FUNCTION: `std::function<task<int>(int)>` holding a coroutine that takes the context.

#include <mp-coro/experimental/with_coroutine_context.h>
#include <mp-coro/frame_context.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <concepts>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <memory_resource>
#include <string>
#include <type_traits>
#include <utility>

namespace {

using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::task;
using mp_coro::experimental::coroutine_with_context;
using mp_coro::experimental::with_coroutine_context;
namespace ex = mp_coro::experimental;

struct counting_resource : std::pmr::memory_resource {
  int allocations = 0;
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    ++allocations;
    return std::pmr::new_delete_resource()->allocate(n, a);
  }
  void do_deallocate(void* p, std::size_t n, std::size_t a) override
  {
    std::pmr::new_delete_resource()->deallocate(p, n, a);
  }
  bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

int failures = 0;

#define CHECK(cond)                                                \
  do {                                                             \
    if (!(cond)) {                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      ++failures;                                                  \
    }                                                              \
  } while (false)

[[gnu::noinline]] task<int> twice(int x, frame_context = current_coroutine_context()) { co_return 2 * x; }

// ---------------------------------------------------------------- which types are changed

static_assert(coroutine_with_context<task<int>, int>);
static_assert(!coroutine_with_context<int, int>);

// the context type is what the promise's `context()` returns
static_assert(std::is_same_v<ex::coroutine_context_t<task<int>, int>, frame_context>);

// a wrapper of a function that is not such a coroutine type is unchanged
static_assert(std::is_same_v<ex::function<int(int)>, std::function<int(int)>>);
static_assert(std::is_same_v<with_coroutine_context<std::function<void()>>, std::function<void()>>);

// one of a coroutine type stores the signature with the context appended
static_assert(std::derived_from<ex::function<task<int>(int)>, std::function<task<int>(int, frame_context)>>);

// ---------------------------------------------------------------- a router

struct request {
  std::string path;
};
struct response {
  int status;
};

[[gnu::noinline]] task<response> handle_items(const request&, frame_context = current_coroutine_context())
{
  co_return response{200};
}

using handler = ex::function<task<response>(const request&)>;

struct router {
  std::map<std::string, handler, std::less<>> routes;

  void get(std::string path, handler h) { routes.emplace(std::move(path), std::move(h)); }

  [[gnu::noinline]] task<response> dispatch(const request& req, frame_context = current_coroutine_context())
  {
    if (auto it = routes.find(req.path); it != routes.end())
      co_return co_await it->second(req);  // names no context
    co_return response{404};
  }
};

void router_passes_the_context()
{
  router r;
  r.get("/items", handle_items);
  r.get("/health", [](const request&, frame_context) -> task<response> { co_return response{204}; });

  counting_resource arena;
  auto a = mp_coro::sync_await(r.dispatch(request{"/items"}, frame_context{&arena}));
  CHECK(a && a->status == 200);
  CHECK(arena.allocations == 2);  // dispatch + handle_items

  counting_resource arena2;
  auto b = mp_coro::sync_await(r.dispatch(request{"/health"}, frame_context{&arena2}));
  CHECK(b && b->status == 204);
  CHECK(arena2.allocations == 2);  // dispatch + the lambda coroutine

  auto c = mp_coro::sync_await(r.dispatch(request{"/nope"}, frame_context{&arena2}));
  CHECK(c && c->status == 404);
}

// ---------------------------------------------------------------- a root passes its context explicitly

void root_passes_a_context()
{
  ex::function<task<int>(int)> f = twice;
  counting_resource arena;
  auto r = mp_coro::sync_await(f(21, frame_context{&arena}));
  CHECK(r && *r == 42);
  CHECK(arena.allocations == 1);
}

// ---------------------------------------------------------------- callables that take no context

void callables_without_a_context()
{
  counting_resource arena;
  // a lambda that captured a context of its own: the caller's is ignored for it
  ex::function<task<int>(int)> captured = [ctx = frame_context{&arena}](int x) { return twice(x, ctx); };
  // a factory that takes no context at all (here: the default resource)
  ex::function<task<int>(int)> factory = [](int x) { return twice(x, frame_context{}); };

  counting_resource other;
  auto r = mp_coro::sync_await(captured(1, frame_context{&other}));
  CHECK(r && *r == 2);
  CHECK(arena.allocations == 1);
  CHECK(other.allocations == 0);

  auto s = mp_coro::sync_await(factory(2, frame_context{&other}));
  CHECK(s && *s == 4);
  CHECK(other.allocations == 0);
}

// ---------------------------------------------------------------- qualified signatures

#if defined(__cpp_lib_move_only_function)
using once_fn = ex::move_only_function<task<int>(int) &&>;
using shared_fn = ex::move_only_function<task<int>(int) const noexcept>;

static_assert(std::invocable<once_fn&&, int, frame_context>);
static_assert(!std::invocable<once_fn&, int, frame_context>);  // `&&`: only on an rvalue
static_assert(std::invocable<const shared_fn&, int, frame_context>);
static_assert(!std::constructible_from<shared_fn, decltype(twice)*>);  // `noexcept` refuses a function that may throw

[[gnu::noinline]] task<int> use_qualified(once_fn once, const shared_fn& shared,
                                          frame_context = current_coroutine_context())
{
  co_return co_await std::move(once)(1) + co_await shared(2);
}

void qualified_signatures()
{
  counting_resource arena;
  auto r = mp_coro::sync_await(
    use_qualified(once_fn(twice), shared_fn([](int x, frame_context c) noexcept { return twice(x, c); }),
                  frame_context{&arena}));
  CHECK(r && *r == 6);
  CHECK(arena.allocations == 3);  // use_qualified + 2 x twice

  // a move-only callable that takes no context
  auto moved = [p = std::make_unique<int>(5)](int x) { return twice(x + *p, frame_context{}); };
  once_fn m(std::move(moved));
  auto s = mp_coro::sync_await(std::move(m)(1, frame_context{&arena}));
  CHECK(s && *s == 12);
}
#else
void qualified_signatures() { std::printf("move_only_function: not in this standard library\n"); }
#endif

// ---------------------------------------------------------------- the C++26 wrappers

#if defined(__cpp_lib_copyable_function)
[[gnu::noinline]] task<int> use_copyable(ex::copyable_function<task<int>(int) const> f,
                                         frame_context = current_coroutine_context())
{
  co_return co_await f(5);
}
#endif

#if defined(__cpp_lib_function_ref)
[[gnu::noinline]] task<int> use_ref(ex::function_ref<task<int>(int) const> f,
                                    frame_context = current_coroutine_context())
{
  co_return co_await f(7);
}

// a reference to a temporary adaptor would dangle: a callable without the context is refused
inline constexpr auto no_context = [](int x) { return twice(x, frame_context{}); };
static_assert(!std::constructible_from<ex::function_ref<task<int>(int) const>, decltype(no_context)>);
#endif

void cpp26_wrappers()
{
#if defined(__cpp_lib_copyable_function)
  {
    counting_resource arena;
    auto r = mp_coro::sync_await(use_copyable(twice, frame_context{&arena}));
    CHECK(r && *r == 10);
    CHECK(arena.allocations == 2);
  }
#else
  std::printf("copyable_function: not in this standard library\n");
#endif
#if defined(__cpp_lib_function_ref)
  {
    counting_resource arena;
    auto r = mp_coro::sync_await(use_ref(twice, frame_context{&arena}));
    CHECK(r && *r == 14);
    CHECK(arena.allocations == 2);
  }
#else
  std::printf("function_ref: not in this standard library\n");
#endif
}

#if defined(EXPECT_ERROR_OUTSIDE_COROUTINE)
void outside()
{
  ex::function<task<int>(int)> f = twice;
  auto t = f(1);
}
#endif

#if defined(EXPECT_ERROR_PLAIN_STD_FUNCTION)
std::function<task<int>(int)> plain = twice;
#endif

}  // namespace

int main()
{
  router_passes_the_context();
  root_passes_a_context();
  callables_without_a_context();
  qualified_signatures();
  cpp26_wrappers();
  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all checks passed\n");
}
