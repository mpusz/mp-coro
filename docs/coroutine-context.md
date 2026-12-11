# Coroutine context in the language: an experiment

Status: experiment on branch `feature/coroutine-context`, December 2026. Nothing here is proposed yet; the goal is
to explore the design, measure it, and have real code to discuss.

The branch emulates two designs for the stopped completion. The chosen one, **the awaiter signal**
(`experimental/resumed_stop.h`), resumes the coroutine and lets it unwind itself. The other, **the frame hook**
(`experimental/stop.h`, used by `context_task.h`), never resumes it; it came first, most measurements below were made
with it, and "Await time" says why it was set aside.

## The claim

C++20 coroutines left two things to libraries, and every library now solves them differently:

1. **Which allocator a coroutine frame comes from.** `promise_type::operator new` runs inside the call `f(args)`,
   before anyone awaits the result, so the callee cannot learn its caller's allocator. Today's channels are an
   `std::allocator_arg_t` parameter on every signature and call site (`std::execution::task`, P3552R3/P3980R1) or an
   ambient thread-local slot (Capy; P4506R0 proposes to standardize it as `std::pmr::get_current_frame_allocator()`).
2. **Cancellation.** A coroutine can return or throw; it cannot *stop*. `std::execution` added
   `promise.unhandled_stopped()` as what P2300R10 itself calls "a library extension of the coroutine promise
   interface"; a promise that lacks it makes a stopped sender call `std::terminate`. Capy reports a stop as an
   `error_code` that every level checks by hand.

These are **two different customization points, bound at different times and in different scopes**:

| | Frame allocator | Stop token, scheduler, stopped completion |
| --- | --- | --- |
| Bound when | the coroutine is *created* (`f(args)`) | the coroutine is *awaited* (`co_await`, `connect`) |
| Scope | the creating coroutine's frame | the awaiting chain |
| Why not the other way | at await time the frame already exists | at creation time the stop token may be the wrong one: `when_all(f(), g())` creates both children in the caller's context, then gives each its own token |
| Language support needed | a way for the callee's `operator new` to see the caller's context | a way for *any* coroutine to complete as stopped, signaled by the awaiter it is resumed from (`await_stopped()`) |

## What the user writes

```cpp
namespace ex = mp_coro::experimental;

// Declaration: one parameter, filled by the compiler at every call site (proposed intrinsic).
ex::task<int> leaf(int x, frame_context ctx = std::current_coroutine_context());

ex::task<int> middle(int x, frame_context ctx = std::current_coroutine_context())
{
  guard g;                                    // destroyed on every exit, a stop included
  co_await ex::stop_if_requested;             // a cancellation point: completes as stopped if a stop was requested
  co_return co_await leaf(x) + co_await leaf(x + 1);   // allocator and stop token flow automatically
}

ex::task<int> fallback(frame_context ctx = std::current_coroutine_context())
{
  if (auto v = co_await ex::stopped_as_optional(middle(1)))   // what a `stopped { }` handler would do
    co_return *v;
  co_return -1;
}

// Root: the allocator once, at creation; the stop token once, at the await.
auto r = ex::sync_await(fallback(frame_context{&arena}), stop_source.get_token());
// r is std::optional<int>: empty when the chain completed as stopped
```

The branch's version of this code, written without compiler support, is `example/context_task.cpp`, built on the
frame hook. In the branch the two halves are separate types: `frame_context` belongs to `basic_task` (frame hook);
the awaiter signal is `resumed::task`, which allocates with `operator new`. The user writes the same code for both.

`sync_await(t)` and `sync_await(t, token)` return `std::optional<T>` when `t` may complete as stopped (its awaiter
declares `await_stopped()`), and `T` otherwise. The optional is empty when the chain completed as stopped, whether
a stop was requested through `token` or an awaited operation decided to stop by itself (`just_stopped()`, for
example); `std::this_thread::sync_wait` returns `std::optional<std::tuple<Ts...>>` for the same reason. So
`sync_await` is itself an adaptor that handles the stop, and the token is only an extra argument. In the branch
the experimental task types always may stop; `mp_coro::sync_await` on the library's existing awaitables still
returns `T`.

