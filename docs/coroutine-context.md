# Coroutine context and the stopped completion in the language

Status: experiment on branch `feature/coroutine-context`, December 2026. Nothing is submitted yet. The goal is to
have the design, an implementation in a compiler, and real code to discuss.

**How to read this note.** Three kinds of statements are kept apart, under these labels:

- **Proposed**: what the papers ask the standard to add or change. The language rules, the change to
  `std::execution::as_awaitable`, and the library names a coroutine framework needs (`frame_context`, possibly
  `frame_context_promise`).
- **Against C++26**: what that does to the current standard. What is gained, what is lost, which behavior differs.
- **`mp_coro` only**: choices of this library and of the experiment (`mp_coro::task`, its algorithms, the bridge to
  stdexec, the emulation). Not proposed; another library may decide differently.

A chapter of a single kind says so under its heading; a mixed one has a subsection per kind.

The branch shows the target interfaces: `mp_coro::task<T>` and the library's existing algorithms (`sync_await`,
`when_all`, `spawn`) written as the language rules would let them be written. A Clang prototype implements the rules;
the examples that use them need it. Without it the same library builds on any C++23 compiler through an emulation,
kept apart and described at the end with its cost.

## The claim

Scope: against C++26, the problem the proposal solves.

C++20 coroutines left two things to libraries, and every library now solves them differently:

1. **Which allocator a coroutine frame comes from.** `promise_type::operator new` runs inside the call `f(args)`,
   before anyone awaits the result, so the callee cannot learn its caller's allocator. Today's channels are an
   `std::allocator_arg_t` parameter on every signature and call site (`std::execution::task`, P3552R3/P3980R1) or an
   ambient thread-local slot (Capy; P4506R0 proposes to standardize it as `std::pmr::get_current_frame_allocator()`).
2. **Cancellation.** A coroutine can return or throw; it cannot *stop*. `std::execution` added
   `promise.unhandled_stopped()` as what P2300R10 itself calls "a library extension of the coroutine promise interface";
   a stop that propagates into a coroutine whose promise lacks it calls `std::terminate`. Capy reports a stop as an
   `error_code` that every level checks by hand.

These are **two different customization points, bound at different times and in different scopes**:

| | Frame allocator | Stop token, stopped completion |
| --- | --- | --- |
| Bound when | the coroutine is *created* (`f(args)`) | the coroutine is *awaited* (`co_await`, `connect`) |
| Scope | the creating coroutine's frame | the awaiting chain |
| Why not the other way | at await time the frame already exists | at creation time the stop token may be the wrong one: `when_all(f(), g())` creates both children in the caller's context, then gives them the group's token, not the caller's |
| Language support needed | a way for the callee's `operator new` to see the caller's context | a way for *any* coroutine to complete as stopped, signaled by the awaiter it is resumed from |

## What the user writes

Scope: mixed; the bullets after the example say which property comes from the proposal and which from `mp_coro`.

```cpp
// Declaration: one parameter, filled by the compiler at every call site.
mp_coro::task<int> leaf(int x, frame_context ctx = std::current_coroutine_context());

mp_coro::task<int> middle(int x, frame_context ctx = std::current_coroutine_context())
{
  guard g;                                             // destroyed on every exit, a stop included
  co_await mp_coro::stop_if_requested;                 // a cancellation point
  co_return co_await leaf(x) + co_await leaf(x + 1);   // the allocator and the stop token flow by themselves
}

mp_coro::task<int> fallback(frame_context ctx = std::current_coroutine_context())
{
  if (auto v = co_await mp_coro::stopped_as_optional(middle(1)))   // what a `stopped { }` handler would do
    co_return *v;
  co_return -1;
}

// Root: the allocator once, at creation; the stop token once, at the await.
mp_coro::inplace_stop_source src;
std::optional<int> r = mp_coro::sync_await(fallback(frame_context{&arena}), src.get_token());
// an optional because a task may complete as stopped; here it never is empty: `fallback` handles the stop (-1)
```

This is adapted from `example/coroutine_context.cpp`, which checks every step and writes
`mp_coro::current_coroutine_context()` in place of `std::current_coroutine_context()`. As implementations write
`std::source_location::current()`, it is an ordinary function whose own default argument is the compiler's builtin
(`__builtin_current_coroutine_context()` in the prototype); the compiler evaluates that default argument at the
outermost call site.

The example is `mp_coro` code. Its properties come from two places.

**From the proposed rules** (any coroutine type that adopts them):

- **The context flows by itself.** `std::current_coroutine_context()` in a default argument is evaluated at each
  call site, as `std::source_location::current()` is: called from a coroutine, it is that coroutine's context, so the
  call sites name nothing. It may be written in the declaration of any function, a plain function that returns a task
  included (`task<int> middle_twice(int x, frame_context ctx = std::current_coroutine_context())`); what has to be a
  coroutine is the call site that uses the default. A call that uses it where no coroutine encloses the call is
  ill-formed, so there the caller passes the context explicitly: a root (`main`, a callback, a coroutine of another
  type) as above, a plain function the context it received.
