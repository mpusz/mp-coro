# Draft core issue: an exception from a destructor while a suspended coroutine is destroyed

Part of [Coroutine context and the stopped completion](README.md). A draft of a core issue, independent of the
proposal, not submitted yet.

## Description

[\[dcl.fct.def.coroutine\]] p11 says:

> The coroutine state is destroyed when control flows off the end of the coroutine or the `destroy` member function
> ([coroutine.handle.resumption]) of a coroutine handle ([coroutine.handle]) that refers to the coroutine is invoked.
> In the latter case, control in the coroutine is considered to be transferred out of the function ([stmt.dcl]).

The objects with automatic storage duration that are in scope at the suspend point are therefore destroyed as for a
jump out of their scopes. The wording does not say what happens when one of those destructors exits via an exception.
In particular, it does not say whether a handler of the coroutine's body that encloses the suspend point is active.

Both GCC 15 and Clang treat such a handler as active. The handler is entered inside `destroy()`, and the body goes on
running after it, in a coroutine whose state is being destroyed:

```cpp
#include <coroutine>
#include <cstdio>
#include <stdexcept>

struct throws_on_exit {
  ~throws_on_exit() noexcept(false) { throw std::runtime_error("dtor"); }
};

struct co {
  struct promise_type {
    co get_return_object() { return {std::coroutine_handle<promise_type>::from_promise(*this)}; }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() {}
    void unhandled_exception() { std::puts("unhandled_exception"); }
  };
  std::coroutine_handle<promise_type> h;
};

co f()
{
  try {
    throws_on_exit g;
    co_await std::suspend_always{};
    std::puts("resumed");
  } catch (...) {
    std::puts("catch in the body: runs inside destroy()");
  }
  std::puts("after the try: the body goes on after destroy()");
}

int main()
{
  co c = f();
  c.h.destroy();
  std::puts("destroy() returned");
}
```

Output with GCC 13 and 15, and Clang 18 and trunk, at `-O0` and `-O2`:

```text
catch in the body: runs inside destroy()
after the try: the body goes on after destroy()
destroy() returned
```

The body runs to its end for a coroutine that its owner asked to destroy. In stdexec 0.11, `std::execution::task`'s
`unhandled_stopped()` destroys the coroutine this way when an awaited sender completes with `set_stopped()`, and the
same program shape crashes.

The same program shape with stdexec 0.11.0 ends in a segmentation fault with GCC 13 and Clang 18, at `-O0` and `-O2`.
Without the throwing destructor it prints `stopped`:

```cpp
#include <stdexec/execution.hpp>
#include <cstdio>
#include <stdexcept>
struct throws_on_exit { ~throws_on_exit() noexcept(false) { throw std::runtime_error("dtor"); } };
struct no_affinity_env { using start_scheduler_type = stdexec::inline_scheduler; };
stdexec::task<int, no_affinity_env> f()
{
  try {
    throws_on_exit g;
    co_await stdexec::just_stopped();
    std::puts("resumed");
  } catch (...) {
    std::puts("catch in the body: runs inside destroy()");
  }
  std::puts("after the try: the body goes on after destroy()");
  co_return 1;
}
int main()
{
  auto r = stdexec::sync_wait(f());
  std::puts(r ? "value" : "stopped");
}
```

Every coroutine type that destroys suspended coroutines can meet it: the generator of the example in
[\[dcl.fct.def.coroutine\]] p10, left before its end; a task that is cancelled by destroying it; and every
`std::execution::task` that is stopped.

## Suggested resolution

Add to [\[dcl.fct.def.coroutine\]] p11, after "considered to be transferred out of the function ([stmt.dcl])":

> If the destruction of an object with automatic storage duration during this transfer exits via an exception, the
> function `std::terminate` is invoked ([except.terminate]).

and add the case to the list in [\[except.terminate\]].

`std::terminate` matches the treatment of a destructor that throws during stack unwinding, and `destroy()` is
typically called from destructors and `noexcept` completion paths, where no caller could handle the exception. The
alternative, that the exception propagates out of `destroy()` without entering any handler of the coroutine's body,
leaves the remaining objects of the coroutine undestroyed, or requires the implementation to go on destroying them with
an exception in flight.

[\[dcl.fct.def.coroutine\]]: https://eel.is/c++draft/dcl.fct.def.coroutine
[\[except.terminate\]]: https://eel.is/c++draft/except.terminate