The branch has no compiler support, so the caller writes what the compiler would generate
(`auto ctx = co_await ex::current_context;` once per body, then `co_await leaf(x, ctx)`). The compiler would pass the
context on without that extra await; with GCC the difference is measurable, see "Why GCC's emulation is slower". A declaration without the `frame_context` parameter **does not compile** (no viable `operator new`, no viable
promise constructor); the thread-local design silently allocates such a frame from the default resource instead.

## The proposed language rules (sketch)

### Creation time

- **[support.coroutine]**: `std::current_coroutine_context()`, like `std::source_location::current()`: in a default
  argument it is evaluated at the call site. In a coroutine whose promise `p` has `p.context()`, it yields a proxy
  convertible to the parameter's type from `p.context()`. Anywhere else it is **ill-formed**: a missing context must
  not compile, because a context silently lost would make the feature pointless.
- Consequences of that rule: roots (`main`, callbacks) and coroutines of other types (a `generator`) pass the context
  explicitly (`f(x, frame_context{&arena})`). A plain-function wrapper takes the context as a parameter and forwards
  it, or it does not compile. Defaulting the wrapper's parameter to `std::current_coroutine_context()` is optional: it
  only lets a coroutine call the wrapper without naming the context, because the default argument is evaluated in that
  coroutine (the `source_location` idiom). Default arguments do not survive a function pointer, `std::invoke`,
  `std::function` or `std::bind`; there the context is passed explicitly anyway.
- **[dcl.fct.def.coroutine]**: the optional promise member `context()`.
- Nothing else changes: the parameter reaches `operator new` and the promise constructor through today's parameter
  preview. No ABI change, because it is an ordinary parameter.
- A later, bigger step could make the parameter implicit, keyed on the return type, so declarations do not mention
  it either. That is implicit parameters plus an ABI change, and is out of scope here.

### Await time

The stopped completion is signaled by the awaiter (`experimental/resumed_stop.h`):

- **[expr.await]**: an awaiter may declare `bool await_stopped()` (except at the final suspend point). When that
  `co_await` produces its result, whether or not the coroutine suspended, and before `await_resume()`, the generated
  code asks `await_stopped()`. When it returns `true`, the coroutine completes as stopped: it calls the promise's
  `return_stopped()`, leaves every live scope as `co_return` does (the destructors run, no `catch` sees it), and goes
  on to `final_suspend`.
- **[dcl.fct.def.coroutine]**: the optional promise member `return_stopped()`. A coroutine completes in one of three
  ways: return, exception, stopped. Awaiting an awaiter that declares `await_stopped()` in a coroutine whose promise
  has no `return_stopped()` is **ill-formed**, for the same reason as a missing context: a stop silently turned into
  something else would make the feature pointless. Such a coroutine awaits through an adaptor that handles the stop
  (`stopped_as_optional`), whose awaiter does not declare `await_stopped()`, or, if its promise has
  `unhandled_stopped()`, through `as_sender`.
- How a stop travels up: the leaf that observes it records it in its awaiter, which lives in the frame, and calls
  an ordinary `resume()`; the coroutine unwinds and completes as stopped; at `final_suspend` it transfers to its
  parent, whose task awaiter's `await_stopped()` reads the child's promise, and the parent does the same. The first
  adaptor that handles the stop ends it; a root that does not handle it reports it (`sync_await` returns an empty
  `optional`).
- Nothing else changes: no member of `std::coroutine_handle<>`, no change to the frame layout, so **no ABI change**.
  A leaf that holds only a `std::coroutine_handle<>` can signal a stop, because it only needs `resume()`. An awaiter
  that cannot stop does not declare `await_stopped()` and costs nothing.