- **Stopped is a third completion.** When an awaiter reports a stop (its `await_stopped()` returns `true` after the
  resumption, see [Await time](#await-time-await_stopped-and-return_stopped)), the awaiting coroutine's promise gets
  `return_stopped()`, as `co_return;` gives it `return_void()`; then the coroutine leaves every scope (the destructors
  run, no `catch` sees it, `catch (...)` included) and goes on to `final_suspend`. Its own awaiter then reports the
  stop to its parent, and so on up to the first adaptor that handles it.
- **Nothing to write at the intermediate levels.** `middle` does not test what `leaf` returned for a stop, nor
  forward one: a stop from either `co_await leaf(...)` unwinds it as well. `co_await mp_coro::stop_if_requested` is
  optional: it only makes `middle` itself a place where a requested stop takes effect, before it calls `leaf`.

**From `mp_coro::task`** (`mp_coro` only):

- **One template parameter.** `mp_coro::task<T>` has neither the allocator nor the stop token nor an environment in
  its type. The allocator travels as a call parameter, the stop token through the await.
- **A missing context does not compile.** A `task` coroutine without a `frame_context` parameter is ill-formed (the
  library's promise constructor says so in a `static_assert`), so a context cannot be dropped by accident halfway down
  a chain. `frame_context{}` means `operator new`.
- **The names** `stop_if_requested`, `stopped_as_optional`, `sync_await` and the token type are the library's.

### The library's algorithms

Scope: `mp_coro` only. They show what the rules allow a library to write; none of them is proposed.

- **`sync_await(a, token = {})`** returns an optional (`stopped_optional<T>`: `std::optional<T>`, with `std::monostate`
  for `void` and `std::reference_wrapper` for a reference) when `a` may complete as stopped (`may_stop<A>`: its awaiter
  declares an `await_stopped()` that is not a `static constexpr` `false`), and `T` otherwise, with or without a token.
  The optional is empty whether the stop was requested through `token` or an awaited operation decided to stop by
  itself; `std::this_thread::sync_wait` returns an optional for the same reason.
- **`when_all(a...)`** owns an `inplace_stop_source` for its operations and forwards the awaiting coroutine's stop
  request to it. An operation that fails or completes as stopped asks the others to stop. The group completes with
  the exception that arrived first if any operation failed, otherwise as stopped if any stopped, otherwise with the
  values: the semantics of `std::execution::when_all`. A group may stop only if one of its operations may.
- **`when_any(a...)`**: the first operation to complete, with a value, an exception or as stopped, decides the
  result; the others are asked to stop, and the group completes when all of them did, as stopped if the awaiting
  coroutine requested a stop and one of the operations may stop. The semantics of stdexec's `exec::when_any`.
- **`spawn(a)`**: an operation that completes as stopped has nothing to report; an exception still terminates.
- **Leaves and adaptors** (`mp-coro/stop.h`): `stop_if_requested` (a cancellation point), `until_stopped` (suspends
  until a stop is requested, a stand-in for pending I/O), `co_await get_stop_token` (a convenience of this library;
  `std::execution::task` spells it `co_await read_env(get_stop_token)`), `stopped_as_optional(a)` (handles the stop
  of one await and can be awaited in a coroutine whose promise has no `return_stopped()`), and the concept
  `may_stop<A>`.

## The language rules

Scope: proposed. Implemented in Clang, branch
[`feature/coroutine-context`](https://github.com/mpusz/llvm-project/tree/feature/coroutine-context) of
`mpusz/llvm-project`. The note `clang/docs/CoroutineContextPrototype.md` there describes the prototype and lists 13
wording questions it raised.

### Creation time: `std::current_coroutine_context()`

- **[support.coroutine]**: like `std::source_location::current()`, in a default argument it is evaluated at the call
  site. There it is `promise.context()` of the coroutine that encloses the call, converted to the parameter's type.
  Written directly in a coroutine body it is that coroutine's `promise.context()`.
- Evaluated where no coroutine encloses it, it is **ill-formed**: a call in a function that is not a coroutine that
  uses such a default argument, a call in a lambda inside a coroutine included (a lambda that is itself a coroutine
  uses its own promise), or the expression written directly in the body of a function that is not a coroutine.
  Writing it as a default argument is allowed in the declaration of any function; only its use is checked. A plain
  function may therefore declare the parameter with this default: called from a coroutine it gets that coroutine's
  context, called from elsewhere it needs an explicit argument. A context silently lost would make the feature
  pointless. Default arguments do not survive a function pointer, `std::invoke`,
  `std::function` or `std::bind`; there the context is passed explicitly anyway.
- **[dcl.fct.def.coroutine]**: the optional promise member `context()`.
- Nothing else changes. The parameter reaches `operator new` and the promise constructor through today's parameter
  preview. It is an ordinary parameter, so the language change alters no ABI; a function that adopts the parameter
  changes its own signature, as adding any parameter does.
- Making the parameter implicit is tempting, but not proposed; see
  [An implicit context parameter](#an-implicit-context-parameter).

### Await time: `await_stopped()` and `return_stopped()`

- **[expr.await]**: an awaiter may declare `bool await_stopped()`. On every path that would call `await_resume()`
  (`await_ready()` returned `true`, `await_suspend()` returned `false`, or the coroutine was resumed), the generated
  code first asks `await_stopped()`. When it returns `true`, the coroutine calls the promise's `return_stopped()`
  instead of `return_value()` or `return_void()`, at the same moment as they: before it leaves any scope. Then it
  leaves every live scope, running the destructors as `co_return` does, and goes on to `final_suspend`. A stop is
  thus `{ p.return_stopped(); goto final-suspend; }` at the suspend point, the form of [stmt.return.coroutine], except
  that no handler of the body is entered on the way out.
- An awaiter that cannot stop declares no `await_stopped()`, or a `static constexpr` one that returns `false`; then
  no check is generated.
- **[dcl.fct.def.coroutine]**: the awaiters of `initial_suspend()` and `final_suspend()` must not be able to stop;
  if one can, the coroutine is ill-formed. At the final suspend point the coroutine is already complete, so there
  is nothing left to unwind. At the initial one a stop could skip the body, but that would give every coroutine of
  the task type a cancellation point its author did not write; a coroutine that wants one at its start awaits a
  cancellation point as its first statement (in `mp_coro`, `co_await stop_if_requested`).
- **[dcl.fct.def.coroutine]**: the optional promise member `return_stopped()`, non-throwing. Awaiting an awaiter that
  may stop in a coroutine whose promise has no `return_stopped()` is **ill-formed**, for the same reason as a missing
  context. Such a coroutine awaits through an adaptor that handles the stop and whose awaiter declares no
  `await_stopped()` (in `mp_coro`, `stopped_as_optional`).
- **How a stop travels.** The leaf that observes a stop records it in its awaiter, which lives in the frame, and
  calls an ordinary `resume()`. The coroutine unwinds and completes as stopped; at `final_suspend` it transfers to its
  parent, whose task awaiter's `await_stopped()` reads the child's promise, and the parent does the same.
- No new member of `std::coroutine_handle<>`, no change to the frame layout: **no ABI change**. A leaf that holds only
  a `std::coroutine_handle<>` can signal a stop, because it only needs `resume()`.
- **Later**: a `stopped { }` handler block (D4482R0 placeholder syntax) and asynchronous cleanup (`co_await` in
  handlers, P1662R0's `co_using`). Because the stopped coroutine is resumed, both can run in its own body. Until
  then a library adaptor covers one await at a time (in `mp_coro`, `stopped_as_optional`).

### The await-time environment: nothing new

The stop token needs no language rule and no new library interface. It uses the protocol of `std::execution`: an
awaiter reads it from the awaiting coroutine's promise in `await_suspend`, `get_stop_token(get_env(h.promise()))`.
An awaiter that does not read the environment, or takes a `std::coroutine_handle<>` and so cannot reach the promise,
is not cancelled.

In `mp_coro` (not proposed): an awaiter written for `std::execution::task` gets the stop token of a `mp_coro::task`,
and a `mp_coro::task` gets the stop token of any coroutine whose promise provides an environment. A token of another
type (a `std::stop_token`, or stdexec's own `inplace_stop_token`) is forwarded to an `inplace_stop_source` of the
awaiter.

### Against C++26

- **Gained:** a frame allocator that reaches the callee without `allocator_arg_t` at every call; a stopped completion
  for any coroutine type, not only for those with `unhandled_stopped()`; a stop that resumes the body, so that a
  handler and asynchronous cleanup become possible later.
- **Lost:** nothing that exists is removed. Three member names (`context`, `await_stopped`, `return_stopped`) get a
  meaning in the protocol. If `frame_context` holds a `std::pmr::memory_resource*`, as here, a frame allocation is a
  virtual call, where `allocator_arg_t` with a concrete allocator can be inlined; `allocator_arg_t` remains for that.
- **Different behavior:** none for code that declares none of the new members; see
  [What existing code has to change](#what-existing-code-has-to-change).

## What has to be implemented

### In the compiler

Scope: proposed; the prototype of the language rules.

What the Clang prototype does (about 390 lines in Sema plus 33 of diagnostics, 50 in CodeGen, the rest is AST
plumbing):

- **The builtin:** a new expression, rebuilt at every call site like `__builtin_source_location()`. Its uses are
  resolved when the enclosing function body ends, because only then is it known whether the function is a
  coroutine. It is diagnosed outside a coroutine, where the promise has no `context()`, and where `context()` does not
  convert to the parameter's type.
- **The stop check:** every `co_await` and `co_yield` expression whose awaiter may stop gets one more
  sub-expression, `await_stopped()`. The static "may stop" test looks for the member and evaluates a `static
  constexpr` one.
- **The stop path in CodeGen:** at the suspend point, a call of `return_stopped()`, then a branch through the
  cleanups to the final suspend point: the code `co_return` generates, without the handlers. It is emitted only for an
  await that may stop.
- **The diagnostics** for a missing or throwing `return_stopped()`, for an `await_stopped()` that is not convertible
  to `bool`, and for an awaiter of `initial_suspend()` or `final_suspend()` that may stop.
- **Tests:** Sema lit tests for both rules, a CodeGen test of the stop path, and a PCH round trip that also checks
  the generated code of both.

Not done in the prototype: `stopped { }` blocks. A default argument reached through another one works and is tested
for the library form, `current_coroutine_context(ctx = __builtin_current_coroutine_context())`; deeper nesting
through user functions is not tested. A destructor that throws on the stop path is caught by an enclosing `catch`
and the stop is lost; wording question 12 asks whether it should call `std::terminate` instead.

### In the library

Scope: `mp_coro` only. The diff of `mp_coro` against `main`, without the emulation:

- **`task.h`:** the promise derives from `frame_context_promise` and `detail::stop_promise` and gets a
  variadic constructor that requires a `frame_context` among the parameters; the task's awaiter declares
  `await_stopped()` and reads the awaiting coroutine's stop token from its environment; `make_task` takes a
  `frame_context` (a default argument with the language rule).
- **New `frame_context.h`:** `frame_context` (one `std::pmr::memory_resource*`) and the promise mix-in that finds it
  among the coroutine's parameters, allocates the frame from it, and records the resource in a pointer-sized footer
  behind the frame, so that `operator delete` needs no other state.
- **New `stop.h`:** the promise mix-in (stop token and `get_env()`, `return_stopped()`), the reading of an awaiting
  coroutine's stop token, the leaves and adaptors listed above, and `may_stop`.
- **New `env.h`:** `get_env`, `get_stop_token`, `never_stop_token`, `stop_callback_for_t` (C++26), until the standard
  library ships them; then they are the standard entities.
- **New `inplace_stop_token.h`:** `inplace_stop_source`, `inplace_stop_token`, `inplace_stop_callback` (C++26), until
  the standard library ships them.
- **`sync_await.h`, `when_all.h`, `spawn.h`, `bits/synchronized_task.h`:** the token, the stopped results and the
  group semantics described above; **new `when_any.h`**.
- **New `experimental/stdexec.h`:** senders in a task and a task as a sender (needs stdexec), described below.

## What existing code has to change

Scope: against C++26, and what a framework adopts from the proposal; `mp_coro`'s own share is marked.

### Nothing that compiles today changes meaning

- The compiler asks for the new members only where they are declared: `await_stopped()` on an awaiter,
  `return_stopped()` and `context()` on a promise. A program that declares none of them gets the same code as today.
  An awaiter that already has a member named `await_stopped` for another purpose would change meaning; the `await_`
  prefix belongs to the protocol, as `await_ready` does. Likewise a promise that already has a member named
  `return_stopped` for another purpose: the updated `as_awaitable` would take the new branch for it, and the
  sender's stop would call that member; `return_` is the prefix of the protocol's `return_value` and
  `return_void`. A promise with an unrelated `context()` is asked for it only
  where `std::current_coroutine_context()` is evaluated, which no existing code does, and a result that does not
  convert to the parameter's type is diagnosed.
- No ABI change: the frame layout, `std::coroutine_handle` and every existing signature stay. A function that adopts
  the context parameter changes its own signature, as adding any parameter does.
- The protocols of `std::execution` stay: `unhandled_stopped()`, `allocator_arg_t`, and `as_awaitable`, which gets
  a branch for promises with `return_stopped()` and keeps today's behavior for every other one (see
  [Integration with `std::execution`](#integration-with-stdexecution)). The await-time
  environment is the one of `std::execution` (`get_env`, `get_stop_token`, `get_allocator`); with a standard library
  that ships them, `mp-coro/env.h` only names the `std::` entities, so no call is ambiguous.
- A coroutine type that adopts nothing still works with one that does; see the next section.

### Meeting a coroutine type that adopts nothing

Here "an old coroutine" is one of a type whose promise has none of `context()`, `return_stopped()` and `get_env()`,
"a new coroutine" one of a type that adopts the rules, and "an old awaitable" one whose awaiter reads nothing from the
awaiting promise. Both old kinds keep working; what they do not take part in is said in each row. The second column is
what the proposal implies for any new coroutine type, the third what `mp_coro::task` adds.

| Case | Under the proposal | In `mp_coro` | Tested in |
| --- | --- | --- | --- |
| An old coroutine creates a new one | a call there cannot use the default argument `std::current_coroutine_context()` (the promise has no `context()`), so it passes the context explicitly | `f(x, frame_context{})` for `operator new`, or `frame_context{&r}` | `example/stdexec_interop.cpp` (`std_task_awaiting_task`) |
| An old coroutine awaits an awaiter that cannot stop | as today: a value or an exception | | |
| An old coroutine awaits an awaiter that may stop | ill-formed (no `return_stopped()`), not a stop lost at run time | it awaits `stopped_as_optional(t)`, which cannot stop, or, if its promise has `unhandled_stopped()`, the task's sender: `co_await as_sender(t)`. In the emulation a run-time error instead: `await_resume()` throws `operation_stopped` | `test/coroutine_context_test.cpp`, `example/stdexec_interop.cpp` |
| An old coroutine whose promise has `get_env()` awaits a new one | the new one may read the stop token by the protocol of `std::execution` | the task takes it: an `inplace_stop_token` as is, another token type (`std::stop_token`, stdexec's) through a forwarding `inplace_stop_source` | `a_task_reads_the_stop_token_of_another_coroutine_type` |
| An old coroutine without `get_env()` awaits a new one | nothing to read: the new one is never asked to stop. It may still stop by itself, so if its awaiter may stop the third row applies | | |
| A new coroutine awaits an old awaitable | as today: `await_suspend` may take `std::coroutine_handle<>`; a value or an exception comes back | | `example/stdexec_interop.cpp` (`task_awaiting_std_task`) |
| A new coroutine awaits an awaitable that reads the environment | it gets what the new coroutine's environment answers, by the protocol of `std::execution`; it need not know the coroutine type | the task answers its stop token and the allocator of its frame | `a_standard_awaiter_reads_the_stop_token_of_a_task` |
| A new coroutine awaits an old awaitable that a stop cannot reach | it is not cancelled | a requested stop takes effect at the task's next cancellation point | |
| A new coroutine creates a coroutine of an old type | the old type allocates its frame as before; the context reaches it only through the old type's own channel | for example `allocator_arg_t` with an allocator built from `context()`'s resource | |
| An old awaitable reports a cancellation in its own way (an `error_code`, an exception) | a value or an exception, as before; turning it into a stop is the awaitable's or the user's choice | | |

### What a coroutine framework adds

The rows are independent; a framework takes the ones it needs.

| To | Its promise adds | Its task's awaiter adds |
| --- | --- | --- |
| allocate its frames from the caller's context | a constructor or `operator new` that finds the `frame_context` among the parameters, and an `operator delete` that reads the footer: the mix-in `mp_coro::frame_context_promise`, reusable as is | |
| pass its context on to the coroutines it creates | `context()` | |
| give a stop token to what it awaits | `get_env()` answering `get_stop_token` (and `get_allocator`), as `std::execution::task`'s promise already does | |
| be cancelled by whoever awaits it | | an `await_suspend` that takes `std::coroutine_handle<P>` instead of `std::coroutine_handle<>`, reads `get_stop_token(get_env(h.promise()))` and hands the token to its own promise |
| complete as stopped | `return_stopped()`, which records the stop | `await_stopped()`, which reads it |

In `mp_coro` (not proposed), for `mp_coro::task` this is the whole change of `task.h` without the emulation: two base
classes, the constructor, an `await_suspend` that became a template with three lines that hand the token on, and a
one-line `await_stopped()` (`git diff main -- src/include/mp-coro/task.h`). The rest of the branch is new library (the
stop token types until the standard library ships them, the leaves and adaptors, the group semantics of `when_all` and
`when_any`), not adaptation. A user's coroutine changes by one parameter in its declaration, and its call sites do not
change.

### What the standard library would offer to frameworks

Scope: proposed.

The language rules need no library type: `std::current_coroutine_context()` yields `promise.context()` converted to
the parameter's type, whatever both are. Two frameworks pass a context to each other only if they agree on its type,
though, so the proposal needs a vocabulary type, and a few small tools that every framework would otherwise write:

- **`frame_context`, proposed.** One `std::pmr::memory_resource*` in this experiment; whether it should also carry
  other creation-time state is open. Without a common type each framework's context converts only to its own.
- **`frame_context_promise`, a candidate for a separate, library-only proposal.** It finds the parameter, allocates
  the frame with the resource in a footer, and gives `context()`; every framework would write it the same way. The
  precedent is `std::execution::with_awaitable_senders`, a public base class for authors of promise types. In
  `mp_coro` it is public for this reason; the footer is an implementation detail it would not specify. Its
  constructor would have *Mandates*, not *Constraints*: when no promise constructor takes the coroutine's
  parameters, [dcl.fct.def.coroutine] falls back to default-constructing the promise. A constraint would therefore
  report a missing default constructor, for an empty argument list, instead of the missing parameter, and a promise
  that happens to have a default constructor would compile without the context, which is the silent loss the rule
  exists to prevent.
- **The stop part of the promise (`detail::stop_promise`), not proposed.** It is a stop token, a flag and `get_env()`:
  the standard part is the protocol (`get_env`, `return_stopped()`, `await_stopped()`), and each framework stores the
  token of its own type. It stays in `detail`.
- **A context from an allocator, proposed.** A receiver's `get_allocator` gives an allocator; a coroutine created
  from it needs a `frame_context`. A `std::pmr::polymorphic_allocator` gives its resource and `std::allocator` means
  `operator new`; any other allocator needs a `memory_resource` that allocates through it, owned by whoever creates
  the coroutine. Without it in the standard every framework writes that adapter (`mp_coro`'s is
  `allocator_resource<Alloc>` with `frame_resource<Alloc>` in `experimental/stdexec.h`, still in `detail`).
- **Whether an awaitable may stop, proposed** (name open; `mp_coro::may_stop<A>`). True when the awaiter declares an
  `await_stopped()` that is not a `static constexpr` `false`: the property the compiler computes for the rule that a
  promise without `return_stopped()` cannot await it. Generic code needs the same answer, for example to return an
  `optional` only when an operation may stop. `std::execution::sends_stopped<Sndr, Env>` cannot give it: an awaitable
  is a sender through `connect-awaitable` ([exec.connect]), whose completion signatures always contain
  `set_stopped_t()`, since any awaiter may call `unhandled_stopped()` at run time. For an awaitable `sends_stopped` is
  therefore always `true`.
- **A cancellation point, proposed** (name open; in `mp_coro` the awaitable `stop_if_requested` and the sender
  `experimental::stop_point`). A sender that completes with `set_stopped()` if a stop has been requested through the
  receiver's environment, and with `set_value()` otherwise. As a sender it serves pipelines and coroutines alike:
  awaited in a coroutine with `return_stopped()` it unwinds it, in one with `unhandled_stopped()` it behaves as any
  stopped sender does today. C++26 has no such sender; with the proposal it can be written as `if ((co_await
  read_env(get_stop_token)).stop_requested()) co_await just_stopped();`, two statements at every place that wants
  one.

## Integration with `std::execution`

First what the proposal itself changes in `std::execution` and how the proposed interfaces meet it, then how that
differs from C++26, then what `mp_coro` adds on top.

### Proposed: the changes to `as_awaitable` and `connect`

- **`as_awaitable` chooses by the promise.** An addition to [exec.as.awaitable]: when the awaiting promise has
  `return_stopped()`, the sender-awaitable records `set_stopped()` in itself and resumes the coroutine; its
  `await_stopped()` returns `true`, and the coroutine unwinds as from any other stop. When the promise has no
  `return_stopped()`, `as_awaitable` is what it is today: `set_stopped()` calls the promise's `unhandled_stopped()`,
  and the coroutine is never resumed. A promise with both gets the new one. The choice is static, and a promise that
  does not declare `return_stopped()`, which is every promise today, gets exactly the C++26 behavior. That branch must
  not declare `await_stopped()`: with the language rule it would make every such promise need `return_stopped()`.
- **The wording is local.** In the current draft (December 2026) the change is confined to the exposition-only
  `sender-awaitable<Sndr, Promise>`: its receiver's `set_stopped` records the stop and resumes the continuation
  instead of calling `unhandled_stopped()`, and the class gets a stopped flag and `await_stopped()`, both only when
  `Promise` has `return_stopped()`. The cases of `as_awaitable` do not change. The exposition-only concept
  `awaitable-sender`, which requires `unhandled_stopped()`, is defined in [exec.coro.util] but no longer used there:
  P3941R4 (Scheduler Affinity) rewrote the cases of `as_awaitable` without it, so nothing else requires the old hook
  (reported as cplusplus/draft#9468).
- **A sender that cannot stop costs nothing.** In the new branch, when the sender's completion signatures in the
  awaiting promise's environment have no `set_stopped_t()`, the sender-awaitable's `await_stopped()` is a `static
  constexpr` `false`, and no check is generated.
- **`connect` of an awaitable that may stop.** An awaitable is a sender through `connect-awaitable` ([exec.connect]),
  a coroutine whose promise, `connect-awaitable-promise`, has `unhandled_stopped()` but no `return_stopped()`. With
  the language rule, connecting an awaitable whose awaiter may stop would therefore be ill-formed, and every
  coroutine of a type that adopts the rules would stop being a sender. The promise gets `return_stopped()`, and its
  `final_suspend()`, which calls `terminate()` today, completes the receiver with `set_stopped()` instead: only a
  stop reaches it, because every other path completes the receiver and suspends before, or terminates. The locals of
  `connect-awaitable` are destroyed before the receiver learns of the stop, as in any coroutine that stops. An
  awaiter that does not declare `await_stopped()` never reaches either, so nothing changes for it.
- **Why not `get_await_completion_adaptor`.** P3570R2 added this query ([exec.get.await.adapt]): `as_awaitable`
  asks the sender's own attributes, `get_env(sndr)`, for an adaptor and applies it before awaiting, so that a sender
  with several value completions can say how it becomes awaitable (for example as an `optional` or a `variant`).
  An adaptor can also turn a stop into a value (as `stopped_as_optional` does), but the coroutine then sees a value,
  and it is the sender that chooses, not the awaiting coroutine. Making the coroutine unwind as stopped needs the
  promise to know, which is what `return_stopped()` is.

### Proposed: how the proposed interfaces meet `std::execution`

- **A stop, from a sender through a coroutine to a sender.** A coroutine of a type that adopts the rules reads its
  stop token through `get_env`, and the senders it awaits read it from the coroutine's environment: the existing
  protocol, nothing new. When such a sender completes with `set_stopped()`, the updated `as_awaitable` reports it
  through `await_stopped()`; the coroutine calls `return_stopped()`, unwinds and completes as stopped. If its type is
  itself a sender, as `std::execution::task` is, that completion is `set_stopped()` to its receiver. A stop thus
  crosses any mix of senders and coroutines, and every coroutine on the way whose type adopts the rules is resumed
  and leaves its scopes.
- **The two stop hooks coexist.** `unhandled_stopped()` serves every promise without `return_stopped()`, as in C++26.
  A promise with both receives the stops of the senders it awaits through `return_stopped()`; awaiters outside the
  standard library that call `unhandled_stopped()` still reach it.
- **The frame's memory and the receiver's allocator.** `frame_context` is bound when the coroutine is created; a
  receiver exists only from `connect` on. A coroutine created before `connect` therefore cannot take its frame's
  memory from the receiver, whichever channel it uses: the same holds for `std::execution::task` and
  `allocator_arg_t` today. Because the context is an ordinary parameter, a library can also create the coroutine in
  `connect` and pass a context made from `get_allocator(get_env(rcvr))`. Whether a library offers that, and what a
  coroutine's environment answers to `get_allocator` afterwards, are the library's choices; the proposal fixes
  neither.
- **A context from an allocator.** `frame_context` carries a `std::pmr::memory_resource*`. A
  `std::pmr::polymorphic_allocator` gives its resource and `std::allocator` means `operator new`; any other allocator
  needs a resource that allocates through it. That adapter is library code; whether the standard should provide it is
  open.

### Against C++26 in `std::execution`

- **No existing code changes behavior.** Every promise today lacks `return_stopped()` and gets the C++26
  `as_awaitable`; no awaiter today declares `await_stopped()`.
- **A coroutine type that adopts `return_stopped()` changes its own behavior on a stop**: it is resumed and unwinds
  where it was never resumed before. For `std::execution::task` that is the one behavioral change of the adoption; see
  [What `std::execution` gains, loses and changes](#what-stdexecution-gains-loses-and-changes).
- **The draft carries a dead definition** (`awaitable-sender`), independent of this proposal: cplusplus/draft#9468.

### In `mp_coro` only: senders and tasks

Nothing in this subsection is proposed; it is how this library uses the interfaces above with stdexec.

- **The new branch of `as_awaitable`, emulated.** `mp_coro` cannot change stdexec's `as_awaitable`, so
  `experimental::sender_awaiter`, reached through the promise's `await_transform`, implements both proposed points:
  it resumes on `set_stopped()` and reports it through `await_stopped()`, and it has a `static constexpr`
  `await_stopped()` for a sender that cannot stop.
- **What the task's environment answers.** `get_stop_token` answers with the task's token, `get_allocator` with the
  allocator the task's frame came from (a `std::pmr::polymorphic_allocator` over the `frame_context`'s resource), so
  the senders a task awaits, and the tasks they create, allocate from the same memory. `std::execution::task`
  answers `get_allocator` with the receiver's allocator instead. The two agree when the task is created in
  `connect`; a task created first with an arena and connected to a pipeline with another allocator gives its
  senders the pipeline's allocator in `std::execution` and the arena in `mp_coro`. The first lets whoever starts the
  work decide the memory, the second keeps a chain in the memory of its frames.
- **A task as a sender** (`as_sender(t)`). Its operation owns an `inplace_stop_source` and forwards the receiver's
  stop request to it. Every completion (value, `std::exception_ptr`, stopped) reaches the operation through the task's
  `final_suspend`, which transfers to a small completion frame: one extra coroutine frame per operation.
- **A task created in `connect`** (`as_sender([x](frame_context c) { return f(x, c); })`), from the receiver's
  `get_allocator`: a `std::pmr::polymorphic_allocator` gives its resource, `std::allocator` (or no allocator)
  `operator new`, and any other allocator a `memory_resource` that allocates through it, owned by the operation. The
  completion frame comes from the same memory. Ian Petersen's draft D4471R0, as we read it, also allocates at
  `connect`, but only for functions returning `std::execution::function`, which are not promise-based coroutines.
- **The cancellation point as a sender** (`experimental::stop_point`). In `start()` it reads `get_stop_token` from
  the receiver's environment and completes with `set_stopped()` if a stop was requested, `set_value()` otherwise. In
  a pipeline it stops what follows; awaited in an `mp_coro::task` it unwinds the task; awaited in a
  `std::execution::task` it calls `unhandled_stopped()`, as any stopped sender does there
  (`stop_point_stops_only_after_a_request`).
- **stdexec's own queries.** stdexec 0.11 has its own `get_stop_token` and `get_allocator` tags; the task's
  environment answers them too, and the task reads the stop token of a coroutine whose environment answers only
  stdexec's (`exec::task`'s), so that each library's coroutines and awaiters work with the other's. With a standard
  library that ships `std::execution`, these are the same tags.

`example/stdexec_interop.cpp` (stdexec 0.11.0 from ConanCenter: `-o "&:with_stdexec=True"`, with a Conan profile
for the prototype, see [Building with the prototype](#building-with-the-prototype)) shows a stop traveling through
both kinds of task side by side, senders awaited in a task, the two task types awaiting each other,
`stdexec::when_all` stopping, from another thread, a task suspended on this one when its sibling fails, and a
pipeline whose allocator and stop token a task takes and passes on: every frame comes from the pipeline's arena, and
the pipeline's stop reaches a sender, written only against `std::execution`, awaited inside the task.
`test/stdexec_interop_test.cpp` checks the same: the frames counted in the pipeline's resource, an allocator that is
not polymorphic, the stop from another thread, and a coroutine type with no stop hook awaiting a sender that cannot
stop.

**Open question (`mp_coro`): native algorithms or `std::execution`.** `mp_coro::when_all` and `mp_coro::when_any`
are native algorithms: the operations are coroutines, and the group needs no sender adaptor. The alternative is to
drop them and use `std::execution`'s (`stdexec::when_all(as_sender(a), as_sender(b))`), at the price of one adaptor
frame per operation and the receiver machinery. `test/stdexec_interop_test.cpp` checks that both give the same
results in the same scenarios (values, a failure, a stop from inside, a stop from another thread, and the two kinds
mixed), and `bench/group_bench.cpp` measures the price.

## What `std::execution` gains, loses and changes

Scope: against C++26. `std::execution::task` cannot drop what C++26 ships, so this is what it, or a coroutine type
designed for `std::execution` after it, gains, loses and changes by adopting the proposal.

### Nothing in C++26 has to change first

Every step `std::execution::task` would take is an addition, possible in a later standard (or as a defect report),
and code written against C++26 keeps compiling.

Three additions to its promise, no change to anything else of it:

- `context()`, so that the coroutines it creates get its context.
- `operator new` recognizes a `frame_context` parameter as it recognizes `allocator_arg_t` today. That changes
  only functions that declare the parameter, and none does yet. A coroutine that declares both needs a rule (one
  wins, or ill-formed).
- `return_stopped()`. Nothing else: `std::execution::task` has no awaiter of its own. Its
  `await_transform` passes every awaited sender, another task included, through `as_awaitable`, so the updated
  `as_awaitable` gives every await in it the new branch. `unhandled_stopped()` stays, for awaiters outside the
  standard library that call it.
Its environment does not change: `get_allocator` keeps answering with the receiver's allocator, as in C++26. What
`mp_coro::task` answers is that library's choice, and the proposal does not ask `std::execution::task` to follow it.
A task created with a context and connected to a pipeline with another allocator then has its frames in the
context's memory and gives its senders the pipeline's allocator. That does not depend on `allocator_type` either:
the frame comes from the context's `memory_resource`, whatever `Env` says.

### What changes in behavior

The code of its users keeps compiling, but a stop looks different. Today a stopped `std::execution::task` is never
resumed: `unhandled_stopped()` completes its receiver, and the locals are destroyed later, when the owner of the frame
destroys it. After the adoption the coroutine is resumed and unwinds itself: the locals' destructors run at once, on
the thread that completed the sender with `set_stopped()`, before the task's own receiver is completed. For most code
that is an improvement (a lock or a connection is released before the parent continues), but a destructor that
assumed it runs on the owner's thread, or after the parent has continued, would see the difference. The paper has to
name it as the one behavioral change of the adoption.

### Gained

**Shorter, for the user.**

- No `std::allocator_arg_t, Alloc` pair in every signature and at every call: one parameter in the declaration and
  nothing at the call site. In a task type designed with the rule, a chain that drops the context does not compile;
  today an omitted `allocator_arg_t` silently gives the default allocator. `std::execution::task` cannot give that
  guarantee, since its coroutines without the parameter must keep compiling.
- Neither the frame allocator nor the stop token in the type. The `Env` template parameter stays, because it also
  carries the scheduler and the error types; P4089R1 argues that `Env` in the type fragments task types. The rest of a
  single-parameter task, a type-erased scheduler for affinity and `exception_ptr` as the error channel, is what the
  default environment of `std::execution::task` already provides.

**Shorter, for the implementation.** A stop travels up a chain of coroutines because the compiler checks
`await_stopped()` in each parent. Today each promise does that in `unhandled_stopped()`, which completes its own
receiver as stopped. A new coroutine type needs only `return_stopped()`, which records a flag, and an awaiter that
reads it; it needs no `unhandled_stopped()` that forwards the stop to the awaiting coroutine, as the one
`with_awaitable_senders` gives a promise does.

**Better.**

- A stopped coroutine is resumed and leaves its scopes from the suspend point, as `co_return` does. With
  `unhandled_stopped()` its body never runs again: the frame is destroyed later by its owner. So only with the rule
  can a `stopped { }` handler, or asynchronous cleanup (P1662R0), run in the body.
- A coroutine type that cannot complete as stopped, awaiting something that may stop, is a compile error, for every
  awaiter that uses the new protocol.
- The frame allocator is an ordinary parameter, so a coroutine can be created in `connect` with the receiver's
  allocator (`mp_coro`'s `as_sender(factory)` does it; `test/stdexec_interop_test.cpp` counts the frames).

### Lost

- **Two protocols for one event.** A stop reaches a promise through `unhandled_stopped()` or through
  `return_stopped()`; authors of promise types and of awaiters have to know both for as long as C++26 code exists.
- **`unhandled_stopped()` no longer sees every stop.** A promise that adopts `return_stopped()` and also kept
  `unhandled_stopped()` for its own purposes (counting or logging stops) no longer gets the stops of the senders it
  awaits there.
- **Static allocators, if `frame_context` is a `memory_resource*`.** A frame allocation through the context is a
  virtual call; `allocator_arg_t` with a concrete allocator type can be inlined. `allocator_arg_t` remains, so this is
  lost only by the code that moves to the context.
- **A resumption per level.** A stop through a chain resumes each coroutine once to unwind it, where
  `unhandled_stopped()` passes the stop on without resuming; what that costs is measured below.

### Faster: to be measured

Neither design throws on a stop, so the gain over `std::execution::task` is not the exception that the emulation
pays. What is to be measured, and where:

| Question | Benchmark |
| --- | --- |
| A stop through a chain: each level resumed and unwound (the rule) or destroyed from outside (`unhandled_stopped()`) | `cancel_bench`: the columns `mp_coro::task (language)` and `std::execution::task (stdexec)` |
| The price of cancellation support when no stop happens | `cancel_bench`, the times in parentheses (completed with a value); `context_bench` C |
| The allocator channel: `allocator_arg_t`, a thread-local, the caller context | `context_bench` A, and E for the frame sizes |
| A group: the native `when_all`/`when_any` or `std::execution`'s over `as_sender` | `group_bench` |

The `allocator_arg_t` column of `context_bench` uses a task of this experiment, not `std::execution::task`. The results
go to [Measurements](#measurements); until then nothing here claims a speedup.

## The library's tools against `std::execution`

Scope: mixed, said for each tool. Which of `mp_coro`'s tools are proposed, which the standard already has, and what a
user gets by taking the standard one instead: the same behavior or not, and what the adaptation costs.

**Proposed**, see
[What the standard library would offer to frameworks](#what-the-standard-library-would-offer-to-frameworks):
`frame_context`; `frame_context_promise` (a separate, library-only proposal); a context from an allocator
(`detail::frame_resource<Alloc>`); whether an awaitable may stop (`may_stop<A>`); a cancellation point
(`stop_if_requested`, and `experimental::stop_point` as a sender).

**Already in the standard: not proposed.** Each standard counterpart works on senders, so an `mp_coro::task` is
adapted with `as_sender` first.

| `mp_coro` | The standard counterpart | Behavior | Tested in |
| --- | --- | --- | --- |
| `when_all(a...)` | `when_all(as_sender(a)...)` | the same: values, the first error, stopped, a stop from inside and from another thread | `when_all_*` |
| `co_await get_stop_token` | `co_await read_env(get_stop_token)` | the same token | `read_env_gives_the_same_stop_token` |
| `stopped_as_optional(a)` | `stopped_as_optional(as_sender(a))` | the same for a value; for `void` the standard one is ill-formed ([exec.stopped.opt] requires a value type), `mp_coro`'s gives `optional<monostate>` | `std_stopped_as_optional_gives_the_same_result` |
| `sync_await(a, token)` | `this_thread::sync_wait(write_env(as_sender(a), prop{get_stop_token, token}))` | the same completions: a value, a rethrown exception, stopped as an empty `optional`. The standard result is always `optional<tuple<T>>`; `mp_coro`'s is `T`, or `optional<T>` only when the operation may stop | `sync_wait_gives_the_same_result` |
| `spawn(a)` | `spawn(as_sender(a) \| upon_error(terminating), scope.get_token())` | different: the standard one needs an async scope that someone joins, gives the operation the scope's stop token (`counting_scope`), and rejects at compile time a sender that may complete with an error; `mp_coro`'s has no scope and no stop token, and terminates on an exception at run time. With `upon_error` calling `std::terminate`, the completions behave the same | `std_spawn_with_a_scope_behaves_the_same` |
| `as_sender(factory)` | `read_env(get_allocator) \| let_value([](auto a) { return as_sender(f(context_from(a))); })` | the same: the task is created when the pipeline runs, its frames from the pipeline's memory | `let_value_creates_the_task_from_the_pipeline_allocator` |
| `when_any(a...)` | none in C++26 (stdexec has `exec::when_any`) | the same semantics as stdexec's | `when_any_*` |
| `inplace_stop_token` | `std::inplace_stop_token` | the same; `mp_coro` uses the standard one when the library ships it | `inplace_stop_token_test` |

All the tests are in `test/stdexec_interop_test.cpp`, except the last.

**What the standard path costs.** A standard adaptor takes a sender. A task becomes one through `as_sender` (or, with
the proposed change to `connect`, through `connect-awaitable`); either puts one more coroutine frame and a receiver
between the task and the adaptor, and `as_awaitable` resumes the awaiting coroutine from inside `start()` rather than
by symmetric transfer. A first run on an unquiet machine (WSL, one round) put it at about 18 ns per operation:
`group_bench`, 16 operations, 330 ns native against 616 ns through `stdexec::when_all`. For operations that do I/O
that is noise; for fine-grained work it is up to twice the time. `bench/interface_bench.cpp` measures each row of
the table; the numbers go to [Measurements](#measurements). Its first run, on the same machine, with the prototype:
the standard path takes 2 to 3.5 times as long for the fine-grained rows (`stopped_as_optional` of a value 10 ns
against 34 ns, the sync root 24 ns against 69 ns, `spawn` 16 ns against 46 ns), and within 10% for a task created
in `connect` (71 ns against 76 ns), where the allocation dominates. Reading the stop token costs about 3 ns through
`read_env`; the native read folds away entirely.

**`mp_coro` only, not proposed:** `until_stopped` (a stand-in for pending I/O in tests and examples), the
answers to stdexec's own query tags, the resource footer behind the frame, and the native groups themselves (see the
open question in [Integration with `std::execution`](#integration-with-stdexecution)).

## Compared with Capy and Corosio (Vinnie Falco's design)

Scope: the proposal as `mp_coro::task` uses it, against Capy. Rows about the language rules hold for any task type
that adopts them; rows that name `mp_coro` entities (`sync_await`, `stop_if_requested`, `stopped_as_optional`, the
`inplace_stop_token` in the promise) describe `mp_coro`'s choices.

Capy sources read at `cppalliance/capy` `b2c6d83` (2026-12-09).

### What the user sees

| | Capy | This design (`mp_coro::task`) |
| --- | --- | --- |
| Declaration | `task<T> f(socket&)` | `task<T> f(socket&, frame_context = std::current_coroutine_context())` |
| Call site | `co_await f(s)` | `co_await f(s)` |
| Launch | `run_async(ex, token)(f(s))`: the wrapper sets the thread-local slot in its constructor, before `f(s)` is evaluated | `sync_await(f(s, frame_context{&arena}), token)`: the context is an argument |
| Forgetting the allocator | compiles; the frame silently comes from the default resource (P4506R0 §5) | does not compile: neither a task coroutine without the parameter nor a plain function that drops the context |
| Creating a task outside the launcher (`auto t = f(s);` first) | compiles; wrong allocator, silently | the argument is still required |
| Seeing a stop | the awaited I/O completes with `error::canceled`; the body checks `ec` and returns, at every level | `co_await stop_if_requested` or a stoppable leaf; the chain unwinds by itself |
| Handling a stop | `if (ec == cond::canceled) ...` | `co_await stopped_as_optional(...)` (later a `stopped { }` block) |
| Awaiting a foreign awaitable | must satisfy `ContextAwaitable` (two-argument `await_suspend`), else a compile error | any awaitable; it gets the stop token if it reads it as `std::execution` does (`get_stop_token(get_env(h.promise()))`), else it is not cancelled |

### What happens underneath

| | Capy | This design (`mp_coro::task`) |
| --- | --- | --- |
| Frame allocator channel | one `thread_local memory_resource*`, written by every launcher, by `initial_suspend`'s `await_resume` of every task, and on every resumption by the `ContextAwaitable` machinery; any other `resume()` must go through `safe_resume` | one parameter per call; the promise stores it (one pointer); no thread-local |
| Freeing a frame | resource pointer in a footer behind the frame | the same footer |
| Await-time environment | `await_context const*` passed to `await_suspend(h, env)`, stored in the child's promise | an `inplace_stop_token` (one pointer) handed to the awaitable by the awaiting promise |
| Stopped | not a completion: a stop is a value (`error_code`); each level resumes and returns. The `early-quitter` example (Steve Gerbino) builds an exception-free stop as a separate coroutine type that hands its operations an extra "gate" coroutine frame, walks up to the topmost quitter without resuming the stopped bodies, and turns the stop back into a `canceled` value at the first non-quitter | a third completion: each level is resumed, sees the stop through `await_stopped()`, unwinds and completes as stopped, up to the first handler; no extra frame |
| Why Capy needs the gate | `await_suspend` gets `std::coroutine_handle<>`, which cannot reach a promise hook | no promise hook is reached through a handle: the leaf calls `resume()` and its awaiter carries the stop; what a library cannot do is resume the body and leave it without an exception, and the language rule does that |

Capy's own `early-quitter` example shows that exception-free stopping is wanted, and what a library pays for it: an
extra frame per level and a conversion back to a value. It never resumes a stopped body, so it is the frame hook
below (variant A) built in a library; resuming the body and leaving it without an exception is what only the
language rule can do.

## Measurements

Scope: `mp_coro` and the prototype, measured; the numbers back the performance statements against C++26.

TODO(results): filled in from the run on a quiet machine.

## Without compiler support: the emulation

Scope: `mp_coro` only. It is how the library runs today, not part of the proposal.

The library builds on any C++20 compiler. Two macros, from `mp-coro/bits/language_support.h`, select the language rules
or the emulation: `MP_CORO_LANG_COROUTINE_CONTEXT` and `MP_CORO_LANG_AWAIT_STOPPED`. Both default to whether the
compiler has `__builtin_current_coroutine_context`; `-D...=0` forces the emulation, and forcing `1` without the compiler
support is an error. Every piece of the emulation is under `#if !MP_CORO_LANG_...` (or in the `#else` of `#if
MP_CORO_LANG_...`) and marked `WORKAROUND(no compiler support)`, so removing it is a search.

The examples that use the rules show only the target form and are built only with the prototype (`concepts`,
`generator` and `when_all` build everywhere). The test (`test/coroutine_context_test.cpp`) is built in both modes, and
with the prototype also as `coroutine_context_test_emulated`, so both paths are checked on the same compiler, except
the last row of the table below, which the prototype rejects at compile time; the benchmarks except `halo_check`
likewise have `_emulated` twins.

| Language rule | Emulation | What is lost |
| --- | --- | --- |
| `std::current_coroutine_context()` in a default argument | `f(x, co_await mp_coro::current_context)` at every call | clean call sites; a plain function that drops the context compiles (a task coroutine without the parameter still does not) |
| the check of `await_stopped()` after every resumption | the promise's `await_transform` wraps every awaiter that may stop; the wrapper's `await_resume()` checks | only awaits that go through the library's promises are checked |
| `return_stopped()`, then leaving the body | the wrapper calls `return_stopped()` and throws `stop_unwind`; the promise's `unhandled_exception()` recognizes it by its type | an exception per level; a `catch (...)` in the body is entered (the coroutine still completes as stopped, unless the body then throws: then that exception is reported) |
| ill-formed without `return_stopped()` | a task's `await_resume()` throws `operation_stopped` in a coroutine type that does not ask `await_stopped()` | the compile error |

TODO(results): the cost of the emulation, from the `_emulated` benchmarks.

## Alternatives set aside

Scope: designs for the standard that were considered and are not proposed, with the reasons. The last subsection
also says what a task type may do on its own.

### An implicit context parameter

With [the creation-time rule](#creation-time-stdcurrent_coroutine_context), every coroutine of the task type
declares `frame_context = std::current_coroutine_context()`. The examples on this branch show the cost: it is the one
line that changes in every coroutine. Making the parameter implicit is tempting, but it is not proposed:

- The promise type opts in, for example with a member `using context_type = frame_context;`. Every function that
  returns that task type gets a hidden parameter of that type, a plain function included: a declaration does not say
  whether the function is a coroutine, so the parameter can follow only the return type. The promise constructor and
  `operator new` see it as they see the explicit one today.
- Every call to such a function from a function that has the hidden parameter passes the caller's context:
  `promise.context()` from a coroutine, its own hidden parameter from a plain function. Nobody names it:
  `task<int> middle_twice(int x) { return middle(2 * x); }` passes the context on. A call through a function pointer,
  `std::invoke` or `std::function<task<int>(int)>` passes it too, which a default argument cannot do.

We do not know how to make it work well, because there are cases where it cannot work:

- **A function that returns something holding tasks has no hidden parameter.** `std::optional<task<int>>`,
  `std::vector<task<int>>`, a struct with a task member, a view: "holds a task" cannot be defined, so the rule follows
  only the exact return type. Such a function is a root for the tasks it creates.
- **Generic code breaks the chain where the user cannot reach it.** A group over a range of tasks:

  ```cpp
  co_await when_all(ids | std::views::transform([](int i) { return middle(i); }) | std::ranges::to<std::vector>());
  ```

  The lambda returns a task, so it has the hidden parameter. The `operator*` of `transform_view`'s iterator returns a
  task too and passes its own. `ranges::to` returns a vector and has none to give. The error is reported inside the
  standard library, and capturing the context in the lambda does not help: the lambda still expects it from its caller.

And every way to force the remaining cases to work is unintuitive:

- the user passes an argument to a parameter the declaration does not show: `middle(i, ctx)` for
  `task<int> middle(int)`;
- or a parameter of the context type silently becomes the context of every call in the body.

Either way, whoever reads the code sees neither where the context comes from nor where the chain breaks. The explicit
rule shows that boundary where it is: a call in a lambda that is not a coroutine cannot use the default argument, so
the user writes `[ctx = std::current_coroutine_context()](int i) { return middle(i, ctx); }` at
exactly the place where the context stops flowing by itself.

It would also change the ABI. A task type that opts in when it is introduced changes no existing binary. A task type
that already shipped cannot opt in later: the parameter changes the calling convention of every function that
returns it. For `std::execution::task`, this means deciding before it ships in an implementation, or never. Further
open questions: how a root names the context, whether the hidden parameter is part of the function type, and
mangling.

### Injecting the context parameter by reflection

Writing `frame_context ctx = std::current_coroutine_context()` in every coroutine is the cost
[an implicit parameter](#an-implicit-context-parameter) would remove. Reflection looks like
a way to remove it without another language change, so this section assumes more than any reflection paper offers.
C++26 reflection (P2996, P3096) reads declarations and cannot change them; token injection (P3294) adds new
declarations and does not edit existing ones. Assume instead a metafunction that adds the whole parameter, default
argument included, to a coroutine declaration before its first use, so that the user writes only:

```cpp
[[=mp_coro::with_context]] mp_coro::task<int> leaf(int x);   // becomes leaf(int x, frame_context = ...)
```

Even with that capability, it gives less than the implicit parameter, and it does not replace either language rule:

- **It still needs `std::current_coroutine_context()`.** The injected default argument must name the caller's
  context at the call site, and only the language rule does that. Reflection changes how the declaration is spelled,
  not what it means.
- **It keeps the limits of a default argument.** Default arguments do not survive a function pointer, `std::function`
  or `std::invoke`, so there the user has to pass a parameter they never wrote. An error message and IDE signature
  help also show `leaf(int, frame_context)` where the source shows `leaf(int)`. The implicit parameter is keyed on
  the return type, so it reaches those calls too.
- **Something must trigger the injection on every declaration.** Reflection acts on declarations, but whether a
  coroutine takes a context is a property of its task type. It must therefore be asked for per declaration, as with
  the annotation above. That is shorter than the parameter but still one token per coroutine, and a forgotten one
  fails the promise's `static_assert` as a forgotten parameter does today. A hook on the task type, which would remove
  the annotation as well, is discussed below.
- **Every redeclaration must agree.** A declaration in a header and a definition in a source file must both get the
  parameter, and the default argument may appear only once in a scope. A definition left without the annotation
  declares a different overload, and the mistake shows up only as an undefined symbol at link time.

A coroutine body needs no name for the injected parameter: `std::current_coroutine_context()` written directly in a
coroutine body is that coroutine's context. The ABI is that of the explicit form: an ordinary parameter, added to each
function that adopts it. Reflection therefore saves typing only; making the parameter disappear is the language's job.

A hook on the task type would remove the per-declaration annotation too: an annotation on the class names a
metafunction that the compiler calls for every function declared with that class as its return type. That is no
longer reflection but a new language rule, and spelled out it runs into the following:

- **A declaration does not say whether the function is a coroutine.** Only the body does. The hook would also change
  a plain function that returns a task, such as `middle_twice` in `example/coroutine_context.cpp`, and that function
  must pass the context on: its calls cannot use the default argument outside a coroutine, and the parameter
  has no name the user could write. The hook would have to inject a name as well, an identifier in the user's scope
  that the user never declared.
- **It reaches generic code, the standard library's included.** Every function that returns `task<int>` includes the
  instantiations of templates: `std::function<task<int>(int)>::operator()`, or `T f()` with a task for `T`. A
  template's signature would then depend on its argument, and code whose author knows nothing of the task type gets a
  parameter.
- **The annotation may not be visible at a declaration.** A function may be declared to return `task<int>` where only
  a forward declaration of `task` is visible. Two translation units could then see two signatures of one function,
  with no diagnostic. A new rule would be needed: a class with such a hook is complete at every declaration of a
  function that returns it.
- **Overrides stop matching.** A virtual function declared where the hook was not visible and its override declared
  where it was have different parameter lists.

Restricted enough to work, the hook becomes
[the implicit parameter](#an-implicit-context-parameter), with the same cases where it
cannot work and the same open questions. Its rule would be written by each library instead of by the standard, so a
library could change the signatures of functions it did not write.

### The frame hook (variant A)

`unhandled_stopped()` becomes a core promise hook, reached through a new `std::coroutine_handle<>::set_stopped()`;
the stopped coroutine is never resumed, its owner destroys the frame, and
the hook returns the coroutine to run next. This is today's `std::execution` model made a language feature. It was
set aside even before counting the ABI break that a new entry in the frame would be:

- the stopped coroutine cannot handle its own stop (no `stopped { }` block, no `co_await` in a handler); only a
  separate frame or adaptor above it can;
- "stopped" as the outcome of one await, passed on as the body's own completion, is what draft D4471R0 gives an
  asynchronous function, and the awaiter signal has the same meaning;
- the destructors run when the owner destroys the frame, not at the moment of the stop.

The choice rests on these differences in what the user can do, not on speed. Its emulation is kept in
`bench/rejected_variant_a/` only as a column of the benchmarks; it measures library code standing in for a compiler.
To compare the speed of the two designs, variant A is also implemented in Clang from the same base (branch
`feature/coroutine-context-frame-hook` of `mpusz/llvm-project` and of `mpusz/mp-coro`), so both can be measured
against the same unmodified compiler.

### A cancellation point at every `co_await`

A coroutine could stop by itself at every resumption at which a stop has been requested, without
`co_await stop_if_requested` written in its body. Python (asyncio, Trio) and Kotlin (`kotlinx.coroutines`) work this
way, and it is easy to use. Two cases have to be told apart, because the first already works without it:

- **A stop requested while the coroutine waits for an operation that can be cancelled.** The leaf completes as
  stopped and every level above it unwinds with no code written by the user (see "Nothing to write at the
  intermediate levels" above). `stop_if_requested` is only needed in stretches that compute between two awaits, or
  before new work starts.
- **A stop requested while an operation that cannot be cancelled runs.** The operation completes normally. Only
  here would an implicit cancellation point change anything: the coroutine would unwind at the resumption instead of
  going on.

That gain does not pay for what it costs:

- **The result of a completed operation is lost.** After `co_await db.write(x); journal.record(x);`, a stop at the
  resumption leaves the write done and its record missing. A coroutine can no longer keep an invariant across two
  awaits.
- **The languages that do it need a way out.** Python has `asyncio.shield` and Kotlin `withContext(NonCancellable)`,
  above all for cleanup code that has to await. The user then marks where a stop must not happen, instead of where it
  may.
- **A mistake becomes a correctness bug.** A forgotten explicit cancellation point makes a stop take effect later. A
  forgotten opt-out of an implicit one corrupts state.

The language rules leave the choice to the task type: they say what happens when an awaiter reports a stop, not
which awaiters report one. A task type that wants a cancellation point at every `co_await` wraps every awaiter in
its `await_transform` with one that also reports a stop when `stop_requested()` is true after the resumption. This
takes a few lines of library code, so the paper describes it as a design choice of the task type, with the arguments
above. `mp_coro::task` keeps cancellation points explicit.

[Forbidding a stop at `initial_suspend`](#await-time-await_stopped-and-return_stopped) takes nothing away from such a
task type. A task that should not start once a stop has been requested is handled by the awaiter in the parent: it
checks the token before it resumes the child and, if a stop has been requested, does not resume it and reports the
stop itself. The child's frame is then destroyed before its body runs.

## The stop token

Scope: `mp_coro` only. The proposal works with any stop token the awaiting coroutine's environment answers; this is
the one `mp_coro::task` stores.

The stop token is `inplace_stop_token` ([stoptoken.inplace], C++26): a token is one pointer to the nearest
`inplace_stop_source` (the root's, or that of a group in between), and a stop callback is an intrusive list node inside
the object that registers it (a leaf, a group or a sender operation), so neither a request nor a registration allocates
and copying a token touches no reference count. `std::stop_token` would allocate the shared state in `std::stop_source`
and pay an atomic increment and decrement for every copy. libstdc++ 15 and 16 and libc++ 23 do not ship
`std::inplace_stop_token` yet, so `mp-coro/inplace_stop_token.h` implements it (the standard types are used when
`__cpp_lib_senders` is defined). `test/inplace_stop_token_test.cpp` checks it; it was also run under ThreadSanitizer.

A stop callback may complete an operation on the thread that requested the stop, inside `request_stop()`. Whoever
owns the stop source must not let that completion destroy it while `request_stop()` still runs: `when_all` counts its
forwarding of the parent's stop request as one more pending operation, and `as_sender` delivers its completion only
after `request_stop()` returned. AddressSanitizer found the first case in this branch.

## Bugs found on the way

Scope: `mp_coro` only.

ASan found two pre-existing lifetime bugs in `mp_coro`, fixed on `main` before this branch:

- `sync_await` returned a reference into the frame it had just destroyed (`1827694`);
- `make_task` and `when_all` kept a reference to a temporary awaitable in the coroutine frame (`b4c7d6f`).

## Building with the prototype

Scope: `mp_coro` and the Clang prototype.

Build Clang from the `feature/coroutine-context` branch of `mpusz/llvm-project` (with `compiler-rt` for the
sanitizers), then point a Conan profile at it:

```ini
[settings]
arch=x86_64
build_type=Release
compiler=clang
compiler.cppstd=23
compiler.libcxx=libstdc++11
compiler.version=24
os=Linux

[conf]
tools.build:compiler_executables={"c": "<llvm-build>/bin/clang", "cpp": "<llvm-build>/bin/clang++"}
tools.cmake.cmake_layout:build_folder_vars=["const.coro-context", "settings.compiler.cppstd"]
```

The last line keeps the build folder and the preset names apart from those of a released Clang 24. Then:

```bash
conan install . -pr <profile> -o "&:with_stdexec=True" -b missing
cmake --preset conan-coro-context-23
cmake --build --preset conan-coro-context-23-release
ctest --preset conan-coro-context-23-release
```

The configure step must report `MP_CORO_COROUTINE_LANGUAGE_RULES - Success`; otherwise the examples that use the
rules are not built. For AddressSanitizer and UndefinedBehaviorSanitizer, a second profile includes this one and adds
`-fsanitize=address,undefined` to `tools.build:cxxflags`, `exelinkflags` and `sharedlinkflags`. `conan create` builds
only the library unless it gets `-c user.mp-coro.build:all=True`.

## Files

Scope: `mp_coro` only.

- `src/include/mp-coro/task.h`, `frame_context.h`, `stop.h`, `inplace_stop_token.h`: the task, the caller context,
  the stopped completion, the stop token.
- `src/include/mp-coro/sync_await.h`, `when_all.h`, `when_any.h`, `spawn.h`: the algorithms.
- `src/include/mp-coro/bits/language_support.h`: the macros that select the language rules or the emulation.
- `src/include/mp-coro/experimental/stdexec.h`: senders in a task, a task as a sender (needs stdexec).
- `example/coroutine_context.cpp`: a checked walk-through of the target form (needs the prototype).
- `example/stdexec_interop.cpp`: `mp_coro::task` and `std::execution` (needs the prototype and stdexec).
- `test/coroutine_context_test.cpp`: both rules, in both modes; `test/inplace_stop_token_test.cpp`: the stop token;
  `test/stdexec_interop_test.cpp`: the groups against std::execution's (needs stdexec).
- `bench/context_bench.cpp`, `bench/cancel_bench.cpp`, `bench/group_bench.cpp`, `bench/halo_check.cpp`: the
  measurements;
  `bench/rejected_variant_a/`: variant A, for comparison only.
