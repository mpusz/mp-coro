# Coroutine context and the stopped completion

C++26 standardizes `std::execution`, a model for asynchronous control flow: where work runs, how operations compose,
and how they are cancelled. Senders do that well. Business logic is another matter: a sequence of steps, branches,
loops, local variables, and cleanup when a scope ends. In a coroutine those are the statements of the language. In a
sender pipeline each becomes an algorithm: `let_value` for a step that needs the result of the previous one, and more
are being proposed for what a coroutine body gets from a pair of braces. [P3955R1] ("It's Scopes All the Way Down",
Robert Leahy) brings scopes, with asynchronous construction and destruction of objects, to `std::execution` as
senders. Each such algorithm is one more block to think about and to write, which makes such code verbose and hard to
reason about. [P2849R0], which [P3955R1] cites, says it directly: "It is becoming apparent that all the sender/receiver
features are language features being implemented in library." A coroutine has the scopes already. What it lacks is
asynchronous destruction, which a resumed body can get later (see [Later](proposal.md#later)).

Ian Petersen's [D4482R0] states the same goal: "Today a user has to choose between code that reads well and code with
senders' cost model and semantics." It reaches it through a programme of steps built on asynchronous functions
([D4471R0]), whose bodies are senders. This proposal removes the two costs below from the coroutines that C++ already
has, so that every coroutine library and its users benefit, `std::execution::task` included.

So we would like to write the logic in coroutines and the control flow in senders, and use both in one program. That
works only if a coroutine does not cost much more than the same logic written with senders. How much more is
acceptable depends on the domain: for most code a few nanoseconds per call are worth the readability, and where every
nanosecond counts, senders stay the tool. Today a coroutine has two costs that a sender does not:

- **It cannot complete as stopped.** A stop either throws, or ends the coroutine from outside:
  `unhandled_stopped()` is what [P2300R10] calls "a library extension of the coroutine promise interface". Only a promise
  that has it can await a sender that may stop. After it, the coroutine's body never runs again and its frame is
  destroyed from outside. So there is no place for a later language feature that runs code in the body on a stop, such
  as a `stopped { }` block ([D4482R0]) or asynchronous cleanup ([P1662R0]).
- **Every call allocates a frame.** `promise_type::operator new` runs inside the call `f(args)`, before anyone awaits
  the result. The standard's way to choose its memory is an `std::allocator_arg_t, Alloc` pair in every signature and
  at every call (`std::generator`, and `std::execution::task` from [P3552R3]). A call that forgets it compiles, if the
  allocator type is default-constructible, and silently allocates with a default-constructed allocator. The other
  channel is an ambient thread-local slot (Capy, and [P4506R0], which proposes it as
  `std::pmr::get_current_frame_allocator()`).

Both are also why coroutine libraries do not work together. Each decides them its own way, so when a coroutine of one
library calls or awaits a coroutine of another, neither the caller's frame allocator nor a stopped completion crosses
the boundary unless both libraries follow the same convention.

A library cannot remove either cost by itself. The callee's `operator new` can learn the caller's allocator only
through a parameter or a thread-local. A library can make a resumed coroutine leave its scopes only by throwing, and
every `catch (...)` on the way sees that.

This design proposes two language rules, a few library additions, and changes to `std::execution` and
`std::execution::task`. With them, the frame allocator and the stopped completion pass by one standard convention
between coroutines of different libraries, `std::execution::task` included, and between coroutines and senders:

- **Rule 1, the caller's context.** A coroutine can take its caller's context, such as a memory resource, in a default
  argument. A call from another coroutine does not have to pass it. Only the root of the chain, such as `main`, does.
- **Rule 2, the stopped completion.** A coroutine can complete as stopped, beside returning a value and throwing. It
  then leaves its scopes as `co_return` does, and the coroutine that awaits it does the same, up to the first adaptor
  that handles the stop.

What that gives, for the same logic, a tree of calls in which every call waits for one result and computes on it
([measurements](measurements.md#the-same-logic-as-coroutines-and-as-senders)), in ns per call:

| | Frames from the global heap | Frames from one arena |
| --- | ---: | ---: |
| Senders, the whole pipeline visible to the compiler | 0.2 to 1.3 (no frames) | |
| Senders, type-erased per function | 55 to 76 | |
| `std::execution::task`, the arena passed with `allocator_arg_t` | 30 to 49 | 22 to 42 |
| The same, without scheduler affinity (`inline_scheduler`) | | 15 to 36 |
| A coroutine task with this proposal, the arena as the caller's context | 18 to 20 | 11 to 13 |
| The same, its frames elided by the compiler (HALO) | 6 to 9 (no allocation) | |

Senders win only while the compiler sees the whole pipeline. Logic split into functions that are compiled separately
has to type-erase its senders, and each then allocates its operation state. Both coroutine task types allocate from the
same arena in the second column. The proposal does not make the allocation itself cheaper: it brings the arena to every
frame with nothing written at the calls, where `std::execution::task` needs `allocator_arg_t` at every signature and
call. What still separates the two task types is not the proposal either. Most of it is scheduler affinity, which
`std::execution::task` has and `mp_coro::task` does not: without it, `std::execution::task` takes 15 to 16 ns per call
in trees of 31 calls or more, against 11 to 13. And no compiler elides a frame of `std::execution::task` in stdexec,
even where it sees the calls. A stop costs a coroutine that adopts the proposal what a returned value costs.

A Clang prototype implements both rules. Every example below has a link to Compiler Explorer.

## Two customization points

The frame allocator and the stop are two customization points, bound at different times and in different scopes:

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
[`frame_context_promise`](proposal.md#frame_context_promise-a-candidate-for-a-separate-library-only-proposal) would
reject it for every task type that uses it.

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
- [Library support](proposal.md#library-support): the vocabulary type `frame_context`, [a context from an
  allocator](proposal.md#a-context-from-an-allocator), a trait that tells whether an awaitable may stop, and [a
  cancellation point](proposal.md#a-cancellation-point). `frame_context_promise` is a candidate for a separate,
  library-only proposal.
- [`std::execution`](execution.md): `as_awaitable` gets a branch for a promise with `return_stopped()`,
  `connect-awaitable-promise` gets `return_stopped()`, and `std::execution::task` adopts both rules.
- [Nothing that compiles today changes meaning](proposal.md#nothing-that-compiles-today-changes-meaning), except that a
  stopped `std::execution::task` is resumed and unwinds itself, and except an awaiter or a promise that already has a
  member named `await_stopped` or `return_stopped` for another purpose.

## Differences at a glance

| | C++26 | Proposed |
| --- | --- | --- |
| [The frame allocator reaches a callee](proposal.md#rule-1-stdcurrent_coroutine_context) | an `allocator_arg_t` parameter on every signature and call site (`std::execution::task`); outside the standard, a thread-local slot (Capy, proposed by [P4506R0]) | a `frame_context` parameter with the default `std::current_coroutine_context()`; the call sites name nothing |
| [A call does not pass the context](proposal.md#rule-1-stdcurrent_coroutine_context) | an omitted `allocator_arg_t` silently gives the default allocator | a call that uses the default outside a coroutine is ill-formed; a task type may also require the parameter |
| [A frame allocation](execution.md#lost) | with `allocator_arg_t` and a concrete allocator, can be inlined | a virtual call if `frame_context` holds a `memory_resource*`; `allocator_arg_t` remains |
| [A coroutine completes as stopped](proposal.md#rule-2-await_stopped-and-return_stopped) | only through `unhandled_stopped()`; the body never runs again and the frame is destroyed from outside | any coroutine whose promise has `return_stopped()`; the body is resumed and leaves its scopes |
| [`catch (...)` on a stop](proposal.md#rule-2-await_stopped-and-return_stopped) | not entered (the body never runs again) | not entered |
| [Awaiting something that may stop without a stop hook](proposal.md#rule-2-await_stopped-and-return_stopped) | a compile error only for senders; with `with_awaitable_senders`, a stop that reaches a caller without `unhandled_stopped()` calls `std::terminate` | ill-formed for every awaiter that may stop |
| [An awaited sender completes with `set_stopped()`](execution.md#as_awaitable-chooses-by-the-promise) | `unhandled_stopped()`; the coroutine is never resumed | with `return_stopped()` the coroutine is resumed and unwinds; without it, as in C++26 |
| [The stop token reaches what a coroutine awaits](proposal.md#the-await-time-environment-nothing-new) | `get_stop_token(get_env(h.promise()))` | the same, nothing new |
| [Can this awaitable stop?](proposal.md#whether-an-awaitable-may-stop) | `sends_stopped` is always `true` for an awaitable that is not otherwise a sender | a trait (name open) |
| [A cancellation point](proposal.md#a-cancellation-point) | two statements (`read_env(get_stop_token)`, then `just_stopped()`) | one object, which does not suspend without a stop |
| [The task type's parameters](execution.md#stdexecutiontask-adopts-the-proposal) | `task<T, Env>` | `Env` stays in `std::execution::task`, but neither the frame allocator nor the stop token has to be in a task's type |
| [ABI](proposal.md#nothing-that-compiles-today-changes-meaning) | | no change to the frame layout, `std::coroutine_handle` or any existing signature; for an implementation that shipped `std::execution::task`, adopting the additions is an ABI decision |

## Where to read on

The examples above use `mp_coro`, a coroutine library that implements the proposal. They need the Clang prototype.

- [proposal.md](proposal.md): the language rules, the library support, compatibility, and the open questions with the
  answers we propose.
- [execution.md](execution.md): what the proposal brings to `std::execution`, and how `std::execution::task` adopts it.
- [adopting.md](adopting.md): what the author of a coroutine library does to adopt the proposal and what it gains,
  first between coroutines, then with senders, and what a library pays without the language rules.
- [alternatives.md](alternatives.md): the designs set aside, and the comparison with Capy and Corosio.
- [measurements.md](measurements.md): the numbers behind the performance statements.
- [building.md](building.md): the examples on Compiler Explorer, the Clang prototype, building, and the files.

### Status

An experiment on branch `feature/coroutine-context`, December 2026. It is to become two WG21 papers. The first proposes
Rule 1 with `frame_context`, a `frame_context` made from a receiver's allocator, and the frame context in
`std::execution::task`. The second proposes Rule 2 with the trait that tells whether an awaitable may stop, a
cancellation point, the changes to `as_awaitable` and `connect-awaitable`, and `return_stopped()` in
`std::execution::task`. `frame_context_promise` may become a third, library-only one. Separately, [a destructor that
throws while a coroutine is destroyed](proposal.md#related-a-destructor-that-throws-while-a-coroutine-is-destroyed) is a
defect of C++20 that needs a fix of its own. Nothing is submitted yet. The goal is to have the design, an implementation
in a compiler, and real code to discuss.

### Terms

| Term | Meaning | Defined in |
| --- | --- | --- |
| context | what `std::current_coroutine_context()` gives a callee: `promise.context()` of the coroutine that encloses the call, converted to the parameter's type | [Rule 1](proposal.md#rule-1-stdcurrent_coroutine_context) |
| frame context | `frame_context`, the proposed vocabulary type of a context: one `std::pmr::memory_resource*` in this experiment; `frame_context{}` means `operator new` | [`frame_context`](proposal.md#frame_context) |
| stopped completion | the third way a coroutine completes, beside returning and throwing: its promise gets `return_stopped()`, and it leaves every scope and goes on to `final_suspend` | [Rule 2](proposal.md#rule-2-await_stopped-and-return_stopped) |
| may stop | an awaiter may stop unless it declares no `await_stopped()` or a `static constexpr` one that returns `false` | [Rule 2](proposal.md#rule-2-await_stopped-and-return_stopped) |
| cancellation point | a place where a requested stop takes effect: completes as stopped if a stop has been requested, and does nothing otherwise; a sender in a pipeline, and in a coroutine an awaiter that does not suspend without a stop | [A cancellation point](proposal.md#a-cancellation-point) |
| root | where a chain starts and names its context itself (`main`, a callback, a coroutine of another type) | [Rule 1](proposal.md#rule-1-stdcurrent_coroutine_context) |

### References

| Reference | As this document cites it |
| --- | --- |
| [P2300R10] | `std::execution`, which calls `promise.unhandled_stopped()` "a library extension of the coroutine promise interface" |
| [P3552R3], [P3980R1] | `std::execution::task`, with an `std::allocator_arg_t` parameter as its frame allocator channel |
| [P4506R0] | proposes to standardize an ambient thread-local frame allocator slot as `std::pmr::get_current_frame_allocator()` |
| [P3570R2] | added the query `get_await_completion_adaptor` ([\[exec.get.await.adapt\]]) |
| [P3941R4] | Scheduler Affinity, which rewrote the cases of `as_awaitable` |
| [P2849R0] | Kirk Shoop, "async-object - aka async-RAII": "all the sender/receiver features are language features being implemented in library" (§3) |
| [P3955R1] | Robert Leahy, "It's Scopes All the Way Down": scopes, with asynchronous construction and destruction, in `std::execution` |
| [P4089R1] | argues that `Env` in the type fragments task types |
| [D4471R0] | Ian Petersen, "Asynchronous Functions: Coroutines That Return `std::execution::function`" (draft), as we read it: functions returning `std::execution::function`, which allocate at `connect` and in which "stopped" is the outcome of one await |
| [D4482R0] | Ian Petersen, "Direct-Style Asynchronous C++ with the Cost Model of Senders" (draft): the same goal as ours, and the placeholder syntax of a `stopped { }` handler block |
| [P1662R0] | asynchronous cleanup, with `co_using` |
| [P2996], [P3096] | C++26 reflection, which reads declarations |
| [P3294] | token injection, which adds new declarations |
| [cplusplus/draft#9468] | the report that the exposition-only concept `awaitable-sender` is used nowhere |
| Capy and Corosio | Vinnie Falco's design, read at `cppalliance/capy` `b2c6d83`, with the `early-quitter` example by Steve Gerbino |
| stdexec 0.11 | the implementation of `std::execution` the bridge and the examples use (0.11.0 from ConanCenter) |
| `CoroutineContextPrototype.md` | the note of the Clang prototype, with its 13 wording questions ([building.md](building.md#the-prototype-compiler)) |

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
[P4089R1]: https://wg21.link/p4089r1
[P4506R0]: https://isocpp.org/files/papers/P4506R0.pdf
[cplusplus/draft#9468]: https://github.com/cplusplus/draft/issues/9468
[D4471R0]: https://isocpp.org/files/papers/D4471R0.html
[D4482R0]: https://isocpp.org/files/papers/D4482R0.html