- **Later**: a `stopped { }` handler block (D4482R0 placeholder syntax) and asynchronous cleanup (`co_await` in
  handlers, P1662R0's `co_using`). Emulated here only by the `stopped_as_optional` adaptor. Because the coroutine is
  resumed, both can run in the coroutine's own body.

**The alternative set aside: the frame hook** (`experimental/stop.h`). `unhandled_stopped()` becomes a core promise
hook, reached through a new `std::coroutine_handle<>::set_stopped()` (Lewis Baker's `set_done()` of P1662R0); the
stopped coroutine is never resumed, its owner destroys the frame, and the hook returns the coroutine to run next. This
is today's `std::execution` model made a language feature. It was set aside even before counting the ABI break that
a new entry in the frame would be:

- the stopped coroutine cannot handle its own stop (no `stopped { }` block, no `co_await` in a handler); only a
  separate frame or adaptor above it can;
- "stopped" as the outcome of one await, passed on as the body's own completion, is what D4471R0 gives an
  asynchronous function, and the awaiter signal has the same meaning;
- the destructors run when the owner destroys the frame, not at the moment of the stop.

The choice rests on these differences in what the user can do, not on speed. Comparing the speed of the two needs
both rules implemented in a compiler built from the same base; the emulations in section D measure library code
standing in for the compiler, not the designs.

### What the emulation in this branch does and does not show

| Language feature | In the branch | Missing without the compiler |
| --- | --- | --- |
| `std::current_coroutine_context()` default argument | `co_await ex::current_context` + explicit argument | Clean call sites |
| `promise.context()` | `AllocPolicy::context()` | none |
| Await-time context | awaiter templated on the caller's promise type | Works only through typed handles |
| `await_stopped()` asked after every resumption | `resumed::task`'s `await_transform` wraps every awaiter that declares it | Works only inside promises that do the same |
| Leaving the body as `co_return` does | the wrapper throws `stop_unwind`, the promise's `unhandled_exception()` recognizes it | A `catch (...)` in the body sees the stop; an exception per level. `bench/cancel_bench.cpp` also hand-writes the generated code, without the exception |
| `return_stopped()` | the promise's `stopped` flag | none |
| Ill-formed without `return_stopped()` | in a promise that does not ask `await_stopped()`, a task's awaiter throws `operation_stopped`; a leaf awaiter loses the stop silently | The compile error |
| `stopped { }` | `co_await resumed::stopped_as_optional(child)` | Handling around several awaits at once |

## Compared with Capy and Corosio (Vinnie Falco's design)

Capy sources read at `cppalliance/capy` `b2c6d83` (2026-12-09).

### What the user sees

| | Capy | This experiment |
| --- | --- | --- |
| Declaration | `task<T> f(socket&)` | `task<T> f(socket&, frame_context = std::current_coroutine_context())` (today: explicit parameter) |
| Call site | `co_await f(s)` | `co_await f(s)` (today: `co_await f(s, ctx)`) |
| Launch | `run_async(ex, token)(f(s))`: the wrapper sets the thread-local slot in its constructor, before `f(s)` is evaluated | `sync_await(f(s, frame_context{&arena}), token)`: the context is an argument |
| Forgetting the allocator | compiles; the frame silently comes from the default resource (P4506R0 §5) | does not compile |
| Creating a task outside the launcher (`auto t = f(s);` first) | compiles; wrong allocator, silently | the argument is still required |
| Seeing a stop | the awaited I/O completes with `error::canceled`; the body checks `ec` and returns, at every level | `co_await stop_if_requested` or a stoppable leaf; the chain unwinds by itself |
| Handling a stop | `if (ec == cond::canceled) ...` | `co_await stopped_as_optional(...)` (a `stopped { }` block with the language) |
| Awaiting a foreign awaitable | must satisfy `ContextAwaitable` (two-argument `await_suspend`), else a compile error | any awaitable; it sees the stop token only if it reads the typed promise |

### What happens underneath

| | Capy | This experiment |
| --- | --- | --- |
| Frame allocator channel | one `thread_local memory_resource*`, written by every launcher, by `initial_suspend`'s `await_resume` of every task, and on every resumption by the `ContextAwaitable` machinery; any other `resume()` must go through `safe_resume` | one parameter per call; the promise stores it (one pointer); no thread-local |
| Freeing a frame | resource pointer in a footer behind the frame | the same footer |
| Await-time context | `await_context const*` passed to `await_suspend(h, env)`, stored in the child's promise | an `inplace_stop_token` (one pointer) and a stopped handler (function pointer + argument) set by the awaiter in the child's promise |
| Stopped | not a completion: a stop is a value (`error_code`); each level resumes and returns. The `early-quitter` example (Steve Gerbino) builds an exception-free stop as a separate coroutine type that hands its operations an extra "gate" coroutine frame, walks up to the topmost quitter, and turns the stop back into a `canceled` value at the first non-quitter | a third completion: each level is resumed, sees the stop through `await_stopped()`, unwinds and completes as stopped, up to the first handler; no extra frame |
| Why Capy needs the gate | `await_suspend` gets `std::coroutine_handle<>`, which cannot reach a promise hook | no promise hook is reached through a handle: the leaf calls `resume()` and its awaiter carries the stop; what a library cannot do is resume the body and leave it without an exception, and the language rule does that |

Capy's own `early-quitter` example is the strongest argument for the language rule: the same people who built the
library protocol needed an extra frame per level and a conversion back to a value to get exception-free stopping.

## Integration with `std::execution`

- **Awaiting a sender from these coroutines.** The sender's awaiter records `set_stopped` in itself and resumes the
  coroutine; its `await_stopped()` returns `true`, and the coroutine unwinds as from any other stop. This is a
  different awaiter from today's `std::execution::as_awaitable`, which calls the promise's `unhandled_stopped()` and
  never resumes the coroutine; that protocol keeps working for the promises that have the hook. The promise's
  environment (`get_env`) would answer `get_stop_token` from the await-time context and `get_frame_allocator`
  (P4223R2) from `context()`.
- **Using these coroutines as senders.** The wrapper's `start()` gives the task its own `inplace_stop_source` and
  forwards the receiver's stop request (`get_stop_token(get_env(rcvr))`) to it; every completion reaches the wrapper
  through the task's `final_suspend`, which transfers to a completion frame that calls `set_value`, `set_error` or
  `set_stopped`. The frame allocator cannot
  come from the receiver: the frame already exists when `connect` runs. At this one boundary the allocator is passed
  explicitly, read from the environment first:
  `read_env(get_frame_allocator) | let_value([x](auto a) { return as_sender(f(x, frame_context{a.resource()})); })`.
  Ian Petersen's D4471R0 removes that boundary by allocating at `connect`, but only for functions returning
  `std::execution::function`, which are not promise-based coroutines.
- **`std::execution::task` (C++26).** It implements `unhandled_stopped()` and keeps working unchanged: the awaiter
  signal adds a protocol and removes none. It could adopt the new one by adding `return_stopped()` and a sender
  awaiter that resumes and reports through `await_stopped()`. It could also accept a `frame_context` parameter (one
  more `operator new` overload, additive) so that users stop forwarding `allocator_arg_t`. What it cannot shed after C++26 is its `Env` template parameter,
  which also carries the scheduler and error types; P4089R2 argues that `Env` in the type fragments task types. The
  experiment shows the frame allocator and the stop token do not need to be in the type: one binds through a call
  parameter, the other through the typed await. A single-parameter task in a later standard needs in addition a
  type-erased scheduler for affinity and a fixed error channel (`exception_ptr`).

### In the branch (with stdexec)

Both directions exist for both designs, against NVIDIA stdexec 0.11.0 (from ConanCenter,
`conan create . -o "&:with_stdexec=True"`).

For the awaiter signal, `experimental/resumed_stop_stdexec.h`, checked by `example/resumed_stop.cpp` and
`test/resumed_stop_test.cpp`:

- `co_await sndr` in a `resumed::task` uses the branch's own sender awaiter, not `stdexec::as_awaitable`: its
  `set_stopped()` sets a flag in the awaiter and resumes the coroutine, and `await_stopped()` unwinds it
  (`just_stopped()` in the example).
- `as_sender(t)` on a `resumed::task`: all three completions arrive through the task's `final_suspend`, so the
  operation has one completion path, through one extra coroutine frame per operation, as in the frame-hook adaptor.
  The example runs it inside `when_all` with a failing sibling, whose stop request
  unwinds the task.

For the frame hook, `experimental/stdexec_interop.h`, checked by `example/stdexec_interop.cpp` under ASan, UBSan and
TSan:

- `co_await sndr` in a task goes through `stdexec::as_awaitable`; `just_stopped()` makes the task complete as
  stopped through its `unhandled_stopped()`, with no exception, and `read_env(get_stop_token)` sees the task's
  `inplace_stop_token` through `promise.get_env()`. The task's promise knows nothing about stdexec: it finds
  `await_transform_hook` and `env_query` by argument-dependent lookup.
- `as_sender(t)` completes with the value, `set_error(exception_ptr)` or `set_stopped()`, also on another thread
  (`starts_on`). A stop from the receiver (`when_all` with a failing sibling, a stop source on another thread) is
  forwarded to the task's own `inplace_stop_source` and unwinds the suspended chain as stopped. The completion is
  delivered after `request_stop()` returns, because the receiver may destroy the operation, and the stop source with
  it, inside the completion. The adaptor needs one extra coroutine frame per operation, as a continuation, because
  the task's `continuation` is a `std::coroutine_handle<>`.

## Measurements

Method: `bench/context_bench.cpp`, chains of `depth` nested `co_await f(...)` calls; every coroutine
`[[gnu::noinline]]` to model separately compiled code. One run prints, for every cell, the best of 15 repetitions;
the tables give the median of 7 runs and, in brackets, their minimum and maximum. The number in parentheses is
global-heap allocations per chain.

Environment (2026-12-10): Intel Core Ultra 9 285H, WSL2 (kernel 6.18.58.1-microsoft-standard-WSL2), the benchmark
pinned to one core (`taskset -c 4`); before every run a script waited until Windows was below 20% CPU
(measured 7–19%) and the WSL 1-minute load below 0.6, with no builds or other benchmarks running. Compilers: GCC 15.2
(libstdc++) and Clang 23.1.7 (libstdc++), CMake `Release` (`-O3 -DNDEBUG -std=c++23`, no GNU extensions). The stop
token is the non-allocating `inplace_stop_token`. stdexec 0.11.0 from ConanCenter for section D. Run-to-run spread is
within about 10% (earlier runs, on a busy machine and with `std::stop_token`, varied by up to 30%).

### HALO

`bench/halo_check.cpp`: a three-level chain (four frames) with inlining allowed. Clang 23 elides all four frames
of the experimental task and of `mp_coro::task`, so no allocator is involved at all. GCC 15 elides none. The
allocator problem is about the calls the compiler cannot see through, so the benchmark disables inlining.

## Results

### A. Creation-time context: ns per coroutine call

The three channels allocate from the same bump arena; "default new" is glibc `malloc`. The legacy chain needs one more
frame (an experimental root to run it inline). "Caller context, emulated" is what the branch's users write today
(`co_await ex::current_context` in every body, then the context as an explicit argument); "passed on" is what the
compiler would generate for `std::current_coroutine_context()` in a default argument: the caller's context handed
straight to the callee, with no await in between.

GCC 15.2:

| depth | legacy mp_coro::task | default new | allocator_arg | thread_local | caller context, emulated | caller context, passed on |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 12.1 [11.5–12.3] (3) | 14.1 [13.5–14.5] (2) | 8.2 [8.0–8.3] (0) | 8.5 [8.2–8.7] (0) | 8.7 [8.3–9.1] (0) | 8.3 [7.9–8.5] (0) |
| 4 | 11.9 [11.3–12.1] (6) | 14.3 [13.6–14.4] (5) | 8.4 [8.2–8.7] (0) | 8.7 [8.3–8.9] (0) | 9.8 [9.3–10.8] (0) | 8.5 [8.1–8.7] (0) |
| 16 | 12.4 [12.3–12.7] (18) | 15.6 [15.4–16.0] (17) | 10.5 [10.1–10.9] (0) | 9.9 [9.5–10.1] (0) | 11.6 [10.8–12.3] (0) | 10.0 [9.4–10.4] (0) |
| 64 | 18.7 [18.5–18.8] (66) | 22.6 [22.3–22.8] (65) | 9.8 [9.6–10.0] (0) | 9.7 [9.5–10.0] (0) | 10.5 [10.3–11.1] (0) | 9.7 [9.6–10.0] (0) |

Clang 23.1:

| depth | legacy mp_coro::task | default new | allocator_arg | thread_local | caller context, emulated | caller context, passed on |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 11.9 [11.8–14.5] (3) | 12.2 [11.9–12.2] (2) | 6.3 [6.0–6.7] (0) | 6.4 [6.2–6.4] (0) | 6.1 [6.0–6.2] (0) | 6.2 [6.1–6.2] (0) |
| 4 | 11.9 [11.8–12.0] (6) | 12.6 [12.4–12.7] (5) | 6.4 [6.3–6.6] (0) | 6.6 [6.5–6.6] (0) | 6.3 [6.2–6.5] (0) | 6.3 [6.3–6.4] (0) |
| 16 | 12.2 [12.1–12.5] (18) | 13.3 [13.1–13.6] (17) | 7.9 [7.5–8.4] (0) | 7.5 [7.2–7.9] (0) | 8.1 [7.9–8.4] (0) | 8.1 [7.5–8.2] (0) |
| 64 | 18.3 [18.1–18.5] (66) | 20.5 [20.0–21.1] (65) | 7.7 [7.6–8.0] (0) | 7.6 [7.4–7.7] (0) | 7.7 [7.6–8.0] (0) | 7.9 [7.6–8.0] (0) |

**Reading:** all channels cost 8–12 ns per call with GCC and 6–8 ns with Clang, against 12–23 ns for `malloc` and
12–19 ns for today's `mp_coro::task`; all of them remove every global allocation. With Clang every channel, the
emulation included, is within 0.6 ns of the others at every depth. With GCC the emulated caller context is 0.5–1.4 ns
per call slower than `allocator_arg_t`; the context passed on, as the compiler would generate it, is within 0.5 ns of
`allocator_arg_t` at every depth, inside the run-to-run ranges. The thread-local policy here writes the slot only when
a child completes; Capy also writes it in every task's `initial_suspend`, so this is a lower bound for the
thread-local design.

### Why GCC's emulation is slower

Frame size of one link of each chain, in bytes as allocated (the experimental policies add an 8-byte footer that
records the resource):

| compiler | legacy mp_coro::task | default new | allocator_arg | thread_local | caller context, emulated | caller context, passed on |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GCC 15.2 | 80 | 128 | 152 | 136 | 168 | 152 |
| Clang 23.1 | 72 | 112 | 128 | 120 | 120 | 128 |

The emulated body has one more `co_await` (`ex::current_context`). It never suspends, but GCC keeps it as one more
suspend point: the frame is 16 bytes larger (168 against 152), and the resume function (`.actor`) has one more state
to dispatch on (198 instructions against 188 for the `allocator_arg_t` chain). With Clang the emulated frame is not
larger (120 bytes, 8 fewer than `allocator_arg_t`) and its time is the same. The "passed on" chain has no such await: with GCC its frame and its `.actor` are the same size as those of `allocator_arg_t`, and so
is its time. The intrinsic removes the gap, because it lets the compiler pass the caller's context without an await;
the cost was in the emulation, not in the design.

### B. Cancelling a chain whose leaf sees the stop: ns per cancelled chain

Measured with the frame hook; section D adds the awaiter signal.

GCC 15.2:

| depth | exception (today) | stopped completion (frame hook) | ratio |
| ---: | ---: | ---: | ---: |
| 1 | 1267 [1250–1286] | 26.7 [26.5–27.0] | 47× [47–48] |
| 4 | 2598 [2548–2648] | 66.4 [65.7–67.0] | 39× [38–40] |
| 16 | 7926 [7852–8025] | 255 [255–257] | 31× [31–31] |
| 64 | 29773 [29457–30441] | 1387 [1381–1397] | 21× [21–22] |

Clang 23.1:

| depth | exception (today) | stopped completion (frame hook) | ratio |
| ---: | ---: | ---: | ---: |
| 1 | 1320 [1304–1324] | 22.3 [22.2–22.3] | 59× [58–60] |
| 4 | 2528 [2515–2561] | 56.0 [54.6–56.7] | 45× [45–46] |
| 16 | 7454 [7306–7498] | 203 [201–209] | 37× [36–37] |
| 64 | 27622 [27249–28094] | 1255 [1250–1378] | 22× [20–22] |

**Reading:** completing as stopped is 21–59 times cheaper than cancelling with an exception that every level rethrows
(which is what a promise storing `exception_ptr` does). The ratio falls with depth because both pay for creating and
destroying the frames; the exception adds about 0.4 µs per level.

### C. The price of cancellation support when nothing is cancelled: ns per coroutine call

GCC 15.2:

| depth | no stop check | `stop_if_requested` in every frame | + live stop token |
| ---: | ---: | ---: | ---: |
| 1 | 14.1 [14.0–14.8] | 14.4 [14.2–16.0] | 14.3 [14.2–14.5] |
| 4 | 14.4 [14.2–14.6] | 14.6 [14.5–14.7] | 14.5 [14.3–14.8] |
| 16 | 15.7 [15.6–16.0] | 15.8 [15.5–16.4] | 15.7 [15.5–16.3] |
| 64 | 22.5 [22.3–22.8] | 22.6 [22.3–22.9] | 22.6 [22.3–23.1] |

Clang 23.1:

| depth | no stop check | `stop_if_requested` in every frame | + live stop token |
| ---: | ---: | ---: | ---: |
| 1 | 12.1 [12.0–12.3] | 12.4 [12.2–12.4] | 12.3 [12.2–12.5] |
| 4 | 12.5 [12.5–12.6] | 12.8 [12.8–12.9] | 12.9 [12.8–12.9] |
| 16 | 13.5 [13.3–13.6] | 14.1 [14.0–14.2] | 14.1 [14.0–14.2] |
| 64 | 20.3 [20.1–20.8] | 21.0 [20.3–21.6] | 20.9 [20.0–23.4] |

**Reading:** `stop_if_requested` in every frame and a live stop token cost at most 0.7 ns per call (Clang, depths 16
and 64) and at most 0.3 ns with GCC: the check is one load of `stop_requested()` in `await_ready`, and the token is
one pointer copied at the await.

### D. Cancellation against the mechanisms in use today: ns per chain

`bench/cancel_bench.cpp`: the same chain of `depth` nested awaits (`depth + 1` coroutines, frames from `malloc`), whose
leaf observes a cancellation and reports it to the root in four ways:

- **exception:** the leaf throws, every level rethrows (a promise storing `exception_ptr`);
- **`error_code` as a value**, Capy's style: the leaf returns `errc::operation_canceled` in an `{error_code, value}`
  result, and every level checks it and returns it (`if (r.ec) co_return r;`);
- **`std::execution::task`** (P3552, as implemented by stdexec's `stdexec::task`): the leaf awaits
  `just_stopped()`, every level completes as stopped through `unhandled_stopped()`, the root is `sync_wait`;
- **stopped completion (frame hook)**: the leaf's `co_await stop_if_requested` sees the stop token,
  `unhandled_stopped()` up to the root.

The first, second and fourth use this branch's task type, so they differ only in how the cancellation travels;
`std::execution::task` is a different task type and a different root, so its column also contains those differences.
Each cell is the chain cancelled, then the same chain completing with a value, then the cancelled chain per coroutine.

GCC 15.2:

| depth | exception | `error_code` (Capy) | `std::execution::task` | stopped completion |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 1227 [1200–1252] / 21 / 613 | 27.9 [27.5–28.3] / 27.8 / 13.9 | 64.0 [63.7–69.1] / 66.6 / 32.0 | 22.3 [22.0–22.7] / 21.6 / 11.2 |
| 4 | 2511 [2503–2557] / 58 / 502 | 61.5 [60.2–63.2] / 69.1 / 12.3 | 100 [99–105] / 107 / 20.0 | 59.4 [58.6–60.8] / 58.2 / 11.9 |
| 16 | 7836 [7671–7999] / 217 / 461 | 216 [211–225] / 242 / 12.7 | 281 [279–286] / 304 / 16.5 | 205 [200–220] / 212 / 12.1 |
| 64 | 29667 [29428–29969] / 1277 / 456 | 1293 [1285–1304] / 1369 / 19.9 | 1414 [1406–1430] / 1524 / 21.7 | 1274 [1266–1295] / 1285 / 19.6 |

Clang 23.1:

| depth | exception | `error_code` (Capy) | `std::execution::task` | stopped completion |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 1513 [1449–1558] / 16 / 757 | 18.9 [18.4–19.1] / 18.5 / 9.4 | 65.2 [62.4–66.0] / 66.3 / 32.6 | 15.4 [14.7–15.5] / 16.9 / 7.7 |
| 4 | 3457 [3250–3543] / 38 / 691 | 43.7 [43.0–44.3] / 53.7 / 8.7 | 104 [99–105] / 109 / 20.7 | 37.0 [36.0–37.8] / 38.7 / 7.4 |
| 16 | 11465 [10815–11708] / 173 / 674 | 174 [171–178] / 203 / 10.2 | 300 [289–308] / 322 / 17.7 | 156 [152–159] / 176 / 9.2 |
| 64 | 43581 [41808–44523] / 1056 / 671 | 1060 [1016–1068] / 1138 / 16.3 | 1427 [1362–1438] / 1504 / 22.0 | 1054 [1011–1069] / 1084 / 16.2 |

**Reading:**

- Only the exception makes cancelling cost more than completing: 0.44–0.75 µs per coroutine. In the other three
  columns the cancelled chain is as fast as the completed one (within about 1 ns) or faster, because it skips the
  work after the leaf.
- `error_code` as a value is 0.1–2.7 ns per coroutine slower than the stopped completion (1–25%), most at small
  depths: the result is larger and every level checks it.
  The difference between them is not speed: with `error_code` every level must check and return the error by hand,
  and the error travels in the value type; with the stopped completion no level writes anything and the value type
  stays `int`.
- `std::execution::task` costs about 40–50 ns more per chain at depth 1 (its `sync_wait` root and a heavier task), and
  1.6 ns (GCC) to 5 ns (Clang) more per extra coroutine. Its stopped path is no slower than its value path, so the
  extra cost is in the task type and the root, not in `set_stopped`: the mechanism is the same as this branch's.

**The awaiter signal.** `bench/cancel_bench.cpp` has two more columns: the emulation (`resumed::task`, an exception
per level) and the code the compiler would generate, hand-written with a minimal task (the caller reads the child's
stopped flag after the resumption and leaves like `co_return`). They were added after the measurements above and have
so far run only on a busy machine (2026-12-11, load average about 30, so not in the tables): there the generated
form cancelled a chain as fast as the frame hook or faster at every depth up to 16, with both compilers, and the
emulation cost the same order as the exception column.

## The stop token

The stop token is `inplace_stop_token` ([stoptoken.inplace], C++26): a token is one pointer to the root's
`inplace_stop_source`, and a stop callback is an intrusive list node inside the awaiting leaf, so neither a request nor
a registration allocates and copying a token touches no reference count. `std::stop_token` would allocate the shared
state in `std::stop_source` and pay an atomic increment and decrement for every copy. libstdc++ 15 and 16 and libc++ 23
do not ship `std::inplace_stop_token` yet, so `experimental/inplace_stop_token.h` implements it in the library (the
standard types are used when `__cpp_lib_senders` is defined). `test/inplace_stop_token_test.cpp` checks it, also
under ThreadSanitizer.

## Bugs found on the way

ASan found two pre-existing lifetime bugs in `mp_coro`, fixed on `main` before this branch:

- `sync_await` returned a reference into the frame it had just destroyed (`1827694`);
- `make_task` and `when_all` kept a reference to a temporary awaitable in the coroutine frame (`b4c7d6f`).

## Files

- `src/include/mp-coro/experimental/frame_context.h`: `frame_context`, the four allocation policies.
- `src/include/mp-coro/experimental/resumed_stop.h`: the awaiter signal: `resumed::task`, `stopped_as_optional`,
  `until_stopped`, `sync_await(t, token)`.
- `src/include/mp-coro/experimental/resumed_stop_stdexec.h`: the awaiter signal and senders (needs stdexec).
- `src/include/mp-coro/experimental/stop.h`: the frame hook, `stop_if_requested`, `until_stopped`, the stop token.
- `src/include/mp-coro/experimental/inplace_stop_token.h`: `inplace_stop_source`, `inplace_stop_token`,
  `inplace_stop_callback` (C++26), until the standard library ships them.
- `src/include/mp-coro/experimental/context_task.h`: `basic_task`, `task`, `stopped_as_optional`,
  `sync_await(t, token)`.
- `src/include/mp-coro/experimental/stdexec_interop.h`: tasks awaiting senders, `as_sender` (needs stdexec).
- `example/stdexec_interop.cpp`, `example/resumed_stop.cpp`: the interoperation of each design, the second also
  comparing the three ways for "stopped" to travel (built when stdexec is found).
- `test/resumed_stop_test.cpp`: the awaiter signal.
- `example/context_task.cpp`: a checked walk-through (GCC and Clang, also under ASan, UBSan and TSan).
- `test/inplace_stop_token_test.cpp`: the stop token, including concurrent registration and stop requests.
- `bench/context_bench.cpp`: the measurements; `bench/halo_check.cpp`: the HALO check.
