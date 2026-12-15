# What the proposal brings to `std::execution`

Part of [Coroutine context and the stopped completion](README.md).

Senders are good at asynchronous control flow, and coroutines at the logic between the asynchronous steps (see the
[README](README.md)). This page says what the proposal gives `std::execution` so that both work together.

`std::execution` already treats coroutines as one kind of asynchronous operation: `as_awaitable` makes a sender
awaitable, `connect-awaitable` makes an awaitable a sender, and `std::execution::task` is a coroutine that is a sender.
It lacks what the language lacks: a coroutine completes as stopped only by being destroyed from outside, and a frame
allocator does not reach a callee by itself. The proposal gives `std::execution`:

- **A sender's stop unwinds a coroutine as any other stop does**, for a promise with `return_stopped()`. An awaited
  sender that completes with `set_stopped()` resumes the coroutine, which leaves its scopes and completes as stopped, as
  it does when any other awaiter reports a stop. Today `set_stopped()` calls `unhandled_stopped()`, and the frame is
  destroyed from outside. The speed and the order of the destructors stay the same (see [What changes in
  behavior](#stdexecutiontask-adopts-the-proposal)); what changes is that the body runs on the way out, which a later
  `stopped { }` block and asynchronous cleanup need.
- **An awaiter that is not a sender can report a stop through a protocol the compiler checks.** Today a sender reports
  it through `as_awaitable`, and any other awaiter only by calling `unhandled_stopped()` itself, which needs
  `std::coroutine_handle<Promise>` and which no language rule checks: each awaiter checks the member itself, or not. A
  promise without `unhandled_stopped()` fails only for a sender, from inside the sender-awaitable.
- **A frame allocator for `std::execution::task` without `allocator_arg_t`** at every signature and call.

A cancellation point and a task type that is a sender also appear on these pages. Neither needs the language features,
and both work in C++26, so neither is a gain of the language features. The cancellation point is proposed as a library
facility ([A cancellation point](proposal.md#a-cancellation-point)). A task type that is a sender is a recommendation
for library authors ([Adopting the proposal](adopting.md)).

The wording of `std::execution` changes mostly by additions: a branch of `as_awaitable`, a member of
`connect-awaitable-promise`, two members of `std::execution::task`'s promise, and one more parameter its `operator new`
recognizes; the exceptions are that `final_suspend()` of `connect-awaitable-promise` completes with `set_stopped()`
instead of calling `terminate()`, and that the semantic requirements of `as_awaitable` gain the stopped behavior.

## How the proposal maps onto `std::execution`

| The proposal | `std::execution` |
| --- | --- |
| the stopped completion: `return_stopped()`, `await_stopped()` | `set_stopped()`; in a coroutine `unhandled_stopped()`, which stays for every promise without `return_stopped()` |
| a coroutine's stop token | `get_stop_token(get_env(promise))`, unchanged: nothing new |
| `frame_context`, from `std::current_coroutine_context()` | `allocator_arg_t` in `std::execution::task`, which stays; the environment's `get_allocator`, through [a context from an allocator](proposal.md#a-context-from-an-allocator) |
| [whether an awaitable may stop](proposal.md#whether-an-awaitable-may-stop) | `sends_stopped<Sndr, Env>` for a sender; for an awaitable that is not one it is always `true`, so it cannot answer |
| [a cancellation point](proposal.md#a-cancellation-point): one object, a sender too | `read_env(get_stop_token)` then `just_stopped()`; stdexec's `exec::unless_stop_requested(sndr)` in a pipeline |
| a stop handled for one await | `stopped_as_optional`, unchanged |

## `as_awaitable` chooses by the promise

An addition to [\[exec.as.awaitable\]]: when the awaiting promise has `return_stopped()`, the sender-awaitable records
`set_stopped()` in itself and resumes the coroutine. Its `await_stopped()` returns `true`, and the coroutine unwinds as
from any other stop. When the promise has no `return_stopped()`, `as_awaitable` is what it is today: `set_stopped()`
calls the promise's `unhandled_stopped()`, and the coroutine is never resumed. A promise with both gets the new branch.
The choice is static, so every promise that does not declare `return_stopped()` gets exactly the C++26 behavior. The
branch must not declare `await_stopped()` for a promise without `return_stopped()`, or with the language feature every
such promise would need one.

**A sender that cannot stop costs nothing.** When the sender's completion signatures in the awaiting promise's
environment have no `set_stopped_t()`, the sender-awaitable's `await_stopped()` is a `static constexpr` `false`, and no
check is generated.

**Where the wording changes.** In the current draft (December 2026) most of the change is in the exposition-only
`sender-awaitable<Sndr, Promise>`: its receiver's `set_stopped` records the stop and resumes the continuation, and the
class gets a stopped flag and `await_stopped()`, both only when `Promise` has `return_stopped()`. The cases of
`as_awaitable` do not change. But [\[exec.snd.expos\]] p2 lets every standard sender provide its own
`sndr.as_awaitable(p)`, which `as_awaitable` takes first. The wording therefore also adds the stopped behavior to the
semantic requirements of `as_awaitable`. A sender outside the standard library with its own `as_awaitable` keeps calling
`unhandled_stopped()` until its author updates it, so a promise that adopts `return_stopped()` keeps
`unhandled_stopped()` as long as such senders exist.[^awaitable-sender]

**Why not `get_await_completion_adaptor`.** [P3570R2] added this query ([\[exec.get.await.adapt\]]), with which a sender
tells `as_awaitable` how it becomes awaitable. An adaptor can turn a stop into a value, as `stopped_as_optional` does,
but then the sender makes that choice for the awaiting coroutine, and the coroutine sees a value. For the coroutine to
unwind as stopped, its promise has to opt in, and `return_stopped()` is that opt-in.

## `connect` of an awaitable that may stop

An awaitable is a sender through `connect-awaitable` ([\[exec.connect\]]), a coroutine whose promise,
`connect-awaitable-promise`, has `unhandled_stopped()` but no `return_stopped()`. With the language feature, connecting
an awaitable whose awaiter may stop would be a hard error in the body of `connect-awaitable`, although the type still
satisfies `sender`. The promise gets `return_stopped()`, and its `final_suspend()`, which calls `terminate()` today,
completes the receiver with `set_stopped()` instead. Only a stop reaches that point. Nothing changes for an awaiter that
does not declare `await_stopped()`.

## A stop across senders and coroutines

A coroutine reads its stop token through `get_env`, and the senders it awaits read it from the coroutine's environment,
as today. When such a sender completes with `set_stopped()`, the new branch of `as_awaitable` reports it through
`await_stopped()`, and the coroutine completes as stopped. If its type is itself a sender, as `std::execution::task`
is, that completion is `set_stopped()` to its receiver.

[Run it on Compiler Explorer][ce-7-stdexec] ([source](../../example/compiler-explorer/7-stdexec.cpp)). This example uses
stdexec 0.11.0 on Compiler Explorer. In an `mp_coro::task` run as a sender, `co_await stdexec::just(40)` gives a value
and `co_await stdexec::just_stopped()` completes the task as stopped, through an emulation of the new branch. A
`std::execution::task` beside it shows the C++26 behavior. Both print the destructors in the same order and complete as
stopped. The difference is that in `mp_coro::task` the body itself runs the destructors.

## `std::execution::task` adopts the proposal

Every step is an addition, possible in a later standard (or, for the context, as a defect report), and code written
against C++26 keeps compiling. For an implementation that has shipped `std::execution::task`, the additions change the
layout of its promise, so adopting them is an ABI decision there. Three additions to its promise:

- `context()`, so that the coroutines created in the task's body get the task's context. For a task created with an
  `allocator_arg_t` parameter, it is made from that allocator; without one, from the task's default-constructed
  allocator. A context that needs an adapter keeps it alive as long as anything it allocated, so a coroutine that is
  spawned or returned may outlive the task, as it may with `allocator_arg_t`.
- An `operator new` that recognizes a `frame_context` parameter as it recognizes `allocator_arg_t`. That changes only
  functions that declare the parameter, and none does yet. A coroutine that declares both is ill-formed (see [Open
  questions](proposal.md#open-questions)).
- `return_stopped()`. The task has no awaiter of its own to change: its `await_transform` passes every awaited sender,
  another task included, through `as_awaitable`, so the new branch covers every await in it. Its own `as_awaitable`
  member, which stdexec has, follows the updated semantics. `unhandled_stopped()` stays, for awaiters outside the
  standard library that call it.

The task's environment does not change: `get_allocator` keeps answering with the receiver's allocator, converted to the
task's `allocator_type`.

**What changes in behavior.** Only a stop. Today `unhandled_stopped()` destroys the frame from outside and then
completes the receiver with `set_stopped()`. After the adoption the coroutine is resumed and unwinds itself. The moment,
the thread and the order of the destructors stay the same. Two things differ: the body runs again on the way out, which
a later `stopped { }` block needs, and `final_suspend` runs. A destructor that throws on that path calls
`std::terminate` (see [Open questions](proposal.md#open-questions)). For the same throw today the wording does not say
what happens. GCC and Clang enter a `catch` in the body that encloses the object, and the body goes on in a frame that
is being destroyed. In stdexec that crashes. This is a defect of the language, independent of this proposal (see [A
destructor that throws while a coroutine is
destroyed](proposal.md#related-a-destructor-that-throws-while-a-coroutine-is-destroyed)).

## Measured

- **A stop through a chain** costs about 28 ns per level both in `std::execution::task`, where each frame is destroyed
  from outside, and in `mp_coro::task`, which resumes each level and unwinds it. Resuming the body costs no more than
  destroying it from outside.
- **A frame from the caller's context** costs what one from `allocator_arg_t` costs, within about a nanosecond per call,
  measured on two different task types (see
  [Measurements](measurements.md#cancellation-allocation-and-the-boundary-with-senders)).

The numbers are in [Measurements](measurements.md).

## Lost

- **Two protocols for one event.** A stop reaches a promise through `unhandled_stopped()` or through `return_stopped()`.
  Authors of promise types and awaiters have to know both for as long as C++26 code exists.
- **`unhandled_stopped()` no longer sees every stop.** A promise that adopts `return_stopped()` and keeps
  `unhandled_stopped()` for its own purposes, such as counting stops, no longer gets the stops of the standard senders
  it awaits.
- **Static allocators, if `frame_context` holds a `memory_resource*`.** A frame allocation through the context is a
  virtual call, where `allocator_arg_t` with a concrete allocator can be inlined. `allocator_arg_t` remains, so only the
  code that moves to the context loses this.
- **An adapter for other allocators.** A receiver's allocator that is neither `std::allocator` nor a
  `polymorphic_allocator` reaches a `frame_context` only through a reference-counted adapter (see [A context from an
  allocator](proposal.md#a-context-from-an-allocator)). With `allocator_arg_t` the allocator is passed as it is.

[^awaitable-sender]: The exposition-only concept `awaitable-sender`, which requires `unhandled_stopped()`, is defined in [\[exec.coro.util\]] but no longer used: [P3941R4] (Scheduler Affinity) rewrote the cases of `as_awaitable` without it, so the concept is used nowhere (reported as [cplusplus/draft#9468]). This dead definition is independent of this proposal.

[ce-7-stdexec]: https://godbolt.org/z/zPre7cEGY
[\[exec.as.awaitable\]]: https://eel.is/c++draft/exec.as.awaitable
[\[exec.connect\]]: https://eel.is/c++draft/exec.connect
[\[exec.coro.util\]]: https://eel.is/c++draft/exec.coro.util
[\[exec.get.await.adapt\]]: https://eel.is/c++draft/exec.get.await.adapt
[\[exec.snd.expos\]]: https://eel.is/c++draft/exec.snd.expos
[P3570R2]: https://wg21.link/p3570r2
[P3941R4]: https://wg21.link/p3941r4
[cplusplus/draft#9468]: https://github.com/cplusplus/draft/issues/9468
