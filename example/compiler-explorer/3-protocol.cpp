// Both features against the bare language, no library: what a framework author writes.
// The prototype spells `std::current_coroutine_context()` as `__builtin_current_coroutine_context()`.
#include <coroutine>
#include <cstdio>
#include <exception>
#include <utility>

struct my_context {  // whatever the framework wants a callee to inherit
  const char* name;
};

struct task {
  struct promise_type {
    my_context ctx;
    std::coroutine_handle<> continuation;
    bool stopped = false;
    int value = 0;

    // the context arrives as an ordinary parameter, through today's parameter preview
    // (in this sketch it is always the last parameter)
    explicit promise_type(const auto&... args) : ctx((args, ...)) {}

    my_context context() const { return ctx; }          // The caller's context: what a callee's default argument gets
    void return_stopped() noexcept { stopped = true; }  // The stopped completion: the third completion

    task get_return_object() { return task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
    std::suspend_always initial_suspend() noexcept { return {}; }
    auto final_suspend() noexcept
    {
      struct final_awaiter : std::suspend_always {
        std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> self) noexcept
        {
          return self.promise().continuation ? self.promise().continuation : std::noop_coroutine();
        }
      };
      return final_awaiter{};
    }
    void return_value(int v) { value = v; }
    void unhandled_exception() { std::terminate(); }
  };

  std::coroutine_handle<promise_type> h;
  explicit task(std::coroutine_handle<promise_type> handle) : h(handle) {}
  task(task&& o) noexcept : h(std::exchange(o.h, {})) {}
  ~task() { if (h) h.destroy(); }

  // the awaiter of a task: reports the child's stop to the parent
  bool await_ready() noexcept { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> parent) noexcept
  {
    h.promise().continuation = parent;
    return h;
  }
  bool await_stopped() noexcept { return h.promise().stopped; }  // The stopped completion: asked before await_resume()
  int await_resume() { return h.promise().value; }
};

// a leaf that decides to stop (for example: its I/O was cancelled)
struct cancelled_io {
  bool await_ready() noexcept { return true; }
  void await_suspend(std::coroutine_handle<>) noexcept {}
  bool await_stopped() noexcept { return true; }
  int await_resume() { return 0; }
};

struct guard {
  const char* name;
  ~guard() { std::printf("  ~%s\n", name); }
};

task leaf(my_context ctx = __builtin_current_coroutine_context())
{
  std::printf("  leaf runs in context '%s'\n", ctx.name);
  guard g{"leaf"};
  co_return co_await cancelled_io{};
}

task parent(my_context ctx = __builtin_current_coroutine_context())
{
  guard g{"parent"};
  co_return co_await leaf() + 1;  // leaf gets parent's context; leaf's stop unwinds parent
}

int main()
{
  task t = parent(my_context{"root"});  // not in a coroutine: the root passes the context explicitly
  t.h.resume();
  std::printf("parent completed %s\n", t.h.promise().stopped ? "as stopped" : "with a value");
}
