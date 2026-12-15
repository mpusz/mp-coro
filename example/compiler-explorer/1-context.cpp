// The caller's context: a default argument `current_coroutine_context()` is evaluated at the call site,
// as the calling coroutine's `promise.context()`. Only the root names the memory.
// (`mp_coro::current_coroutine_context()` stands for the proposed `std::current_coroutine_context()`.)
#include <mp-coro/frame_context.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <cstdio>
#include <memory_resource>
#include <optional>

using mp_coro::current_coroutine_context;
using mp_coro::frame_context;
using mp_coro::task;

// counts the frames it serves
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

// `noinline` stands for separately compiled code; inlined frames may be elided (HALO)
[[gnu::noinline]] task<int> leaf(int x, frame_context = current_coroutine_context()) { co_return x * 2; }

[[gnu::noinline]] task<int> middle(int x, frame_context = current_coroutine_context())
{
  co_return co_await leaf(x) + co_await leaf(x + 1);  // no call site names the context
}

[[gnu::noinline]] task<int> top(frame_context = current_coroutine_context())
{
  co_return co_await middle(1) + co_await middle(10);
}

int main()
{
  counting_resource arena;
  // an optional: any task may complete as stopped (here none does)
  const std::optional<int> r = mp_coro::sync_await(top(frame_context{&arena}));  // the root names it once
  std::printf("result %d, frames from the arena: %d (top, 2 x middle, 4 x leaf)\n", *r, arena.allocations);
}
