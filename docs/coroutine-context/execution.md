# Integration with `std::execution`

Part of [Coroutine context and the stopped completion](README.md). Label: Proposed, with one Against C++26 section
([Against C++26](#against-c26)).

First what the proposal changes in `std::execution` and how the proposed interfaces meet it, then how
`std::execution::task` adopts it, then how that differs from C++26. What `mp_coro` adds on top is in [The bridge to
stdexec](mp-coro.md#the-bridge-to-stdexec).

## Proposed: `as_awaitable` chooses by the promise

An addition to [exec.as.awaitable]: when the awaiting promise has `return_stopped()`, the sender-awaitable records
`set_stopped()` in itself and resumes the coroutine. Its `await_stopped()` returns `true`, and the coroutine unwinds as
from any other stop. When the promise has no `return_stopped()`, `as_awaitable` is what it is today: `set_stopped()`
calls the promise's `unhandled_stopped()`, and the coroutine is never resumed. A promise with both gets the new one. The
choice is static, and a promise that does not declare `return_stopped()`, which is every standard promise today (before
the adoption below), gets exactly the C++26 behavior. The branch must not declare `await_stopped()`. Otherwise, with the
language rule, every promise without `return_stopped()` would need one.

**A sender that cannot stop costs nothing.** In the new branch, when the sender's completion signatures in the awaiting
promise's environment have no `set_stopped_t()`, the sender-awaitable's `await_stopped()` is a `static constexpr`
`false`, and no check is generated.

### Where the wording changes

In the current draft (December 2026), in the exposition, the change is confined to the exposition-only
`sender-awaitable<Sndr, Promise>`: its receiver's `set_stopped` records the stop and resumes the continuation instead of
calling `unhandled_stopped()`, and the class gets a stopped flag and `await_stopped()`, both only when `Promise` has
`return_stopped()`. The cases of `as_awaitable` do not change. But [exec.snd.general] lets every standard sender provide
its own `sndr.as_awaitable(p)`, which `as_awaitable` takes before `sender-awaitable`. The wording therefore also adds
the stopped behavior to the semantic requirements of `as_awaitable`. A sender outside the standard library that defines
its own `as_awaitable` keeps calling `unhandled_stopped()` until its author updates it. A promise that adopts
`return_stopped()` should therefore keep `unhandled_stopped()` as long as such senders exist. The hook is still called
by the receiver of `sender-awaitable` and by `with_awaitable_senders`.[^awaitable-sender]

## Proposed: `connect` of an awaitable that may stop

An awaitable is a sender through `connect-awaitable` ([exec.connect]), a coroutine whose promise,
`connect-awaitable-promise`, has `unhandled_stopped()` but no `return_stopped()`. With the language rule, connecting an
awaitable whose awaiter may stop would therefore be a hard error in the body of `connect-awaitable`, although the type
still satisfies `sender`. The promise gets `return_stopped()`, and its `final_suspend()`, which calls `terminate()`
today, completes the receiver with `set_stopped()` instead. Only a stop reaches that point, because every other path
either completes the receiver and suspends earlier, or terminates. The locals of `connect-awaitable` are destroyed
before the receiver learns of the stop, as in any coroutine that stops. An awaiter that does not declare
`await_stopped()` never reaches either, so nothing changes for it.

## Why not `get_await_completion_adaptor`

P3570R2 added this query ([exec.get.await.adapt]): `as_awaitable` asks the sender's own attributes, `get_env(sndr)`, for
an adaptor and applies it before awaiting, so that a sender with several value completions can say how it becomes
awaitable (for example as an `optional` or a `variant`). An adaptor can also turn a stop into a value (as
`stopped_as_optional` does). But then the coroutine sees a value, and the sender makes that choice for the awaiting
coroutine. For the coroutine to unwind as stopped, its promise has to opt in, and `return_stopped()` is that opt-in.

## How a stop crosses senders and coroutines

**A stop, from a sender through a coroutine to a sender.** A coroutine of a type that adopts the rules reads its stop
token through `get_env`, and the senders it awaits read it from the coroutine's environment. This is the existing
protocol, nothing new. When such a sender completes with `set_stopped()`, the updated `as_awaitable` reports it through
`await_stopped()`, and the coroutine completes as stopped (see [Rule
2](proposal.md#rule-2-await_stopped-and-return_stopped)). If its type is itself a sender, as `std::execution::task` is,
that completion is `set_stopped()` to its receiver. A stop thus crosses any mix of senders and coroutines, and every
coroutine on the way whose type adopts the rules is resumed and leaves its scopes.

**The two stop hooks coexist.** `unhandled_stopped()` serves every promise without `return_stopped()`, as in C++26. A
promise with both receives the stops of the senders it awaits through `return_stopped()`. Awaiters outside the
standard library that call `unhandled_stopped()` still reach it (see [Where the wording
changes](#where-the-wording-changes)).

[Run it on Compiler Explorer][ce-7-stdexec] ([source](../../example/compiler-explorer/7-stdexec.cpp)). This example
needs stdexec on Compiler Explorer, and the link works only after stdexec is available there. In an `mp_coro::task` run
as a sender, `co_await stdexec::just(40)` gives a value and `co_await stdexec::just_stopped()` completes the task as
stopped, through `mp_coro`'s emulation of the proposed branch of `as_awaitable`. A `std::execution::task` beside it
shows the C++26 behavior. Both print the destructors in the same order and complete as stopped (`~leaf ~parent ->
stopped` and `~s_leaf ~s_parent -> stopped`). What differs is who runs the cleanup (see [What changes in
behavior](#what-changes-in-behavior)).

## Frame memory and the receiver's allocator

`frame_context` is bound when the coroutine is created, but a receiver exists only from `connect` on. A coroutine
created before `connect` therefore cannot take its frame's memory from the receiver, whichever channel brings the
allocator to it. The same holds for `std::execution::task` and `allocator_arg_t` today. Because the context is an
ordinary parameter, a library can also create the coroutine in `connect` and pass a context made from
`get_allocator(get_env(rcvr))` (see [A context from an allocator](proposal.md#a-context-from-an-allocator)). The
proposal leaves two things to the library: whether it offers that, and what a coroutine's environment answers to
`get_allocator` afterwards. What `std::execution::task` answers is in [Nothing in C++26 has to change
first](#nothing-in-c26-has-to-change-first), and what `mp_coro::task` answers in [The bridge to
stdexec](mp-coro.md#the-bridge-to-stdexec).

## Proposed: `std::execution::task` adopts the proposal

Without this adoption, `std::execution::task` would pass no context to the coroutines it creates, would take none
through a `frame_context` parameter, and would receive the stop of a coroutine of another library only as a sender's
`set_stopped()`, destroyed from outside instead of unwound. `std::execution::task` cannot drop anything C++26 ships, so
it adopts the proposal by additions only. The first paper proposes `context()` and the `frame_context` parameter below,
and the second proposes `return_stopped()`. What it gains, loses and changes is in [Against C++26](#against-c26).

### Nothing in C++26 has to change first

Every step `std::execution::task` takes is an addition, possible in a later standard (or, for `context()` and the
parameter, as a defect report), and code written against C++26 keeps compiling. Only a stop behaves differently (see
[What changes in behavior](#what-changes-in-behavior)). For an implementation that has shipped `std::execution::task`,
the additions change the layout of its promise, so adopting them is an ABI decision there.

Three additions to its promise:

- `context()`, so that the coroutines created in the task's body get the task's context. For a task created with an
  `allocator_arg_t` parameter, it returns a context made from that allocator (see [A context from an
  allocator](proposal.md#a-context-from-an-allocator)). Without one, it returns a context made from the task's
  default-constructed allocator. The coroutines it creates with a `frame_context` parameter then take their frames from
  the same allocator. An allocator that needs a `memory_resource` adapter gets one that lives as long as anything it
  allocated, so a coroutine that is spawned or returned may outlive the task, as it may with `allocator_arg_t`.
- `operator new` recognizes a `frame_context` parameter as it recognizes `allocator_arg_t` today. That changes only
  functions that declare the parameter, and none does yet. A coroutine that declares both needs a rule (one wins, or
  ill-formed).
- `return_stopped()`. `std::execution::task` has no awaiter of its own to change. Its `await_transform` passes every
  awaited sender, another task included, through `as_awaitable`, so the updated `as_awaitable` gives every await in it
  the new branch. That requires the standard senders' own `as_awaitable` members to follow the updated semantics. In
  stdexec, `std::execution::task` has such a member, which calls `unhandled_stopped()` and `static_assert`s that the
  awaiting promise has it. `unhandled_stopped()` stays, for awaiters outside the standard library that call it (see
  [The two stop hooks coexist](#how-a-stop-crosses-senders-and-coroutines)).

The task's environment does not change: `get_allocator` keeps answering with the receiver's allocator converted to the
task's `allocator_type` (a default-constructed one if it does not convert), as in C++26. What `mp_coro::task` answers is
that library's choice, and the proposal does not ask `std::execution::task` to follow it. A task created with a context
and connected to a pipeline with another allocator then has its frames in the context's memory and gives its senders the
pipeline's allocator, if that allocator converts. The frame comes from the context's `memory_resource`, whatever
`allocator_type` the `Env` declares.

### What changes in behavior

The code of its users keeps compiling, but a stop takes a different path. Today `unhandled_stopped()` destroys the frame
from outside: it first calls `destroy()` on the task's handle and then completes the receiver with `set_stopped()`. So
the locals' destructors already run at once, on the thread that completed the sender with `set_stopped()`, before the
task's own receiver is completed. After the adoption the coroutine is resumed and unwinds itself. The moment, the thread
and the order stay the same. Three things differ. The body runs again on the way out, which a later `stopped { }` block
needs. `final_suspend` runs. A destructor that throws on that path is handled as for `co_return` (see [Open
questions](proposal.md#open-questions)). Today the same throw calls `std::terminate`, because it leaves `destroy()`
inside the `noexcept` `unhandled_stopped()`. The second paper has to name these differences as the behavioral change of
the adoption.

## Against C++26

- **Only a stop in `std::execution::task` changes behavior** (see [What changes in
  behavior](#what-changes-in-behavior)). The protocols of `std::execution` stay: `unhandled_stopped()`,
  `allocator_arg_t`, and `as_awaitable`, which gets a branch for promises with `return_stopped()` and keeps today's
  behavior for every other one. Of the standard promises, only those of `std::execution::task` and `connect-awaitable`
  get `return_stopped()`. The second changes nothing for an awaiter that does not declare `await_stopped()`. For user
  types, see [Nothing that compiles today changes meaning](proposal.md#nothing-that-compiles-today-changes-meaning).
- **Any other coroutine type that adopts `return_stopped()` changes its own behavior on a stop** in the same way.

### Gained

**Shorter, for the user.**

- No `std::allocator_arg_t, Alloc` pair in every signature and at every call: one parameter in the declaration and
  nothing at the call site. In a task type designed with the rule, a chain that drops the context does not compile.
  Today an omitted `allocator_arg_t` silently gives the default allocator. `std::execution::task` cannot give that
  guarantee, since its coroutines without the parameter must keep compiling.
- Neither the frame allocator nor the stop token is in the type. The `Env` template parameter stays, because it also
  carries the scheduler and the error types (P4089R1 argues that `Env` in the type fragments task types). A
  single-parameter task also needs a type-erased scheduler for affinity and `exception_ptr` as the error channel, and
  the default environment of `std::execution::task` already provides both.

**Shorter, for the implementation.** A stop travels up a chain of coroutines because the compiler checks
`await_stopped()` in each parent. Today each promise passes the stop on in `unhandled_stopped()`, which completes its
own receiver as stopped. A new coroutine type needs only `return_stopped()`, which records a flag, and an awaiter that
reads the flag. It needs no `unhandled_stopped()` to forward the stop to the awaiting coroutine, like the one that
`with_awaitable_senders` gives a promise. It keeps one only for senders outside the standard library (see [Where the
wording changes](#where-the-wording-changes)).

**Better.**

- A stopped coroutine is resumed and leaves its scopes from the suspend point, as `co_return` does. With
  `unhandled_stopped()` its body never runs again: the frame is destroyed from outside (in C++26's
  `std::execution::task`, by `unhandled_stopped()` itself). So only with the rule can a `stopped { }` handler, or
  asynchronous cleanup (P1662R0), run in the body.
- In a coroutine whose type cannot complete as stopped, awaiting something that may stop is a compile error, for every
  awaiter that uses the new protocol. C++26 gives this compile error only for senders.
- The frame allocator is an ordinary parameter, so a coroutine can be created in `connect` with the receiver's allocator
  (see [Frame memory and the receiver's allocator](#frame-memory-and-the-receivers-allocator), and `mp_coro`'s
  `as_sender(factory)` in [The bridge to stdexec](mp-coro.md#the-bridge-to-stdexec)).

### Lost

- **Two protocols for one event.** A stop reaches a promise through `unhandled_stopped()` or through `return_stopped()`.
  Authors of promise types and of awaiters have to know both for as long as C++26 code exists.
- **`unhandled_stopped()` no longer sees every stop.** A promise that adopts `return_stopped()` and also keeps
  `unhandled_stopped()` for its own purposes (counting or logging stops) no longer gets the stops of the standard
  senders it awaits there.
- **Static allocators, if `frame_context` is a `memory_resource*`.** A frame allocation through the context is a virtual
  call; `allocator_arg_t` with a concrete allocator type can be inlined. `allocator_arg_t` remains, so this is lost only
  by the code that moves to the context.
- **A resumption per level.** A stop through a chain resumes each coroutine once to unwind it, where
  `unhandled_stopped()` passes the stop on without resuming. What that costs is to be measured (see
  [Measurements](measurements.md#what-is-measured)).

[^awaitable-sender]: The exposition-only concept `awaitable-sender`, which requires `unhandled_stopped()`, is defined in [exec.coro.util] but no longer used there: P3941R4 (Scheduler Affinity) rewrote the cases of `as_awaitable` without it, so the concept itself is used nowhere (reported as cplusplus/draft#9468). This dead definition is independent of this proposal.

[ce-7-stdexec]: https://godbolt.org/z/resq5r58h
