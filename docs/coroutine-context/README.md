# Coroutine context and the stopped completion

C++26 standardizes `std::execution`, a model for asynchronous control flow: where work runs, how operations compose, and
how they are cancelled. Senders do that well. Business logic is another matter: a sequence of steps, branches, loops,
local variables, and cleanup when a scope ends. In a coroutine those are the statements of the language. In a sender
pipeline each becomes an algorithm: `let_value` for a step that needs the result of the previous one, and more are being
proposed for what a coroutine body gets from a pair of braces. [P3955R1] ("It's Scopes All the Way Down", Robert Leahy)
brings scopes, with asynchronous construction and destruction of objects, to `std::execution` as senders. Each such
algorithm is one more block to think about and to write, which makes such code verbose and hard to reason about.
[P2849R0], which [P3955R1] cites, says it directly: "It is becoming apparent that all the sender/receiver features are
language features being implemented in library." A coroutine has the scopes already. It lacks asynchronous destruction,
which a resumed body can get later (see [Later](proposal.md#later)).

Ian Petersen's [D4482R0] states the same goal: "Today a user has to choose between code that reads well and code with
senders' cost model and semantics." It reaches it through a programme of steps built on asynchronous functions
([D4471R0]), whose bodies are senders. This proposal works on the coroutines that C++ already has, so that every
coroutine library and its users benefit, `std::execution::task` included.

So we would like to write the logic in coroutines and the control flow in senders, and use both in one program. Two
things in C++26 stand in the way, and neither is a matter of speed. `std::execution::task` with its frames from the
global heap takes about 22 to 24 ns per call in the trees of depth 4 and 8, against about 1 ns for a sender pipeline the
compiler sees in full and 66 to 74 ns for senders type-erased at every function, which also allocate from the global
heap ([measurements](measurements.md)). The two things are a matter of what the user writes and what the compiler
checks:

- **A stop is a library convention, and it never runs the body.** A coroutine completes as stopped only through
  `unhandled_stopped()`, what [P2300R10] calls "a library extension of the coroutine promise interface". An awaiter can
  use it only if it knows the promise type and the promise has the member, and for awaiters that are not senders no
  language rule checks it: each awaiter checks the member itself, or not. After it the body never runs again and the
  frame is destroyed from outside, as a sender pipeline destroys its operation states. That is cancellation as senders
  do it, and it is enough for them, but it leaves no place for code in the body that runs on a stop, such as a
  `stopped { }` block ([D4482R0]) or asynchronous cleanup ([P1662R0]).
- **The frame allocator has to be carried by hand.** `promise_type::operator new` runs inside the call `f(args)`, before
  anyone awaits the result. [P4127R0] shows that C++ gives the allocator only two ways to get there: an
  `std::allocator_arg_t` parameter, which the standard uses, and a thread-local slot, which [P4506R0] proposes to
  standardize. Both are fast; they cost at the call sites and in what goes wrong silently ([why neither is
  enough](#why-not-allocator_arg_t-or-a-thread-local)).

Coroutine libraries also decide both their own way. Capy, for example, reports a stop as an `error_code` and passes the
frame allocator in a thread-local, and `std::execution::task` uses `unhandled_stopped()` and `allocator_arg_t`. When a
coroutine of one library calls or awaits a coroutine of another, neither the caller's frame allocator nor a stop crosses
the boundary unless both libraries follow the same convention.

A library cannot close either gap by itself. The callee's `operator new` can learn the caller's allocator only through a
parameter or a thread-local. A library can make a resumed coroutine leave its scopes only by throwing, and every `catch
(...)` on the way sees that. Otherwise it can only destroy the frame from outside, as `unhandled_stopped()` does.

This design proposes two language features, a few library additions, and changes to `std::execution` and
`std::execution::task`. With them, the frame allocator and the stopped completion pass by a standard convention between
coroutines of different libraries, `std::execution::task` included, and between coroutines and senders:

- **The caller's context.** A coroutine can take its caller's context, such as a memory resource, in a default
  argument. A call from another coroutine does not have to pass it. Only the root of the chain, such as `main`, does.
- **The stopped completion.** A coroutine can complete as stopped, beside returning a value and throwing. It
  then leaves its scopes as `co_return` does, and the coroutine that awaits it does the same, up to the first adaptor
  that handles the stop.

A stop that resumes each level and unwinds it costs what `unhandled_stopped()` costs, which is what a returned value
costs, and a frame from the caller's context costs within about a nanosecond of a frame from `allocator_arg_t`
([measurements](measurements.md)). Nothing becomes faster than C++26 at its best, and the one thing that can become
slower is a frame allocation: through `frame_context` it is a virtual call, where `allocator_arg_t` with a concrete
allocator can be inlined, and an allocator that needs [an adapter](proposal.md#a-context-from-an-allocator) also adds an
atomic increment and decrement per frame.

As they are, the features give:

- **No call site names the allocator.** Only the root of a chain does. With `allocator_arg_t` every intermediate
  signature and call forwards it, for direct calls with no wrapper that creates the coroutine in `connect` from the
  environment's allocator (a C++26 route that also avoids naming it), and with a thread-local nothing is checked.
- **A call outside a coroutine that relies on the default does not compile**, and a task type may also require the
  parameter.
- **One completion path in an awaiter.** An awaiter reports a stop by recording it and calling `resume()`, as it does
  for a value. An operation that keeps only a `std::coroutine_handle<>`, as I/O libraries do, can report a stop with
  nothing stored beside the handle. With `unhandled_stopped()` the awaiter has to capture the promise type at
  `await_suspend` from `std::coroutine_handle<Promise>` (stdexec's type-erased `__coroutine_handle<>` stores a function
  pointer beside the handle for it), require the member, and on a stop take another path: call it and resume the handle
  it returns.
- **The type says whether an awaiter may stop, and the compiler checks it.** An awaiter without `await_stopped()`, or
  with a `static constexpr` one that returns `false`, never stops in a coroutine whose promise does not also keep
  `unhandled_stopped()`, so a root can return `T` instead of `std::optional<T>` and a group of such operations cannot
  stop. Awaiting one that may stop in a coroutine that cannot complete as stopped is ill-formed. Today an awaiter that
  is not a sender reports a stop by calling `unhandled_stopped()`. No language rule checks that call, each awaiter
  checks the member itself or not, and no awaiter can declare that it never stops: as a sender every such awaitable may
  stop (`sends_stopped` is always `true` for it).

They also make more possible later. With the stopped completion the coroutine is resumed and leaves its scopes itself.
Today that changes little a user can observe: apart from a destructor that throws on the way out (see
[`std::execution`](execution.md#stdexecutiontask-adopts-the-proposal)), the destructors run at the same moment, on the
same thread and in the same order as when `std::execution::task`'s `unhandled_stopped()` destroys the frame from
outside, and no `catch` sees the stop in either case. But the body runs on the way out, so a later `stopped { }` block
or asynchronous cleanup has a place to run. After `unhandled_stopped()` there is no body left to run them in.

A Clang prototype implements both features, with the gaps listed in [Open questions](proposal.md#open-questions) and
[Wording notes](proposal.md#wording-notes). Every example below has a link to Compiler Explorer.

## Two customization points

The frame allocator and the stop are two customization points, bound at different times and in different scopes:

| | Frame allocator | Stop token, stopped completion |
| --- | --- | --- |
| Bound when | the coroutine is *created* (`f(args)`) | the coroutine is *awaited* (`co_await`, `connect`) |
| Scope | the creating coroutine's frame | the awaiting chain |
| Why not the other way | at await time the frame already exists | at creation time the stop token may be the wrong one: `when_all(f(), g())` creates both children in the caller's context, then gives them the group's token, not the caller's |
| Language support needed | a way for the callee's `operator new` to see the caller's context | a way for *any* coroutine to complete as stopped, signaled by the awaiter it is resumed from |

## The caller's context

### Why not `allocator_arg_t`, or a thread-local

[P4127R0] goes through every customization point of C++20 and finds two channels that reach `operator new` before the
frame exists: a parameter and ambient state. Each has a cost:

- **`std::allocator_arg_t`**, the channel of `std::generator` and of `std::execution::task` ([P3980R1]). Two parameters
  that have nothing to do with what the function does appear in every signature, and every call forwards them. In
  `std::execution::task` the parameter is optional, so a call that forgets them still compiles and silently allocates
  with the default allocator; a task type that requires the parameter makes every call pass it. A generic allocator
  parameter makes every coroutine a template, which cannot be compiled separately or be virtual. A fixed
  `polymorphic_allocator` puts one allocator type into every signature ([P4127R0] §7), and an allocation through it is a
  virtual call, as through `frame_context` below. `std::execution::task` also names the allocator type in its `Env`, so
  two tasks that differ only in it are different types ([P4089R2]).
- **A thread-local slot**, which [P4506R0] proposes as `std::pmr::get_current_frame_allocator()`. The signatures stay
  clean, but the allocator becomes ambient state, with the limits that [P4506R0] (§5) lists. A task created before the
  slot is set, or in an argument that suspends, gets whatever the slot holds then. A raw `resume()` that does not save
  and restore the slot can leave a pointer to a destroyed arena for the next coroutine on that thread. The slot must be
  restored before every `co_await`. It affects every coroutine created while it is set, in callbacks and unrelated
  helpers too, and it is not isolated between fibers.

Both findings hold for C++ as it is. The caller's context is a language feature: it keeps the parameter, so no state is
ambient, and the compiler fills it in at each call:

- The calls name nothing. Only the root of a chain names the context.
- A call outside a coroutine that relies on the default does not compile: the default argument is ill-formed there.
- The parameter has one type, `frame_context`, whatever the caller allocates with. The coroutine stays a function that
  is compiled separately and may be virtual, and neither its signature nor its task type names an allocator.
  `allocator_arg_t` with `std::pmr::polymorphic_allocator<>` gives a single type too, but not the two points above.
- The context is read from the calling coroutine's promise at the call, not from the thread. A task created before it
  is awaited gets its caller's context, and any executor may resume it.

Still, every coroutine declares the parameter, `frame_context = std::current_coroutine_context()`, and an allocation
through the `memory_resource*` that `frame_context` holds is a virtual call. An `allocator_arg_t` overload with a
concrete allocator can still be inlined, and it remains for code that needs that.

### How it works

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

This feature makes a call outside a coroutine ill-formed. Whether a coroutine declared without the parameter compiles is
up to the task type. `mp_coro::task` rejects it with a `static_assert`, and the candidate
[`frame_context_promise`](proposal.md#frame_context_promise-a-candidate-for-a-separate-library-only-proposal) would
reject it for every task type that uses it.

The full wording: [the caller's context](proposal.md#the-callers-context-stdcurrent_coroutine_context).

## The stopped completion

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

The full wording: [the stopped completion](proposal.md#the-stopped-completion-await_stopped-and-return_stopped).

## What changes for the standard

- [The caller's context](proposal.md#the-callers-context-stdcurrent_coroutine_context):
  `std::current_coroutine_context()` and the optional promise member `context()`.
- [The stopped completion](proposal.md#the-stopped-completion-await_stopped-and-return_stopped): the optional awaiter
  member `await_stopped()` and the optional promise member `return_stopped()`.
- [Library support](proposal.md#library-support): the vocabulary type `frame_context`, [a context from an
  allocator](proposal.md#a-context-from-an-allocator), a trait that tells whether an awaitable may stop, and [a
  cancellation point](proposal.md#a-cancellation-point). `frame_context_promise` is a candidate for a separate,
  library-only proposal.
- [`std::execution`](execution.md): `as_awaitable` gets a branch for a promise with `return_stopped()`,
  `connect-awaitable-promise` gets `return_stopped()`, and `std::execution::task` adopts both features.
- [Nothing that compiles today changes meaning](proposal.md#nothing-that-compiles-today-changes-meaning), except that a
  stopped `std::execution::task` is resumed and unwinds itself, and except an awaiter or a promise that already has a
  member named `await_stopped` or `return_stopped` for another purpose.

## Differences at a glance

| | C++26 | Proposed | | --- | --- | --- | | [The frame allocator reaches a callee](proposal.md#the-callers-context-stdcurrent_coroutine_context) | an `allocator_arg_t` parameter on every signature and call site (`std::execution::task`); outside the standard, a thread-local slot (Capy, proposed by [P4506R0]) | a `frame_context` parameter with the default `std::current_coroutine_context()`; the call sites name nothing | | [A call does not pass the context](proposal.md#the-callers-context-stdcurrent_coroutine_context) | an omitted `allocator_arg_t` silently gives the default allocator | a call that uses the default outside a coroutine is ill-formed; a task type may also require the parameter | | [A frame allocation](execution.md#lost) | with `allocator_arg_t` and a concrete allocator, can be inlined | a virtual call if `frame_context` holds a `memory_resource*`; `allocator_arg_t` remains | | [A coroutine completes as stopped](proposal.md#the-stopped-completion-await_stopped-and-return_stopped) | only through `unhandled_stopped()`; the body never runs again and the frame is destroyed from outside | any coroutine whose promise has `return_stopped()`; the body is resumed and leaves its scopes | | [An awaiter reports a stop](proposal.md#how-a-stop-travels) | calls `promise.unhandled_stopped()` and resumes the handle it returns, so it needs `std::coroutine_handle<Promise>` at `await_suspend`, or a pointer captured from it beside a `std::coroutine_handle<>`, and a promise that has the member | records the stop and calls `resume()`, as for a value; `std::coroutine_handle<>` is enough | | [`catch (...)` on a stop](proposal.md#the-stopped-completion-await_stopped-and-return_stopped) | not entered (the body never runs again) | not entered | | [Awaiting something that may stop without a stop hook](proposal.md#the-stopped-completion-await_stopped-and-return_stopped) | for a sender, a compile error inside the sender-awaitable, whose receiver calls `unhandled_stopped()`; an awaiter that calls `unhandled_stopped()` itself is checked by no language rule; with `with_awaitable_senders`, a stop that reaches a caller without `unhandled_stopped()` calls `std::terminate` | ill-formed for every awaiter that may stop | | [An awaited sender completes with `set_stopped()`](execution.md#as_awaitable-chooses-by-the-promise) | `unhandled_stopped()`; the coroutine is never resumed | with `return_stopped()` the coroutine is resumed and unwinds; without it, as in C++26 | | [The stop token reaches what a coroutine awaits](proposal.md#the-await-time-environment-nothing-new) | `get_stop_token(get_env(h.promise()))` | the same, nothing new | | [Can this awaitable stop?](proposal.md#whether-an-awaitable-may-stop) | `sends_stopped` is always `true` for an awaitable that is not otherwise a sender | a trait (name open) | | [A cancellation point](proposal.md#a-cancellation-point) | two statements (`read_env(get_stop_token)`, then `just_stopped()`), or stdexec's `exec::unless_stop_requested` | one object, which does not suspend without a stop (a library type; it works in C++26 too) | | [The task type's parameters](execution.md#stdexecutiontask-adopts-the-proposal) | `task<T, Env>` | `Env` stays in `std::execution::task`, but neither the frame allocator nor the stop token has to be in a task's type | | [ABI](proposal.md#nothing-that-compiles-today-changes-meaning) | | no change to the frame layout, `std::coroutine_handle` or any existing signature; for an implementation that shipped `std::execution::task`, adopting the additions is an ABI decision |

## Where to read on

The examples above use `mp_coro`, a coroutine library that implements the proposal. They need the Clang prototype.

- [proposal.md](proposal.md): the language features, the library support, compatibility, and the open questions with the
  answers we propose.
- [execution.md](execution.md): what the proposal brings to `std::execution`, and how `std::execution::task` adopts it.
- [adopting.md](adopting.md): what the author of a coroutine library does to adopt the proposal and what it gains,
  first between coroutines, then with senders, and what a library pays without the language features.
- [alternatives.md](alternatives.md): the designs set aside, and the comparison with Capy.
- [measurements.md](measurements.md): the numbers behind the performance statements.
- [building.md](building.md): the examples on Compiler Explorer, the Clang prototype, building, and the files.

### Status

An experiment on branch `feature/coroutine-context`, December 2026. It is to become two WG21 papers. The first proposes
the caller's context with `frame_context`, a `frame_context` made from a receiver's allocator, and the frame context in
`std::execution::task`. The second proposes the stopped completion with the trait that tells whether an awaitable may
stop, a cancellation point, the changes to `as_awaitable` and `connect-awaitable`, and `return_stopped()` in
`std::execution::task`. `frame_context_promise` may become a third, library-only one. Separately, [a destructor that
throws while a coroutine is destroyed](proposal.md#related-a-destructor-that-throws-while-a-coroutine-is-destroyed) is a
defect of C++20 that needs a fix of its own. Nothing is submitted yet. The goal is to have the design, an implementation
in a compiler, and real code to discuss.

### Terms

| Term | Meaning | Defined in |
| --- | --- | --- |
| context | what `std::current_coroutine_context()` gives a callee: `promise.context()` of the coroutine that encloses the call, converted to the parameter's type | [The caller's context](proposal.md#the-callers-context-stdcurrent_coroutine_context) |
| frame context | `frame_context`, the proposed vocabulary type of a context: one `std::pmr::memory_resource*` in this experiment; `frame_context{}` means `operator new` | [`frame_context`](proposal.md#frame_context) |
| stopped completion | the third way a coroutine completes, beside returning and throwing: its promise gets `return_stopped()`, and it leaves every scope and goes on to `final_suspend` | [The stopped completion](proposal.md#the-stopped-completion-await_stopped-and-return_stopped) |
| may stop | an awaiter may stop unless it declares no `await_stopped()` or a `static constexpr` one that returns `false` | [The stopped completion](proposal.md#the-stopped-completion-await_stopped-and-return_stopped) |
| cancellation point | a place where a requested stop takes effect: completes as stopped if a stop has been requested, and does nothing otherwise; a sender in a pipeline, and in a coroutine an awaiter that does not suspend without a stop | [A cancellation point](proposal.md#a-cancellation-point) |
| root | where a chain starts and names its context itself (`main`, a callback, a coroutine of another type) | [The caller's context](proposal.md#the-callers-context-stdcurrent_coroutine_context) |

### References

| Reference | As this document cites it |
| --- | --- |
| [P2300R10] | `std::execution`, which calls `promise.unhandled_stopped()` "a library extension of the coroutine promise interface" |
| [P3552R3], [P3980R1] | `std::execution::task`, with an `std::allocator_arg_t` parameter as its frame allocator channel |
| [P4127R0] | "The Coroutine Frame Allocator Timing Problem": only a parameter or ambient state reaches `operator new`, and what `allocator_arg_t` costs (§7) |
| [P4506R0] | "Coroutine Frame Allocator Customization Without Parameter Pollution": proposes a thread-local frame allocator slot as `std::pmr::get_current_frame_allocator()`, with its six limits (§5) |
| [P3570R2] | added the query `get_await_completion_adaptor` ([\[exec.get.await.adapt\]]) |
| [P3941R4] | Scheduler Affinity, which rewrote the cases of `as_awaitable` |
| [P2849R0] | "async-object - aka async-RAII": "all the sender/receiver features are language features being implemented in library" (§3) |
| [P3955R1] | "It's Scopes All the Way Down": scopes, with asynchronous construction and destruction, in `std::execution` |
| [P4089R2] | argues that `Env` in the type fragments task types |
| [D4471R0] | "Asynchronous Functions: Coroutines That Return `std::execution::function`" (draft), as we read it: functions returning `std::execution::function`, which allocate at `connect` and in which "stopped" is the outcome of one await |
| [D4482R0] | "Direct-Style Asynchronous C++ with the Cost Model of Senders" (draft): the same goal as ours, and the placeholder syntax of a `stopped { }` handler block |
| [P1662R0] | asynchronous cleanup, with `co_using` |
| [P2996], [P3096] | C++26 reflection, which reads declarations |
| [P3294] | token injection, which adds new declarations |
| [cplusplus/draft#9468] | the report that the exposition-only concept `awaitable-sender` is used nowhere |
| [Capy] and [Corosio] | coroutine libraries, read at `cppalliance/capy` `b2c6d83`, with the `early-quitter` example by Steve Gerbino |
| [stdexec 0.11] | the implementation of `std::execution` the bridge and the examples use (0.11.0 from ConanCenter) |
| [`CoroutineContextPrototype.md`] | the note of the Clang prototype, with its 13 wording questions ([building.md](building.md#the-prototype-compiler)) |

[ce-1-context]: https://godbolt.org/z/EaYTYG9rd
[ce-2-stopped]: https://godbolt.org/z/7xc4bfE48
[ce-4-error-not-a-coroutine]: https://godbolt.org/z/4f7brxacW
[ce-5-error-no-return-stopped]: https://godbolt.org/z/enx6K6x7r
[\[exec.get.await.adapt\]]: https://eel.is/c++draft/exec.get.await.adapt
[P1662R0]: https://wg21.link/p1662r0
[P2300R10]: https://wg21.link/p2300r10
[P2849R0]: https://wg21.link/p2849r0
[P2996]: https://wg21.link/p2996
[P3096]: https://wg21.link/p3096
[P3294]: https://wg21.link/p3294
[P3552R3]: https://wg21.link/p3552r3
[P3570R2]: https://wg21.link/p3570r2
[P3941R4]: https://wg21.link/p3941r4
[P3955R1]: https://wg21.link/p3955r1
[P3980R1]: https://wg21.link/p3980r1
[P4089R2]: https://isocpp.org/files/papers/P4089R2.pdf
[P4127R0]: https://wg21.link/p4127r0
[P4506R0]: https://isocpp.org/files/papers/P4506R0.pdf
[cplusplus/draft#9468]: https://github.com/cplusplus/draft/issues/9468
[D4471R0]: https://isocpp.org/files/papers/D4471R0.html
[D4482R0]: https://isocpp.org/files/papers/D4482R0.html
[Capy]: https://github.com/cppalliance/capy/tree/b2c6d83
[Corosio]: https://github.com/cppalliance/corosio
[stdexec 0.11]: https://github.com/NVIDIA/stdexec/tree/v0.11.0
[`CoroutineContextPrototype.md`]: https://github.com/mpusz/llvm-project/blob/feature/coroutine-context/clang/docs/CoroutineContextPrototype.md
