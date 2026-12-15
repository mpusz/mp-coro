# Adopting the proposal in a coroutine library

Part of [Coroutine context and the stopped completion](README.md).

For the authors of a task type. The goal is that users can write their logic in coroutines and the control flow in
senders, and lose as little as possible against the same logic written with senders. This page says what a task type
adds to adopt the proposal, what it gains, and how it keeps its two costs, the stop and the frame allocation, small.
There are two stages. In the first, the coroutines only await other coroutines and plain awaitables, and the proposed
features are used as they are. In the second, they also await senders and are awaited by them. That stage needs no new
feature, and its main recommendations, a task that is a sender and a shared stop token type, work in C++26 as well;
`std::execution::task` already follows the most important one, being a sender itself. They matter for a library whose
task type is not yet a sender. In `mp_coro`, before they were applied, a group of tasks took up to 2.8 times as long as
`mp_coro`'s own group.

`mp_coro` is the reference implementation. Its `task<T>`, groups and bridge to stdexec 0.11 are where every
recommendation here was tried, and every number comes from [Measurements](measurements.md).

## Stage 1: coroutines with coroutines

### What a task type adds

The rows are independent of each other, so a task type takes only the ones it needs.

| To | Its promise adds | Its task's awaiter adds |
| --- | --- | --- |
| allocate its frames from the caller's context | a constructor or `operator new` that finds the `frame_context` among the parameters, and an `operator delete` that reads the footer: the candidate [`frame_context_promise`](proposal.md#frame_context_promise-a-candidate-for-a-separate-library-only-proposal), reusable as is | |
| pass its context on to the coroutines it creates | `context()` | |
| give a stop token to what it awaits | `get_env()` answering `get_stop_token` (and `get_allocator`), as `std::execution::task`'s promise already does | |
| be cancelled by whoever awaits it | | an `await_suspend` that takes `std::coroutine_handle<P>` instead of `std::coroutine_handle<>`, reads `get_stop_token(get_env(h.promise()))` and hands the token to its own promise |
| complete as stopped | `return_stopped()`, which records the stop | `await_stopped()`, which reads it |

