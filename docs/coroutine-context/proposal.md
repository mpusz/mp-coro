# The proposal: the language features and the library support

Part of [Coroutine context and the stopped completion](README.md).

The two features are implemented in a Clang prototype (see [The prototype
compiler](building.md#the-prototype-compiler)). What they bring to `std::execution` is in
[`std::execution`](execution.md), and what a coroutine library does to adopt them in [Adopting the
proposal](adopting.md).

## The caller's context: `std::current_coroutine_context()`

[P4127R0] shows that in C++ as it is only a parameter (`std::allocator_arg_t`) or ambient state (a thread-local, which
[P4506R0] proposes) can bring the frame allocator to `operator new`, and documents what each costs. This feature keeps
the parameter, so nothing is ambient, and the compiler fills it in at the call (see [Why not `allocator_arg_t`, or a
thread-local](README.md#why-not-allocator_arg_t-or-a-thread-local)).

- **[\[support.coroutine\]]**: like `std::source_location::current()`, in a default argument it is evaluated at the call
  site. There it is `promise.context()` of the coroutine that encloses the call, converted to the parameter's type.
  Written directly in a coroutine body it is that coroutine's `promise.context()`.
- Evaluated where no coroutine encloses it, it is **ill-formed**, so a call outside a coroutine that relies on the
  default never loses the context silently. Only the use is checked: a plain function may declare the parameter with
  this default and pass on what it receives
  (`task<int> middle_twice(int x, frame_context ctx = std::current_coroutine_context())`), and a root (`main`, a
  callback, a coroutine of another type) passes a context of its own.
- **[\[dcl.fct.def.coroutine\]]**: the optional promise member `context()`.
- Nothing else changes. The parameter reaches `operator new` and the promise constructor through today's parameter
  preview. It is an ordinary parameter, so the feature alters no ABI.
- Making the parameter implicit is tempting, but not proposed (see [An implicit context
  parameter](alternatives.md#an-implicit-context-parameter)).

The examples are in [The caller's context](README.md#the-callers-context), and the details for the
wording in [Wording notes](#wording-notes).

## The stopped completion: `await_stopped()` and `return_stopped()`

- **[\[expr.await\]]**: an awaiter may declare `bool await_stopped()`. On every path that would call `await_resume()`,
  the generated code first asks `await_stopped()`. When it returns `true`, the coroutine calls the promise's
  `return_stopped()` instead of `return_value()` or `return_void()`, leaves every live scope as `co_return` does, and
  goes on to `final_suspend`. No handler of the body sees the stop. A destructor that throws on the way out calls
  `std::terminate`.
- An awaiter that cannot stop through `await_stopped()` declares no `await_stopped()`, or a `static constexpr` one that
  returns `false`. Then no check is generated. Every other awaiter may stop.
- **[\[dcl.fct.def.coroutine\]]**: the optional promise member `return_stopped()`, non-throwing. Awaiting an awaiter
  that may stop in a coroutine whose promise has no `return_stopped()` is **ill-formed**, for the same reason as a
  missing context. Such a coroutine awaits through an adaptor that handles the stop and whose awaiter cannot stop (in
  `mp_coro`, `stopped_as_optional`).
- The awaiters of `initial_suspend()` and `final_suspend()` must not be able to stop.

### How a stop travels

The leaf that observes a stop records it in its awaiter, which lives in the frame, and calls an ordinary `resume()`. The
coroutine unwinds and completes as stopped. At `final_suspend` it transfers to its parent. The `await_stopped()` of the
parent's task awaiter reads the stop from the child's promise, so the parent unwinds in the same way, and so on up.

There is no new member of `std::coroutine_handle<>` (see [Nothing that compiles today changes
meaning](#nothing-that-compiles-today-changes-meaning)). A leaf that holds only a `std::coroutine_handle<>` signals a
stop with nothing stored beside the handle, through the same `resume()` as a value. Today it has to capture the promise
type at `await_suspend` and take a second path.

The examples are in [The stopped completion](README.md#the-stopped-completion), and the
details for the wording in [Wording notes](#wording-notes).

### Example: the protocol without a library

[Run it on Compiler Explorer][ce-3-protocol] ([source](../../example/compiler-explorer/3-protocol.cpp)). Both features
against the bare language, with no library: a promise with `context()` and `return_stopped()`, a task awaiter and a leaf
with `await_stopped()`. The prototype spells `std::current_coroutine_context()` as
`__builtin_current_coroutine_context()`. The members the features add:

```cpp
struct task {
  struct promise_type {
    // ...
    my_context context() const { return ctx; }          // The caller's context: what a callee's default argument gets
    void return_stopped() noexcept { stopped = true; }  // The stopped completion: the third completion
    // ...
  };
  // ...
  bool await_stopped() noexcept { return h.promise().stopped; }  // The stopped completion: asked before await_resume()
  int await_resume() { return h.promise().value; }
};

task parent(my_context ctx = __builtin_current_coroutine_context())
{
  guard g{"parent"};
  co_return co_await leaf() + 1;  // leaf gets parent's context; leaf's stop unwinds parent
}
```

It prints `leaf runs in context 'root'`, then `~leaf` and `~parent`, then `parent completed as stopped`.

## The await-time environment: nothing new

The stop token needs no language feature and no new library interface. It uses the protocol of `std::execution`: an
awaiter reads it from the awaiting coroutine's promise in `await_suspend`, `get_stop_token(get_env(h.promise()))`. An
awaiter that does not read the environment, or takes a `std::coroutine_handle<>` and so cannot reach the promise, is not
cancelled.

## Library support

The language features need no library type: `std::current_coroutine_context()` yields `promise.context()` converted to
the parameter's type, whatever both are. Two frameworks pass a context to each other only if they agree on its type,
though, so the proposal needs a vocabulary type, and a few small tools that every framework would otherwise write.

### `frame_context`

Proposed. One `std::pmr::memory_resource*` (see [Open questions](#open-questions)). Without a common type each
framework's context converts only to its own.

### `frame_context_promise`, a candidate for a separate library-only proposal

It finds the parameter, allocates the frame with the resource in a footer, and gives `context()`. Every framework would
write it the same way. The precedent is `std::execution::with_awaitable_senders`, a public base class for authors of
promise types. In `mp_coro` it is public for this reason. The footer is an implementation detail that a proposal would
not specify. The same promise allocates and frees a frame, so a footer is never read by another framework.

Its constructor would have *Mandates* rather than *Constraints*. When no promise constructor takes the coroutine's
parameters, [\[dcl.fct.def.coroutine\]] falls back to default-constructing the promise. With a constraint, the compiler
would therefore report a missing default constructor instead of the missing parameter. Worse, a promise that happens to
have a default constructor would compile without the context, which is the silent loss the feature exists to prevent.

### A context from an allocator

Proposed (name and interface open). The problem: in `std::execution` the allocator comes from the receiver, but a
coroutine takes its frame memory as a `frame_context`. A library that creates a coroutine in `connect`, when the
receiver is known (see [Create a coroutine in
`connect`](adopting.md#create-a-coroutine-in-connect-when-the-receivers-allocator-should-hold-its-frame)), has to turn
the one into the other. In `mp_coro`
the user writes only this:

```cpp
// the task is created in connect, with a context made from the receiver's get_allocator
stdexec::sync_wait(stdexec::write_env(
  as_sender([&](frame_context c) { return pipeline_task(a, ctx, c); }),
  stdexec::env{stdexec::prop{stdexec::get_allocator, std::pmr::polymorphic_allocator<std::byte>(&a)}}));
```

The operation state that `connect` returns holds an object that makes the context from the allocator, and calls the
factory with it. The conversion depends on the allocator:

| The receiver's allocator | The `frame_context` |
| --- | --- |
| none, or `std::allocator` | `frame_context{}`, `operator new` |
| `std::pmr::polymorphic_allocator` | its `resource()` |
| any other, whose pointer type is a raw pointer (as `std::execution::task` already mandates) | a new `memory_resource` that allocates through a copy of the allocator |

Only the last row needs a new type. The library creates that adapter, not the user, so the user cannot manage its
lifetime. It therefore lives as long as anything it allocated: its creator (the operation state) holds one reference
and every allocation one more, and the last to let go destroys it. That costs one allocation of the adapter, and an
atomic increment and decrement per frame, only for such an allocator. A coroutine created from it may then outlive the
operation, as with `allocator_arg_t`, where every frame keeps a copy of the allocator
(`a_frame_may_outlive_the_operation_that_allocated_it`). A resource that the user names, as in `frame_context{&arena}`,
has to outlive the frames, as with `std::pmr::polymorphic_allocator`.

The proposal adds the conversion as one library facility: an owning object made from an allocator that gives a
`frame_context`. Without it in the standard, every framework that creates coroutines in `connect` writes its own. It is
a cost of the design: with `allocator_arg_t` the receiver's allocator is passed to the coroutine as it is, and only a
single context type for every allocator needs the adapter. In `mp_coro` it is `detail::frame_resource<Alloc>`, over the
adapter `detail::counted_allocator_resource<Alloc>`, in
[`experimental/stdexec.h`](../../src/include/mp-coro/experimental/stdexec.h).

### Whether an awaitable may stop

Proposed (name open; `mp_coro::may_stop<A, Promise = void>`). True when the awaiter declares an `await_stopped()` that
is not a `static constexpr` `false`: the property the compiler computes for the requirement that a promise without
`return_stopped()` cannot await it (see [The stopped
completion](#the-stopped-completion-await_stopped-and-return_stopped)). The compiler computes it for `co_await a` in a
coroutine with a given promise, after the promise's `await_transform` and the lookup of `operator co_await`
([\[expr.await\]]). So the trait takes the promise as well. A sender, for example, is awaitable only through
`await_transform`: in `mp_coro::task` it may stop when it may complete with `set_stopped()`, and without a promise it is
not an awaitable at all. With `Promise = void` the awaitable is awaited as it is. Generic code needs the same answer,
for example to return an `optional` only when an operation may stop. The library computes it from the types and prefers
a member `operator co_await` to a non-member one. A standard trait would get the answer from the compiler, with the
overload resolution of [\[expr.await\]]. `std::execution::sends_stopped<Sndr, Env>` cannot give it, because an awaitable
that is not otherwise a sender is a sender through `connect-awaitable` ([\[exec.connect\]]). Its completion signatures
always contain `set_stopped_t()` ([\[exec.getcomplsigs\]]), since any awaiter may call `unhandled_stopped()` at run
time. For such an awaitable `sends_stopped` is therefore always `true`.

### A cancellation point

Proposed (name open; `mp_coro::stop_if_requested`). A place where a requested stop takes effect: it completes as
stopped if a stop has been requested, and does nothing otherwise.

A leaf that is cancelled completes as stopped by itself, and every level above it unwinds. A coroutine needs a
cancellation point only where no such leaf is awaited: in a stretch that computes between two awaits, or before it
starts new work. There it is one statement:

```cpp
task<result> process(std::span<const item> items, frame_context = std::current_coroutine_context())
{
  result r;
  for (const item& i : items) {
    co_await stop_if_requested;  // stops between two items, not in the middle of one
    r += compute(i);             // no await: nothing else would see the stop
  }
  co_return r;
}
```

In a coroutine with `unhandled_stopped()`, C++26 can write it as `if ((co_await
read_env(get_stop_token)).stop_requested()) co_await just_stopped();`. That is two statements at every place, and
`std::execution::task` reschedules both awaits through `affine`. In a pipeline stdexec has
`exec::unless_stop_requested(sndr)`.

The object needs no language feature, and it is proposed as a library facility only. It is cheap in every coroutine, in
C++26 as well, because it is also a sender with two members that [\[exec.as.awaitable\]] and [\[exec.affine\]] already
look for:

- a member `as_awaitable(p)`, which gives an awaiter that reads the stop token of the awaiting promise and does not
  suspend unless a stop has been requested: with `return_stopped()` it reports the stop through `await_stopped()`, and
  with only `unhandled_stopped()` it calls that, as any stopped sender does today;
- a member `affine()`, which returns the object itself, because it completes where it starts.

As a generic sender it would connect a receiver, suspend the coroutine and resume it from inside `start()` at every
cancellation point, and in `std::execution::task` it would also be rescheduled.

In a pipeline the same object completes with `set_stopped()` if a stop has been requested through the receiver's
environment, and with `set_value()` otherwise. `then` does not read the stop token, so `just() | then(f)` calls `f` even
after a stop, and `stop_if_requested | then(f)` does not. stdexec's `exec::unless_stop_requested(sndr)` already does
this for a pipeline. The sender interface is proposed because the object needs it anyway for `as_awaitable` and
`affine()`, not as a new pipeline algorithm.

## Against C++26

What the proposal gains and loses is summarized in [Differences at a glance](README.md#differences-at-a-glance), and for
`std::execution` in [`std::execution`](execution.md).

### Nothing that compiles today changes meaning

- The compiler asks for the new members only where they are declared: `await_stopped()` on an awaiter,
  `return_stopped()` and `context()` on a promise. A program that declares none of them gets the same code as today
  (except through `std::execution::task`, below). The exception is an awaiter that already has a member named
  `await_stopped` for another purpose. Such an awaiter would change meaning. The `await_` prefix belongs to the
  protocol, as `await_ready` does. The same holds for a promise that already has a member named `return_stopped` for
  another purpose. The updated `as_awaitable` would take the new branch for it, and the sender's stop would call that
  member. `return_` is the prefix of the protocol's `return_value` and `return_void`. A promise with an unrelated
  `context()` is asked for it only where `std::current_coroutine_context()` is evaluated, which no existing code does,
  and a result that does not convert to the parameter's type is diagnosed.
- No ABI change in the language features: the frame layout, `std::coroutine_handle` and every existing signature stay. A
  function that adopts the context parameter changes its own signature, as adding any parameter does. For an
  implementation that has shipped `std::execution::task`, the additions change the layout of its promise (see
  [`std::execution::task` adopts the proposal](execution.md#stdexecutiontask-adopts-the-proposal)).
- The protocols of `std::execution` stay (see [`std::execution`](execution.md)). The await-time environment is
  the one of `std::execution` (`get_env`, `get_stop_token`, `get_allocator`). Only a stop in `std::execution::task`
  takes another path, because its promise adopts `return_stopped()`.
- A coroutine type that adopts nothing still works with one that does (see [Meeting a coroutine type that adopts
  nothing](#meeting-a-coroutine-type-that-adopts-nothing)).

### Meeting a coroutine type that adopts nothing

Here "an old coroutine" is one of a type whose promise has none of `context()`, `return_stopped()` and `get_env()`, "a
new coroutine" one of a type that adopts the features, and "an old awaitable" one whose awaiter reads nothing from the
awaiting promise. Both old kinds keep working: an old awaitable gives a new coroutine a value or an exception as today,
and an old coroutine gets the same from an awaiter that cannot stop. Only these cases differ:

| Case | Under the proposal |
| --- | --- |
| An old coroutine creates a new one | it cannot use the default argument (its promise has no `context()`), so it passes the context explicitly |
| An old coroutine awaits an awaiter that may stop | ill-formed (no `return_stopped()`), not a stop lost at run time; it awaits through an adaptor that handles the stop |
| An old coroutine awaits a new one | the new one is asked to stop only if the old promise has `get_env()` answering `get_stop_token` |
| A new coroutine awaits an old awaitable | the awaitable is not cancelled; a stop takes effect at the next cancellation point |
| A new coroutine creates a coroutine of an old type | the context reaches it only through the old type's own channel, such as `allocator_arg_t` |

What a task type does in each case is in [Coroutine types that adopt
nothing](adopting.md#coroutine-types-that-adopt-nothing).

## Open questions

Each with the answer we propose.

- **A destructor that throws on the stop path.** Question 12 of the 13 wording questions in the Clang note
  `clang/docs/CoroutineContextPrototype.md`. The stop is a jump through the cleanups, so no handler sees the stop
  itself. In the prototype a destructor that throws on that path behaves as one that throws during a `break`: a `catch`
  that encloses the object catches it, the coroutine goes on from that handler, and the stop is lost. **Proposed:** the
  exception calls `std::terminate`. A stop is not resumable, and a handler that went on would call `return_value()`
  after `return_stopped()`. The emulation already terminates, because its stop is an exception and a destructor that
  throws during unwinding terminates. The prototype does not yet. The note assumed that a throw from a destructor while
  a suspended coroutine is destroyed terminates too. It does not, which is a separate defect (see
  [below](#related-a-destructor-that-throws-while-a-coroutine-is-destroyed)).
- **Whether [`frame_context`](#frame_context) carries other creation-time state.** **Proposed:** no, one
  `memory_resource*`. A framework that needs more defines its own context type: `std::current_coroutine_context()`
  converts `promise.context()` to the parameter's type, so a richer context can still convert to `frame_context` for
  coroutines of other libraries.
- **A coroutine that declares both `allocator_arg_t` and a `frame_context` parameter.** **Proposed:** ill-formed for
  the standard promises and for `frame_context_promise`. That can later be relaxed to a rule that one wins, and the
  reverse change would break code.
- **Names.** The trait [whether an awaitable may stop](#whether-an-awaitable-may-stop) is open. For [a cancellation
  point](#a-cancellation-point), `stop_if_requested` reads as what it does, next to stdexec's `unless_stop_requested`.

## Related: a destructor that throws while a coroutine is destroyed

Not part of this proposal, and to be proposed separately, because it has to be fixed whatever happens to this one.
[\[dcl.fct.def.coroutine\]] says that when `destroy()` is called on a suspended coroutine, "control in the coroutine is
considered to be transferred out of the function". It does not say what happens when a destructor run by that transfer
throws. GCC 15 and Clang treat the handlers of the coroutine's body as active: a `catch` that encloses the suspend point
catches the exception inside `destroy()`, and the body goes on running in a frame that is being destroyed. In a
coroutine of plain C++20 the body runs to its end, and `destroy()` then returns normally. In `std::execution::task`,
whose `unhandled_stopped()` destroys the frame, stdexec crashes. Every coroutine type that destroys suspended coroutines
(a generator left before its end, a task that is cancelled, every `std::execution::task` that stops) can meet this case,
and the wording does not say what happens. The fix we propose is that such an exception calls `std::terminate`, as on
the stop path above. A draft of the core issue, with the program and the suggested wording, is in
[cwg-destroy.md](cwg-destroy.md).

## Later

A `stopped { }` handler block ([D4482R0] placeholder syntax) and asynchronous cleanup (`co_await` in handlers,
[P1662R0]'s `co_using`). Because the stopped coroutine is resumed, both can run in its own body. Until then a library
adaptor covers one await at a time (in `mp_coro`, `stopped_as_optional`).

## Wording notes

**The caller's context.**

- A call in a lambda inside a coroutine uses no coroutine's context: the lambda is not a coroutine, so a call there that
  uses the default is ill-formed. A lambda that is itself a coroutine uses its own promise.
- Default arguments do not survive a function pointer, `std::invoke`, `std::function` or `std::bind`. There the context
  is passed explicitly anyway. [P4506R0] (§4.2) counts this and the lambda above among the costs of every design that
  keeps the context in the parameter list.
- Only a **potentially evaluated** use is checked. In an unevaluated operand (`decltype(leaf(1))`, `sizeof`,
  `noexcept`, a `requires`-expression) nothing is evaluated, so no coroutine is needed. Generic code asks for the type
  of a call or whether it is valid outside any coroutine (a concept is never defined inside one), and the check would
  otherwise reject every such question. `requires { leaf(1); }` is satisfied even where an evaluated `leaf(1)` would be
  ill-formed.
- In a **default member initializer** the use is checked where the initializer is used, as
  `std::source_location::current()` there reports that place:

  ```cpp
  struct S {
    frame_context ctx = std::current_coroutine_context();
  };

  task<void> f(frame_context = std::current_coroutine_context())
  {
    S a{};        // OK: aggregate initialization uses the initializer here, in f: a.ctx is f's context
    S b;          // ill-formed: the implicit default constructor of S uses it, and it is not a coroutine
    S c = S();    // ill-formed for the same reason: S() value-initializes through that constructor
    co_return;
  }
  ```

  Only the first form is tested (`a_default_member_initializer_takes_the_context_of_the_coroutine`). The prototype
  rejects the other two, but in CodeGen (`cannot compile this unresolved coroutine context yet`), not with the
  diagnostic of a use outside a coroutine.

**The stopped completion.**

- The paths that would call `await_resume()` are three: `await_ready()` returned `true`, `await_suspend()` returned
  `false`, or the coroutine was resumed. `return_stopped()` is called where `return_value()` or `return_void()` would
  be, before the coroutine leaves any scope.
- A stop is `{ p.return_stopped(); goto final-suspend; }` at the suspend point, the form [\[stmt.return.coroutine\]]
  specifies for a coroutine return statement. A suspend point can be in the middle of a full-expression,
  `f(std::string("a"), co_await s)` or `T x{a, co_await s, b}`, where a `goto` alone says nothing of the temporaries
  already made or the subobjects already initialized. The wording destroys those as [\[except.ctor\]] does for an
  exception, but without matching any handler of the body, before it leaves the enclosing scopes. The prototype does
  this (`a_stop_inside_a_full_expression_destroys_what_it_made`).
- At the final suspend point the coroutine is already complete, so there is nothing left to unwind. At the initial one
  a stop could skip the body, but that would give every coroutine of the task type a cancellation point its author did
  not write. A coroutine that wants one at its start awaits a cancellation point as its first statement.

[ce-3-protocol]: https://godbolt.org/z/sxhxW37Gr
[\[dcl.fct.def.coroutine\]]: https://eel.is/c++draft/dcl.fct.def.coroutine
[\[except.ctor\]]: https://eel.is/c++draft/except.ctor
[\[exec.affine\]]: https://eel.is/c++draft/exec.affine
[\[exec.as.awaitable\]]: https://eel.is/c++draft/exec.as.awaitable
[\[exec.connect\]]: https://eel.is/c++draft/exec.connect
[\[exec.getcomplsigs\]]: https://eel.is/c++draft/exec.getcomplsigs
[\[expr.await\]]: https://eel.is/c++draft/expr.await
[\[stmt.return.coroutine\]]: https://eel.is/c++draft/stmt.return.coroutine
[\[support.coroutine\]]: https://eel.is/c++draft/support.coroutine
[P1662R0]: https://wg21.link/p1662r0
[D4482R0]: https://isocpp.org/files/papers/D4482R0.html
[P4127R0]: https://wg21.link/p4127r0
[P4506R0]: https://isocpp.org/files/papers/P4506R0.pdf
