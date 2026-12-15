# What the proposal brings to `std::execution`

Part of [Coroutine context and the stopped completion](README.md).

Senders are good at asynchronous control flow, and coroutines at the logic between the asynchronous steps (see the
[README](README.md)). This page says what the proposal gives `std::execution` so that both work together at no loss.

`std::execution` already treats coroutines as one kind of asynchronous operation: `as_awaitable` makes a sender
awaitable, `connect-awaitable` makes an awaitable a sender, and `std::execution::task` is a coroutine that is a sender.
What it lacks is what the language lacks: a coroutine cannot complete as stopped, and a frame allocator does not reach
a callee by itself. The proposal gives `std::execution`:

- **One stopped completion for senders and coroutines.** An awaited sender that completes with `set_stopped()` resumes
  the coroutine, which leaves its scopes and completes as stopped. Today its body never runs again and its frame is
  destroyed from outside. So a stop crosses any mix of senders and coroutines, and every coroutine on the way unwinds
  itself, which a later `stopped { }` block and asynchronous cleanup need.
- **A compile error for every awaiter that may stop** in a coroutine that cannot complete as stopped, not only for
  senders.
- **A frame allocator for `std::execution::task` without `allocator_arg_t`** at every signature and call.
- **Coroutines created in `connect`** with frames from the receiver's allocator, through [a context from an
  allocator](proposal.md#a-context-from-an-allocator).
- **A simpler task implementation.** A promise records a stop in a flag, and the compiler passes it up the chain. No
  promise forwards it to its own receiver from `unhandled_stopped()`.
- **A cancellation point that costs nothing in a coroutine**, also in `std::execution::task`: 2.9 ns, where the generic
  sender-awaitable and `affine` take 201 ns.

The wording of `std::execution` changes only by additions: a branch of `as_awaitable`, a member of
`connect-awaitable-promise`, two members of `std::execution::task`'s promise, and one more parameter its `operator new`
recognizes.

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
branch must not declare `await_stopped()` for a promise without `return_stopped()`, or with the language rule every such
promise would need one.

**A sender that cannot stop costs nothing.** When the sender's completion signatures in the awaiting promise's
environment have no `set_stopped_t()`, the sender-awaitable's `await_stopped()` is a `static constexpr` `false`, and no
check is generated.

**Where the wording changes.** In the current draft (December 2026) the change is confined to the exposition-only
`sender-awaitable<Sndr, Promise>`: its receiver's `set_stopped` records the stop and resumes the continuation, and the
class gets a stopped flag and `await_stopped()`, both only when `Promise` has `return_stopped()`. The cases of
`as_awaitable` do not change. But [\[exec.snd.general\]] lets every standard sender provide its own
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
`connect-awaitable-promise`, has `unhandled_stopped()` but no `return_stopped()`. With the language rule, connecting an
awaitable whose awaiter may stop would be a hard error in the body of `connect-awaitable`, although the type still
satisfies `sender`. The promise gets `return_stopped()`, and its `final_suspend()`, which calls `terminate()` today,
completes the receiver with `set_stopped()` instead. Only a stop reaches that point. Nothing changes for an awaiter that
does not declare `await_stopped()`.

## A stop across senders and coroutines

A coroutine reads its stop token through `get_env`, and the senders it awaits read it from the coroutine's environment,
as today. When such a sender completes with `set_stopped()`, the new branch of `as_awaitable` reports it through
`await_stopped()`, and the coroutine completes as stopped. If its type is itself a sender, as `std::execution::task`
is, that completion is `set_stopped()` to its receiver.

[Run it on Compiler Explorer][ce-7-stdexec] ([source](../../example/compiler-explorer/7-stdexec.cpp)). This example
needs stdexec on Compiler Explorer, and the link works only after stdexec is available there. In an `mp_coro::task` run
as a sender, `co_await stdexec::just(40)` gives a value and `co_await stdexec::just_stopped()` completes the task as
stopped, through an emulation of the new branch. A `std::execution::task` beside it shows the C++26 behavior. Both print
the destructors in the same order and complete as stopped. What differs is who runs the cleanup.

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
`std::terminate` (see [Open questions](proposal.md#open-questions)). Today the same throw is undefined behavior. The
coroutine is being destroyed, but a `catch` in its body that encloses the object catches the exception, and the body
goes on in a frame that no longer exists. In stdexec that crashes. This is a defect of the language, independent of
this proposal (see [A destructor that throws while a coroutine is
destroyed](proposal.md#related-a-destructor-that-throws-while-a-coroutine-is-destroyed)).

## Measured

- **A stop through a chain** of `std::execution::task` costs about 35 ns per level in stdexec, where each frame is
  destroyed from outside. In `mp_coro::task`, which resumes each level and unwinds it, it costs about 28 ns. Resuming
  the body costs no more than destroying it from outside.
- **A frame from the caller's context** costs what one from `allocator_arg_t` costs, within about a nanosecond per call.
- **A cancellation point** in `std::execution::task`: 2.9 ns as one object with `as_awaitable` and `affine()`, 201 ns as
  a generic sender, which `affine` also reschedules.
- **Standard algorithms over coroutines** cost what a coroutine library's own groups cost, when the task type is a sender
  that needs no frame of its own and shares the stop token type. So a coroutine library needs no second copy of the
  algorithms (see [Do not duplicate the algorithms](adopting.md#do-not-duplicate-the-algorithms)).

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

[^awaitable-sender]: The exposition-only concept `awaitable-sender`, which requires `unhandled_stopped()`, is defined in [\[exec.coro.util\]] but no longer used: [P3941R4] (Scheduler Affinity) rewrote the cases of `as_awaitable` without it, so the concept is used nowhere (reported as [cplusplus/draft#9468]). This dead definition is independent of this proposal.

[ce-7-stdexec]: https://godbolt.org/z/resq5r58h
[\[exec.as.awaitable\]]: https://eel.is/c++draft/exec.as.awaitable
[\[exec.connect\]]: https://eel.is/c++draft/exec.connect
[\[exec.coro.util\]]: https://eel.is/c++draft/exec.coro.util
[\[exec.get.await.adapt\]]: https://eel.is/c++draft/exec.get.await.adapt
[\[exec.snd.general\]]: https://eel.is/c++draft/exec.snd.general
[P3570R2]: https://wg21.link/p3570r2
[P3941R4]: https://wg21.link/p3941r4
[cplusplus/draft#9468]: https://github.com/cplusplus/draft/issues/9468
