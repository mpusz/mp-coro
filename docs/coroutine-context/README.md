# Coroutine context and the stopped completion

Every coroutine framework has to decide two things that C++20 left open: where a coroutine's frame gets its memory, and
how a coroutine completes when its work is cancelled. Today each library decides them its own way. So when a coroutine
of one library calls or awaits a coroutine of another, neither the caller's frame allocator nor a stopped completion
crosses the boundary unless both libraries follow the same convention.

The standard library has its own convention. A coroutine takes its frame allocator in an `std::allocator_arg_t`
parameter (`std::generator`, and `std::execution::task` from P3552R3), and `std::execution`, standardized in C++26, adds
`unhandled_stopped()` for a stop. It has two costs:

- **The frame allocator is passed by hand.** Every coroutine that takes an allocator declares an `std::allocator_arg_t,
  Alloc` pair, and every call passes the pair on. A call that forgets it compiles, if the allocator type is
  default-constructible, and silently allocates with a default-constructed allocator.
- **A stop ends a coroutine from outside.** `unhandled_stopped()` is what P2300R10 calls "a library extension of the
  coroutine promise interface". Only a promise that has it can await a sender that may stop. After it, the coroutine's
  body never runs again and its frame is destroyed from outside. So there is no place for a later language feature that
  runs code in the body on a stop, such as a `stopped { }` block (D4482R0) or asynchronous cleanup (P1662R0). A
  destructor that throws on that path calls `std::terminate`.

A library cannot remove either cost by itself. The callee's `operator new` can learn the caller's allocator only through
a parameter or a thread-local, unless the frame is created later, at `connect`, which a plain coroutine call cannot do.
A library can make a resumed coroutine leave its scopes only by throwing, and every `catch (...)` on the way sees that.

This design proposes two language rules, a few library additions, and changes to `std::execution` and
`std::execution::task`. With them, the frame allocator and the stopped completion pass by one standard convention
between coroutines of different libraries that adopt them, `std::execution::task` included, and the stopped completion
also passes between them and the senders of `std::execution`. The rules apply to a coroutine type that adopts them:

- **Rule 1, the caller's context.** A coroutine can take its caller's context, such as a memory resource, in a default
  argument. A call from another coroutine does not have to pass it. Only the root of the chain, such as `main`, does.
- **Rule 2, the stopped completion.** A coroutine can complete as stopped, beside returning a value and throwing. It
  then leaves its scopes as `co_return` does, and the coroutine that awaits it does the same, up to the first adaptor
  that handles the stop.

A Clang prototype implements both rules. Every example below has a link to Compiler Explorer.

## The problem

1. **Which allocator a coroutine frame comes from.** `promise_type::operator new` runs inside the call `f(args)`, before
   anyone awaits the result. Besides `std::allocator_arg_t`, the other channel today is an ambient thread-local slot
   (Capy, and P4506R0, which proposes to standardize it as `std::pmr::get_current_frame_allocator()`).
2. **Cancellation.** A coroutine can complete by returning or by throwing, but it has no way to complete as stopped.
   With `with_awaitable_senders`, a stop that reaches a calling coroutine whose promise lacks `unhandled_stopped()`
   calls `std::terminate`. Capy reports a stop as an `error_code` that every level checks by hand.

These are two customization points, bound at different times and in different scopes:

| | Frame allocator | Stop token, stopped completion |
| --- | --- | --- |
| Bound when | the coroutine is *created* (`f(args)`) | the coroutine is *awaited* (`co_await`, `connect`) |
| Scope | the creating coroutine's frame | the awaiting chain |
| Why not the other way | at await time the frame already exists | at creation time the stop token may be the wrong one: `when_all(f(), g())` creates both children in the caller's context, then gives them the group's token, not the caller's |
| Language support needed | a way for the callee's `operator new` to see the caller's context | a way for *any* coroutine to complete as stopped, signaled by the awaiter it is resumed from |

## Rule 1: the caller's context