[The protocol without a library](proposal.md#example-the-protocol-without-a-library) shows the last row and `context()`
in about 20 lines. In `mp_coro` the whole change of `task.h`, without the emulation, is two base classes, a
constructor that requires a `frame_context` parameter, an `await_suspend` that became a template and hands the token on
in three lines, and a one-line `await_stopped()`. A user's coroutine changes by one parameter in its declaration, and
its call sites do not change.

### What it gains

- The frame allocator reaches every callee, with nothing at the call sites and no thread-local. It is as fast as
  `allocator_arg_t` and a thread-local slot, within about a nanosecond: 11 to 13 ns per call, against 20 to 32 ns from
  the global heap, with no global allocation in the whole chain.
- A dropped context can be a compile error. A task type that requires the parameter (a `static_assert` in the
  promise constructor, or the *Mandates* of `frame_context_promise`) rejects a coroutine declared without it ([Compiler
  Explorer][ce-6-error-missing-context]), and the language rejects a plain function that uses the default argument.
- A stop costs what a returned value costs, as with `unhandled_stopped()`. A stop through a chain of 64 coroutines takes
  1.8 µs, about the same as completing it with a value, and no level has code for it. Resuming and unwinding each body
  costs no more than destroying it from outside.
- A cancellation point costs nothing measurable when no stop has been requested, with or without a live token.
- Coroutines of other libraries that adopt the proposal pass the context and the stopped completion to and from this
  one, `std::execution::task` included once it adopts it.
- The language adds no bytes to a frame. The promise stores what the task type needs: in `mp_coro`, the resource
  pointer, the stop token and a stopped flag.

### Keep the frame allocation cheap

A frame allocation is the cost of a coroutine that a sender pipeline the compiler sees in full does not pay (see [The
same logic as coroutines and as senders](measurements.md#the-same-logic-as-coroutines-and-as-senders)). Per call,
`mp_coro::task` took 18 to 20 ns with its frame from the global heap, 10 to 13 ns from an arena as the caller's context,
and 6 to 8 ns where the compiler elided the frame. Senders type-erased per function, as code compiled separately needs
them, took 54 to 74 ns.

- **Give the root an arena or a pool.** With the caller's context, every frame of the chain comes from the resource the
  root names, without any help from the optimizer. A bump arena reset per request is the cheapest.
- **Let the compiler elide frames.** A coroutine whose frame is created, awaited and destroyed in its caller can be
  allocated in the caller's frame (HALO). The task's awaiter and destructor have to be visible to the compiler, and the
  handle must not escape. Clang, both the prototype and unmodified Clang 22, elides every frame of `mp_coro::task` in a
  tree of inlinable calls, and no frame of `std::execution::task` in the same tree. GCC 15 elides none. So check it
  with the task type and the compilers that matter: count the allocations of an inlinable tree of calls.
- **Allocate only where a frame lives on.** A coroutine that is spawned or returned outlives its caller and cannot be
  elided.

### Choices left to the task type

- **Require the context parameter.** Recommended. Otherwise a coroutine declared without it silently uses the default.
- **Where a stop can take effect.** A leaf that is cancelled completes as stopped, and every level above it unwinds with
  no code written. Code that computes between two awaits, or that should not start new work after a stop, awaits a
  cancellation point. A task type could also make every `co_await` a cancellation point. We recommend against it (see [A
  cancellation point at every `co_await`](alternatives.md#a-cancellation-point-at-every-co_await)).
- **The stop token type.** Store the one the code around it uses, which with `std::execution` is
  `std::inplace_stop_token` (see [Stage 2](#share-the-stop-token-type)). A token of another type is forwarded through an
  `inplace_stop_source` that the awaiter owns. A stop callback may complete an operation inside `request_stop()`, so the
  owner of a stop source must not let that completion destroy it while `request_stop()` still runs. AddressSanitizer
  found that case in `mp_coro`'s own `when_all`.
- **Groups.** `when_all` with the semantics of `std::execution::when_all` (an operation that fails or stops asks the
  others to stop; the first exception wins, then stopped, then the values), and a group that may stop only if one of
  its operations may. A stopped completion makes `when_any` cheap: the losers unwind as stopped instead of throwing.
- **Roots.** A synchronous root can return `T` when the awaited operation cannot stop, and `std::optional<T>` only when
  it may, with the trait [whether an awaitable may stop](proposal.md#whether-an-awaitable-may-stop).
- **Handling a stop in the body.** Until a `stopped { }` block exists, an adaptor handles the stop of one await
  (`stopped_as_optional(t)` gives an empty optional). Its awaiter cannot stop, so a coroutine whose promise has no
  `return_stopped()` can await it too.

### Coroutine types that adopt nothing

[Meeting a coroutine type that adopts nothing](proposal.md#meeting-a-coroutine-type-that-adopts-nothing) lists the
cases. For the task type they mean: a coroutine of another type creates a task with an explicit context
(`f(x, frame_context{})` for `operator new`); it awaits a task that may stop through an adaptor that handles the stop;
and a task creates a coroutine of another type through that type's own channel, for example `allocator_arg_t` with an
allocator built from its context's resource.

### Without the language features: what a library pays

A library can get the same behavior without the language features, and `mp_coro` does: with the macros
`MP_CORO_LANG_COROUTINE_CONTEXT` and `MP_CORO_LANG_AWAIT_STOPPED` set to `0` it emulates both on any C++23 compiler. The
emulation is not a step towards adoption. It shows what a library pays for the same semantics, a stopped body that
leaves its scopes itself, without the language features:

| Language feature | What a library does without it | What is lost |
| --- | --- | --- |
| `std::current_coroutine_context()` in a default argument | `f(x, co_await current_context)` at every call | clean call sites; a plain function that drops the context compiles |
| the check of `await_stopped()` after every resumption | the promise's `await_transform` wraps every awaiter that may stop and checks in `await_resume()` | only awaits through the library's own promises are checked |
| `return_stopped()`, then leaving the body | the wrapper calls `return_stopped()` and throws an exception that `unhandled_exception()` recognizes | a `catch (...)` in the body is entered by a stop |
| ill-formed without `return_stopped()` | a task's `await_resume()` throws in a coroutine that does not check `await_stopped()` | the compile error becomes a run-time error |

The only way a library can make a resumed body leave its scopes is an exception, so in the emulation a stop costs what
an exception costs: about 100 times as much as with the feature for one level, and 48 times for a chain of 64. That is
the price of the semantics, not of C++26 as it is. A library that gives the semantics up and ends a stopped coroutine
from outside with `unhandled_stopped()`, as `std::execution::task` does, needs no exception and is as fast as the
feature ([measurements](measurements.md#cancellation-allocation-and-the-boundary-with-senders)); its stopped bodies
never run again. In the emulation every other exception that leaves a task is rethrown once more per level, which more
than doubles its cost, and `when_any` of 16 operations, which stops the losers, takes 21 µs instead of 1.3 µs. The paths
without a stop or an exception are within 7 percent of the language build (see [Without the language
features](measurements.md#without-the-language-features)).

## Stage 2: coroutines with senders

C++26 already has every protocol this stage uses: `as_awaitable` makes a sender awaitable, `connect-awaitable` makes an
awaitable a sender, and the stop token and the allocator travel through `get_env`. The proposal adds the stopped
completion to the first two (see [`std::execution`](execution.md)). What remains is cost, for a task type that is not a
sender. A coroutine that awaits a standard algorithm over such tasks crosses the boundary twice: each task becomes a
sender through a bridge with a coroutine frame per operation, as `connect-awaitable` has, and the algorithm becomes an
awaitable again. Through `mp_coro`'s earlier bridge of that kind, `stdexec::when_all` of 16 tasks took 1044 ns, against
378 ns for `mp_coro`'s own group. If that cost stayed, every coroutine library would need its own copy of every
algorithm, as Capy has.

The recommendations below remove it. With the first two, `std::execution`'s algorithms over tasks cost what native
groups cost:

| ns per group, n operations | n = 2 | n = 4 | n = 16 |
| --- | ---: | ---: | ---: |
| `mp_coro::when_all` (native) | 64.4 | 111.5 | 377.7 |
| `stdexec::when_all` over a generic bridge (a frame per task) | 135.8 | 257.4 | 1043.6 |
| `stdexec::when_all` over tasks that are senders, a shared token type | **58.2** | **101.0** | **388.3** |
| the same, with a token type of the library's own | 107.3 | 196.4 | 809.7 |
| `stdexec::when_all` of `std::execution::task`s, for reference | 109.4 | 156.3 | 423.7 |

For `when_any` of 16 the native group takes 1309 ns, `exec::when_any` over the bridge 2381 ns, and over tasks that are
senders 1240 ns.

### Make the task a sender with no frame of its own

A task type that is a sender is connected directly. An awaitable that is not one goes through `connect-awaitable`,
which adds a coroutine frame. The connected task also needs no coroutine of its own: the operation state holds the task
and the receiver, the promise holds a pointer to the operation state, and the task's `final_suspend` calls through that
pointer instead of transferring to an awaiting coroutine. The operation then completes the receiver with what the
promise holds: a value, an `exception_ptr`, or stopped. The pointer costs 8 bytes per frame. The same mechanism lets
the library's own groups and synchronous root start a task without a wrapper coroutine. That made `mp_coro::when_all` of
16 tasks 35 percent faster (579 to 378 ns).

### Share the stop token type

A receiver's token of the task's own type is used as it is. Any other stoppable token is forwarded through an
`inplace_stop_source` in the operation state, with a stop callback registered for every operation. With a token type of
its own, `stdexec::when_all` of 16 tasks took 810 ns instead of 388 ns. So a task type stores
`std::inplace_stop_token`. Until the standard library ships it, it uses the one of the `std::execution` implementation
it works with. `mp_coro` uses stdexec's whenever `<stdexec/stop_token.hpp>` is visible, and its own otherwise. Every
translation unit has to make the same choice.

### Await senders with the proposed branch of `as_awaitable`

Until the standard's `as_awaitable` has the branch for a promise with `return_stopped()` (see [`as_awaitable` chooses
by the promise](execution.md#as_awaitable-chooses-by-the-promise)), the task type gives it in `await_transform`: an
awaiter that connects the sender, records `set_stopped()` and reports it through `await_stopped()`, with a `static
constexpr` `false` `await_stopped()` for a sender that cannot stop. It applies to senders that have their own
`as_awaitable` member too (`std::execution::task` has one), because those call `unhandled_stopped()`. It uses a
sender's own `as_awaitable` only when the sender says that it reports a stop through `await_stopped()`.

### Answer the environment

The task's environment answers `get_stop_token` with its token and `get_allocator` with an allocator. Which one is a
choice. `mp_coro::task` answers the allocator its frame came from, so the senders it awaits and the coroutines they
create allocate from the same memory as the chain. `std::execution::task` answers the receiver's allocator instead, so
whoever starts the work decides the memory. The two agree when the task is created in `connect`, below.

### Create a coroutine in `connect` when the receiver's allocator should hold its frame

A coroutine created before `connect` cannot take its frame from the receiver. A sender that creates it in `connect`,
from a factory, can, with [a context from an allocator](proposal.md#a-context-from-an-allocator) made from the
receiver's `get_allocator`. In `mp_coro` that is `as_sender([x](frame_context c) { return f(x, c); })`.

### Give a sender that completes inline an `as_awaitable` and an `affine()` member

Awaited through the generic sender-awaitable, any sender connects a receiver, suspends the coroutine and resumes it from
inside `start()`. In `std::execution::task`, `affine` also reschedules it. A sender that completes where it starts, such
as [a cancellation point](proposal.md#a-cancellation-point), avoids both with a member `as_awaitable(p)` that gives an
awaiter that does not suspend, and a member `affine()` that returns the sender itself ([\[exec.affine\]] p5). This works
in C++26 as well, with a promise that has only `unhandled_stopped()`.

### Do not duplicate the algorithms

With the task as a sender and a shared token type, `std::execution`'s algorithms over tasks are as fast as native ones,
so a coroutine library needs no copy of them for speed. A library that wants its own implementation where it is faster
does not need a second API either. [\[exec.as.awaitable\]] p7.2 transforms an awaited sender with the domain of the
awaiting promise's environment (`get_domain`), so the task's domain can turn `co_await when_all(a, b)` of its own tasks
into its native group while the user writes the standard algorithm. `mp_coro` prototypes this (`task_domain`). It took
402 ns for 16 tasks, no faster than the standard `when_all` over tasks that are senders, so it is not worth its
complexity today.

The standard compositions of the other tools, such as `stopped_as_optional`, `sync_wait` and `spawn`, over a task that
is a sender take 1.0 to 2.8 times as long as `mp_coro`'s own tools (see [Measurements](measurements.md#results)). The
remaining difference is in the standard adaptors themselves: `sync_wait` runs a `run_loop`, and `spawn` needs an async
scope. The difference is no longer at the boundary between coroutines and senders.

[ce-6-error-missing-context]: https://godbolt.org/z/sdPbnhefj
[\[exec.affine\]]: https://eel.is/c++draft/exec.affine
[\[exec.as.awaitable\]]: https://eel.is/c++draft/exec.as.awaitable