Like `std::source_location::current()`, `std::current_coroutine_context()` in a default argument is evaluated at the
call site. There it is `promise.context()` of the coroutine that encloses the call, converted to the parameter's type.
Called from a coroutine, it is that coroutine's context, so the call sites name nothing.

The examples here use `mp_coro::task`, and `mp_coro::current_coroutine_context()` stands for the proposed
`std::current_coroutine_context()`:

```cpp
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
  counting_resource arena;  // a std::pmr::memory_resource that counts the frames it serves
  const std::optional<int> r = mp_coro::sync_await(top(frame_context{&arena}));  // the root names it once
  std::printf("result %d, frames from the arena: %d (top, 2 x middle, 4 x leaf)\n", *r, arena.allocations);
}
```

[Run it on Compiler Explorer][ce-1-context] ([source](../../example/compiler-explorer/1-context.cpp)). It prints `result
48, frames from the arena: 7`.

A call that uses the default where no coroutine encloses the call is ill-formed, so there the caller passes the context
explicitly. [Run it on Compiler Explorer][ce-4-error-not-a-coroutine]
([source](../../example/compiler-explorer/4-error-not-a-coroutine.cpp)) to see `error:
'__builtin_current_coroutine_context()' used in 'wrapper', which is not a coroutine`.

This rule makes a call outside a coroutine ill-formed. Whether a coroutine declared without the parameter compiles is up
to the task type. `mp_coro::task` rejects it with a `static_assert`, and the candidate
[`frame_context_promise`](proposal.md#frame_context_promise-a-candidate-for-a-separate-library-only-proposal) would reject it for every
task type that uses it.

The full rule: [Rule 1](proposal.md#rule-1-stdcurrent_coroutine_context).

## Rule 2: stopped is a third completion

When an awaiter reports a stop (its `await_stopped()` returns `true` after the resumption), the awaiting coroutine's
promise gets `return_stopped()`, as `co_return;` gives it `return_void()`. Then the coroutine leaves every scope (the
destructors run, no `catch` sees it, `catch (...)` included) and goes on to `final_suspend`. Its own awaiter then
reports the stop to its parent, and so on up to the first adaptor that handles it.

```cpp
// guard prints "~name" when it is destroyed
task<int> leaf(frame_context = current_coroutine_context())
{
  guard g{"leaf"};
  co_await mp_coro::stop_if_requested;  // a cancellation point: reports the stop
  co_return 1;                          // not reached
}

task<int> middle(frame_context = current_coroutine_context())
{
  guard g{"middle"};
  try {
    co_return 1 + co_await leaf();  // nothing written for the stop: it unwinds this level too
  } catch (...) {
    std::puts("  catch (...)");  // never: a stop is not an exception
  }
  co_return -100;  // not reached
}

task<int> top(frame_context = current_coroutine_context())
{
  guard g{"top"};
  // handles the stop of one await (what a future `stopped { }` block would do)
  if (std::optional<int> v = co_await mp_coro::stopped_as_optional(middle())) co_return *v;
  co_return -1;
}
```

[Run it on Compiler Explorer][ce-2-stopped] ([source](../../example/compiler-explorer/2-stopped.cpp)). With a stop
requested before the start, `~leaf` and `~middle` are printed and `catch (...)` never is. Awaited directly, `middle`
completes as stopped, and `top` returns `-1`.

Nothing has to be written at the intermediate levels. `middle` does not test what `leaf` returned for a stop, nor
forward one: a stop from `co_await leaf()` unwinds it as well. `co_await mp_coro::stop_if_requested` only makes `leaf` a
place where a requested stop takes effect.

Awaiting an awaiter that may stop in a coroutine whose promise has no `return_stopped()` is ill-formed, for the same
reason as a missing context. [Run it on Compiler Explorer][ce-5-error-no-return-stopped]
([source](../../example/compiler-explorer/5-error-no-return-stopped.cpp)) to see `error: awaiter type 'rvalue_awaiter'
may report a stop through 'await_stopped()', but the promise type ... does not declare the member 'return_stopped()'`.

The full rule: [Rule 2](proposal.md#rule-2-await_stopped-and-return_stopped).

## What changes for the standard

- [Rule 1](proposal.md#rule-1-stdcurrent_coroutine_context): `std::current_coroutine_context()` and the optional promise
  member `context()`.
- [Rule 2](proposal.md#rule-2-await_stopped-and-return_stopped): the optional awaiter member `await_stopped()` and the
  optional promise member `return_stopped()`.
- [Library support](proposal.md#library-support): the vocabulary type `frame_context`, a context from an allocator,
  whether an awaitable may stop, and a cancellation point. `frame_context_promise` is a candidate for a separate,
  library-only proposal.
- [`as_awaitable` chooses by the promise](execution.md#proposed-as_awaitable-chooses-by-the-promise), and the promise of
  [`connect-awaitable`](execution.md#proposed-connect-of-an-awaitable-that-may-stop) gets `return_stopped()`.
- [`std::execution::task` adopts the proposal](execution.md#proposed-stdexecutiontask-adopts-the-proposal): its promise
  gets `context()` and `return_stopped()`, and its `operator new` recognizes a `frame_context` parameter.
- [Nothing that compiles today changes meaning](proposal.md#nothing-that-compiles-today-changes-meaning), except that a
  stopped `std::execution::task` is resumed and unwinds itself, and except an awaiter or a promise that already has a
  member named `await_stopped` or `return_stopped` for another purpose.

## Differences at a glance

| | C++26 | Proposed | `mp_coro` |
| --- | --- | --- | --- |
| [The frame allocator reaches a callee](proposal.md#rule-1-stdcurrent_coroutine_context) | an `allocator_arg_t` parameter on every signature and call site (`std::execution::task`); outside the standard, a thread-local slot (Capy, proposed by P4506R0) | a `frame_context` parameter with the default `std::current_coroutine_context()`; the call sites name nothing | the same, with `mp_coro::current_coroutine_context()` |
| [A call does not pass the context](proposal.md#rule-1-stdcurrent_coroutine_context) | an omitted `allocator_arg_t` silently gives the default allocator | a call that uses the default outside a coroutine is ill-formed | as proposed |
| [A coroutine declared without the context parameter](proposal.md#frame_context_promise-a-candidate-for-a-separate-library-only-proposal) | compiles (`std::execution::task`'s coroutines without the parameter must keep compiling) | allowed by the language rule; ill-formed with `frame_context_promise`, whose constructor *Mandates* the parameter | ill-formed (`static_assert` in the promise constructor) |
| [A frame allocation](proposal.md#gained-and-lost) | with `allocator_arg_t` and a concrete allocator, can be inlined | a virtual call if `frame_context` holds a `memory_resource*`; `allocator_arg_t` remains | a virtual call (`frame_context` holds a `memory_resource*`) |
| [A coroutine completes as stopped](proposal.md#rule-2-await_stopped-and-return_stopped) | only through `unhandled_stopped()`; the body never runs again and the frame is destroyed from outside | any coroutine whose promise has `return_stopped()`; the body is resumed and leaves its scopes | as proposed; in the emulation by throwing |
| [`catch (...)` on a stop](proposal.md#rule-2-await_stopped-and-return_stopped) | not entered (the body never runs again) | not entered | not entered; entered in the emulation |
| [Awaiting something that may stop without a stop hook](proposal.md#rule-2-await_stopped-and-return_stopped) | a compile error only for senders; with `with_awaitable_senders`, a stop that reaches a caller without `unhandled_stopped()` calls `std::terminate` | ill-formed for every awaiter that may stop | as proposed, with `stopped_as_optional` as the way out; a run-time error (`operation_stopped`) in the emulation |
| [An awaited sender completes with `set_stopped()`](execution.md#proposed-as_awaitable-chooses-by-the-promise) | `unhandled_stopped()`; the coroutine is never resumed | with `return_stopped()` the coroutine is resumed and unwinds; without it, as in C++26 | emulated by `experimental::sender_awaiter` in `await_transform` |
| [An awaitable that may stop, connected as a sender](execution.md#proposed-connect-of-an-awaitable-that-may-stop) | `connect-awaitable-promise` has `unhandled_stopped()` but no `return_stopped()` | `connect-awaitable-promise` gets `return_stopped()` and completes the receiver with `set_stopped()` | a task becomes a sender through `as_sender` |
| [The stop token reaches what a coroutine awaits](proposal.md#the-await-time-environment-nothing-new) | `get_stop_token(get_env(h.promise()))` | the same, nothing new | the same; another token type is forwarded through an `inplace_stop_source` |
| [Can this awaitable stop?](proposal.md#whether-an-awaitable-may-stop) | `sends_stopped` is always `true` for an awaitable that is not otherwise a sender | a trait (name open) | `mp_coro::may_stop<A, Promise = void>` |
| [A cancellation point](proposal.md#a-cancellation-point) | two statements (`read_env(get_stop_token)`, then `just_stopped()`) | a sender (name open) | `stop_if_requested`, and `experimental::stop_point` as a sender |
| [The task type's parameters](execution.md#gained) | `task<T, Env>` | `Env` stays in `std::execution::task`, but neither the frame allocator nor the stop token is in the type | `task<T>` |
| [The environment's `get_allocator`](execution.md#nothing-in-c26-has-to-change-first) | the receiver's allocator, converted | left to the library; `std::execution::task` keeps the receiver's | the allocator the task's frame came from |
| [The root's result](mp-coro.md#the-librarys-tools-against-stdexecution) | `sync_wait`: always `optional<tuple<T>>` | nothing proposed | `sync_await`: `T`, or `optional<T>` only when the operation may stop |
| [ABI](proposal.md#nothing-that-compiles-today-changes-meaning) | | no change to the frame layout, `std::coroutine_handle` or any existing signature; for an implementation that shipped `std::execution::task`, adopting the additions is an ABI decision | |

## Where to read on

The examples above use `mp_coro`, a coroutine library written the way the rules allow: `mp_coro::task<T>` and
its algorithms (`sync_await`, `when_all`, `spawn`). They need the Clang prototype. Without it, the same library builds
on any C++23 compiler through an emulation, described in
[mp-coro.md](mp-coro.md#without-compiler-support-the-emulation), with its cost in
[measurements.md](measurements.md#the-emulations-cost).

- [proposal.md](proposal.md): the language rules, the library support, open questions, and the rules against C++26.
- [execution.md](execution.md): the changes to `std::execution` and to `std::execution::task`.
- [mp-coro.md](mp-coro.md): the library on top: the task, its algorithms, the bridge to stdexec, its tools against the
  standard ones, the stop token, and the emulation.
- [alternatives.md](alternatives.md): the designs set aside, and the comparison with Capy and Corosio.
- [measurements.md](measurements.md): what is measured, and the first numbers.
- [building.md](building.md): the examples on Compiler Explorer, the Clang prototype, building, and the files.

### Labels

Each file names its label in its first paragraph, under these labels:

- **Proposed**: what this design asks the standard to add or change. The language rules, the changes to
  `std::execution::as_awaitable`, `connect-awaitable` and `std::execution::task`, and the library additions a coroutine
  framework needs (`frame_context`, a context from an allocator, the trait that tells whether an awaitable may stop, a
  cancellation point, and `frame_context_promise` as a candidate for a separate, library-only proposal).
- **Against C++26**: what that does to the current standard: what is gained, what is lost, and which behavior differs.
- **`mp_coro` only**: choices of this library and of the experiment (`mp_coro::task`, its algorithms, the bridge to
  stdexec, the emulation). None of it is proposed. Another library may decide differently.
- **Prototype**: the Clang prototype, the build and the measurements.

### Status

An experiment on branch `feature/coroutine-context`, December 2026. It is to become two WG21 papers. The first proposes
Rule 1 with `frame_context`, a context from an allocator, and the frame context in `std::execution::task`. The second
proposes Rule 2 with the trait that tells whether an awaitable may stop, a cancellation point, the changes to
`as_awaitable` and `connect-awaitable`, and `return_stopped()` in `std::execution::task`. `frame_context_promise` may
become a third, library-only one. Nothing is submitted yet. The goal is to have the design, an implementation in a
compiler, and real code to discuss.

### Terms

| Term | Meaning | Defined in |
| --- | --- | --- |
| context | what `std::current_coroutine_context()` gives a callee: `promise.context()` of the coroutine that encloses the call, converted to the parameter's type | [Rule 1](proposal.md#rule-1-stdcurrent_coroutine_context) |
| frame context | `frame_context`, the proposed vocabulary type of a context: one `std::pmr::memory_resource*` in this experiment; `frame_context{}` means `operator new` | [`frame_context`](proposal.md#frame_context) |
| stopped completion | the third way a coroutine completes, beside returning and throwing: its promise gets `return_stopped()`, and it leaves every scope and goes on to `final_suspend` | [Rule 2](proposal.md#rule-2-await_stopped-and-return_stopped) |
| may stop | an awaiter may stop unless it declares no `await_stopped()` or a `static constexpr` one that returns `false` | [Rule 2](proposal.md#rule-2-await_stopped-and-return_stopped) |
| cancellation point | a place where a requested stop takes effect: a sender that completes with `set_stopped()` if a stop has been requested, and with `set_value()` otherwise | [A cancellation point](proposal.md#a-cancellation-point) |
| root | where a chain starts and names its context itself (`main`, a callback, a coroutine of another type) | [Rule 1](proposal.md#rule-1-stdcurrent_coroutine_context) |

### References

| Reference | As this document cites it |
| --- | --- |
| P2300R10 | `std::execution`, which calls `promise.unhandled_stopped()` "a library extension of the coroutine promise interface" |
| P3552R3, P3980R1 | `std::execution::task`, with an `std::allocator_arg_t` parameter as its frame allocator channel |
| P4506R0 | proposes to standardize an ambient thread-local frame allocator slot as `std::pmr::get_current_frame_allocator()` |
| P3570R2 | added the query `get_await_completion_adaptor` ([exec.get.await.adapt]) |
| P3941R4 | Scheduler Affinity, which rewrote the cases of `as_awaitable` |
| P4089R1 | argues that `Env` in the type fragments task types |
| D4471R0 | Ian Petersen's draft, as we read it: functions returning `std::execution::function`, which allocate at `connect` and in which "stopped" is the outcome of one await |
| D4482R0 | the placeholder syntax of a `stopped { }` handler block |
| P1662R0 | asynchronous cleanup, with `co_using` |
| P2996, P3096 | C++26 reflection, which reads declarations |
| P3294 | token injection, which adds new declarations |
| cplusplus/draft#9468 | the report that the exposition-only concept `awaitable-sender` is used nowhere |
| Capy and Corosio | Vinnie Falco's design, read at `cppalliance/capy` `b2c6d83`, with the `early-quitter` example by Steve Gerbino |
| stdexec 0.11 | the implementation of `std::execution` the bridge and the examples use (0.11.0 from ConanCenter) |
| `CoroutineContextPrototype.md` | the note of the Clang prototype, with its 13 wording questions ([building.md](building.md#the-prototype-compiler)) |

[ce-1-context]: https://godbolt.org/z/EaYTYG9rd
[ce-2-stopped]: https://godbolt.org/z/7xc4bfE48
[ce-4-error-not-a-coroutine]: https://godbolt.org/z/4f7brxacW
[ce-5-error-no-return-stopped]: https://godbolt.org/z/enx6K6x7r
