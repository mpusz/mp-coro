# The proposal: the language rules and the library support

Part of [Coroutine context and the stopped completion](README.md). Label: Proposed, with one Against C++26 section
([Against C++26](#against-c26)).

The rules are implemented in a Clang prototype (see [The prototype compiler](building.md#the-prototype-compiler)). The
changes to `std::execution` are in [Integration with `std::execution`](execution.md).

## Rule 1: `std::current_coroutine_context()`

- **[support.coroutine]**: like `std::source_location::current()`, in a default argument it is evaluated at the call
  site. There it is `promise.context()` of the coroutine that encloses the call, converted to the parameter's type.
  Written directly in a coroutine body it is that coroutine's `promise.context()`.
- Evaluated where no coroutine encloses it, it is **ill-formed**. That is the case for a call that uses such a default
  argument in a function that is not a coroutine, a call in a lambda inside a coroutine included (a lambda that is
  itself a coroutine uses its own promise), and for the expression written directly in the body of a function that is
  not a coroutine. The rule exists so that a context is never lost silently. Writing it as a default argument is allowed
  in the declaration of any function. Only its use is checked. A plain function may therefore declare the parameter with
  this default: called from a coroutine it gets that coroutine's context, called from elsewhere it needs an explicit
  argument. A root (`main`, a callback, a coroutine of another type) passes a context of its own, and a plain function
  that returns a task (`task<int> middle_twice(int x, frame_context ctx = std::current_coroutine_context())`) passes on
  the context it received. Default arguments do not survive a function pointer, `std::invoke`, `std::function` or
  `std::bind`. There the context is passed explicitly anyway.
- Only a **potentially evaluated** use is checked. In an unevaluated operand (`decltype(leaf(1))`, `sizeof`, `noexcept`,
  a `requires`-expression) nothing is evaluated, so no coroutine is needed. Generic code asks for the type of a call or
  whether it is valid outside any coroutine (a concept is never defined inside one), and the check would otherwise
  reject every such question. The answer is about the call, not about the place: `requires { leaf(1); }` is satisfied
  even where an evaluated `leaf(1)` would be ill-formed.
- In a **default member initializer** the use is checked where the initializer is used, as
  `std::source_location::current()` there reports that place. Aggregate initialization in a coroutine body takes that
  coroutine's context. A constructor is not a coroutine, so a constructor that uses the initializer is ill-formed, an
  implicit one as in `S s;` included.
- **[dcl.fct.def.coroutine]**: the optional promise member `context()`.
- Nothing else changes. The parameter reaches `operator new` and the promise constructor through today's parameter
  preview. It is an ordinary parameter, so the language change alters no ABI (see [Nothing that compiles today changes
  meaning](#nothing-that-compiles-today-changes-meaning)).
- Making the parameter implicit is tempting, but not proposed (see [An implicit context
  parameter](alternatives.md#an-implicit-context-parameter)).

### Examples of rule 1

[Run it on Compiler Explorer][ce-1-context] ([source](../../example/compiler-explorer/1-context.cpp)). Seven frames
(`top`, two `middle`, four `leaf`) come from the resource the root names, and no other call site names the context. The
program prints `result 48, frames from the arena: 7`.

[Run it on Compiler Explorer][ce-4-error-not-a-coroutine]
([source](../../example/compiler-explorer/4-error-not-a-coroutine.cpp)). The plain function `twice` declares the default
and passes on what it received, and compiles. The plain function `wrapper` uses the default and does not compile. The
compiler reports `error: '__builtin_current_coroutine_context()' used in 'wrapper', which is not a coroutine`, with the
note `a function that is not a coroutine must take the context as a parameter and pass it on`.

## Rule 2: `await_stopped()` and `return_stopped()`

- **[expr.await]**: an awaiter may declare `bool await_stopped()`. On every path that would call `await_resume()`
  (`await_ready()` returned `true`, `await_suspend()` returned `false`, or the coroutine was resumed), the generated
  code first asks `await_stopped()`. When it returns `true`, the coroutine calls the promise's `return_stopped()`
  instead of `return_value()` or `return_void()`, at the point where those would be called, before it leaves any scope.
  Then it leaves every live scope, running the destructors as `co_return` does, and goes on to `final_suspend`. A stop
  is thus `{ p.return_stopped(); goto final-suspend; }` at the suspend point. That is the form [stmt.return.coroutine]
  specifies for a coroutine return statement. A suspend point can be in the middle of a full-expression,
  `f(std::string("a"), co_await s)` or `T x{a, co_await s, b}`, where a `goto` alone says nothing of the temporaries
  already made or the subobjects already initialized. The wording destroys those as [except.ctor] does for an exception,
  but without matching any handler of the body, before it leaves the enclosing scopes. The prototype does this
  (`a_stop_inside_a_full_expression_destroys_what_it_made`), and so does the emulation, by throwing. An exception thrown
  by a destructor on the way out is handled as for `co_return` in the prototype (see [Open questions](#open-questions),
  question 12).
- An awaiter that cannot stop declares no `await_stopped()`, or a `static constexpr` one that returns `false`. Then no
  check is generated. Every other awaiter may stop.
- **[dcl.fct.def.coroutine]**: the awaiters of `initial_suspend()` and `final_suspend()` must not be able to stop. If
  one can, the coroutine is ill-formed. At the final suspend point the coroutine is already complete, so there is
  nothing left to unwind. At the initial one a stop could skip the body, but that would give every coroutine of the task
  type a cancellation point its author did not write. A coroutine that wants one at its start awaits a cancellation
  point as its first statement (in `mp_coro`, `co_await stop_if_requested`).
- **[dcl.fct.def.coroutine]**: the optional promise member `return_stopped()`, non-throwing. Awaiting an awaiter that
  may stop in a coroutine whose promise has no `return_stopped()` is **ill-formed**, for the same reason as a missing
  context. Such a coroutine awaits through an adaptor that handles the stop and whose awaiter declares no
  `await_stopped()` (in `mp_coro`, `stopped_as_optional`).

### How a stop travels

The leaf that observes a stop records it in its awaiter, which lives in the frame, and calls an ordinary `resume()`. The
coroutine unwinds and completes as stopped. At `final_suspend` it transfers to its parent. The `await_stopped()` of the
parent's task awaiter reads the stop from the child's promise, so the parent unwinds in the same way, and so on up.

There is no new member of `std::coroutine_handle<>` (see [Nothing that compiles today changes
meaning](#nothing-that-compiles-today-changes-meaning)). A leaf that holds only a `std::coroutine_handle<>` can signal a
stop, because it only needs `resume()`.

[Run it on Compiler Explorer][ce-2-stopped] ([source](../../example/compiler-explorer/2-stopped.cpp)). A stop is
requested before the start. `leaf` stops at its cancellation point, `~leaf` and `~middle` run, and the `catch (...)` in
`middle` is never entered. Awaited directly, `middle` completes as stopped. `top` handles the stop through
`stopped_as_optional` and returns `-1`.

[Run it on Compiler Explorer][ce-5-error-no-return-stopped]
([source](../../example/compiler-explorer/5-error-no-return-stopped.cpp)). A coroutine type that knows nothing of the
proposal awaits a task. Through `stopped_as_optional` it compiles. Awaiting the task directly in `bad()` does not, and
the compiler reports `error: awaiter type 'rvalue_awaiter' may report a stop through 'await_stopped()', but the promise
type 'std::coroutine_traits<fire_and_forget>::promise_type' (aka 'typename fire_and_forget::promise_type') does not
declare the member 'return_stopped()'`. `rvalue_awaiter` is the awaiter of `mp_coro::task`.

### Example: the protocol without a library

[Run it on Compiler Explorer][ce-3-protocol] ([source](../../example/compiler-explorer/3-protocol.cpp)). Both rules
against the bare language, with no library: a promise with `context()` and `return_stopped()`, a task awaiter and a leaf
with `await_stopped()`. The prototype spells `std::current_coroutine_context()` as
`__builtin_current_coroutine_context()`. The members the rules add:

```cpp
struct task {
  struct promise_type {
    // ...
    my_context context() const { return ctx; }          // Rule 1: what a callee's default argument gets
    void return_stopped() noexcept { stopped = true; }  // Rule 2: the third completion
    // ...
  };
  // ...
  bool await_stopped() noexcept { return h.promise().stopped; }  // Rule 2: asked before await_resume()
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

The stop token needs no language rule and no new library interface. It uses the protocol of `std::execution`: an awaiter
reads it from the awaiting coroutine's promise in `await_suspend`, `get_stop_token(get_env(h.promise()))`. An awaiter
that does not read the environment, or takes a `std::coroutine_handle<>` and so cannot reach the promise, is not
cancelled.

## Library support

The language rules need no library type: `std::current_coroutine_context()` yields `promise.context()` converted to the
parameter's type, whatever both are. Two frameworks pass a context to each other only if they agree on its type, though,
so the proposal needs a vocabulary type, and a few small tools that every framework would otherwise write.

### `frame_context`

Proposed. One `std::pmr::memory_resource*` in this experiment. Whether it should also carry other creation-time state is
open. Without a common type each framework's context converts only to its own.

### `frame_context_promise`, a candidate for a separate library-only proposal

A candidate for a separate, library-only proposal. It finds the parameter, allocates the frame with the resource in a
footer, and gives `context()`. Every framework would write it the same way. The precedent is
`std::execution::with_awaitable_senders`, a public base class for authors of promise types. In `mp_coro` it is public
for this reason. The footer is an implementation detail that a proposal would not specify. The same promise allocates
and frees a frame, so a footer is never read by another framework.

Its constructor would have *Mandates* rather than *Constraints*. When no promise constructor takes the coroutine's
parameters, [dcl.fct.def.coroutine] falls back to default-constructing the promise. With a constraint, the compiler
would therefore report a missing default constructor instead of the missing parameter. Worse, a promise that happens to
have a default constructor would compile without the context, which is the silent loss the rule exists to prevent.

### A context from an allocator

Proposed. A receiver's `get_allocator` gives an allocator, but a coroutine created with that allocator needs a
`frame_context`. A `std::pmr::polymorphic_allocator` gives its resource, and `std::allocator` means `operator new`. Any
other allocator whose pointer type is a raw pointer (as `std::execution::task` already mandates) needs a
`memory_resource` that allocates through it. The adapter is created by the library, not by the user, so the user cannot
manage its lifetime. It therefore lives as long as anything it allocated: its creator holds one reference and every
allocation one more, and the last to let go destroys it. That costs one allocation of the adapter, and an atomic
increment and decrement per frame, only for such an allocator. A coroutine created from it may then outlive its creator,
as with `allocator_arg_t`, where every frame keeps a copy of the allocator. A resource that the user names, as in
`frame_context{&arena}`, has to outlive the frames, as with `std::pmr::polymorphic_allocator`. Without such an adapter
in the standard, every framework writes its own (`mp_coro`'s is `counted_allocator_resource<Alloc>` with
`frame_resource<Alloc>` in `experimental/stdexec.h`, still in `detail`).

### Whether an awaitable may stop

Proposed (name open; `mp_coro::may_stop<A, Promise = void>`). True when the awaiter declares an `await_stopped()` that
is not a `static constexpr` `false`: the property the compiler computes for the rule that a promise without
`return_stopped()` cannot await it (see [Rule 2](#rule-2-await_stopped-and-return_stopped)). The compiler computes it
for `co_await a` in a coroutine with a given promise, after the promise's `await_transform` and the lookup of `operator
co_await` ([expr.await]). So the trait takes the promise as well. A sender, for example, is awaitable only through
`await_transform`: in `mp_coro::task` it may stop when it may complete with `set_stopped()`, and without a promise it is
not an awaitable at all. With `Promise = void` the awaitable is awaited as it is. Generic code needs the same answer,
for example to return an `optional` only when an operation may stop. The library computes it from the types and prefers
a member `operator co_await` to a non-member one. A standard trait would get the answer from the compiler, with the
overload resolution of [expr.await]. `std::execution::sends_stopped<Sndr, Env>` cannot give it, because an awaitable
that is not otherwise a sender is a sender through `connect-awaitable` ([exec.connect]). Its completion signatures
always contain `set_stopped_t()` ([exec.getcomplsigs]), since any awaiter may call `unhandled_stopped()` at run time.
For such an awaitable `sends_stopped` is therefore always `true`.

### A cancellation point

Proposed (name open). A sender that completes with `set_stopped()` if a stop has been requested through the receiver's
environment, and with `set_value()` otherwise. In `mp_coro` it is the awaitable `stop_if_requested` and the sender
`experimental::stop_point`. As a sender it serves pipelines and coroutines alike. Awaited in a coroutine with
`return_stopped()` it unwinds that coroutine, and in one with `unhandled_stopped()` it behaves as any stopped sender
does today. C++26 has no such sender. In a coroutine with `unhandled_stopped()` it can be written today as `if
((co_await read_env(get_stop_token)).stop_requested()) co_await just_stopped();`, which is two statements at every place
that needs a cancellation point.

## What a coroutine framework adds

The rows are independent of each other, so a framework takes only the ones it needs.

| To | Its promise adds | Its task's awaiter adds |
| --- | --- | --- |
| allocate its frames from the caller's context | a constructor or `operator new` that finds the `frame_context` among the parameters, and an `operator delete` that reads the footer: the mix-in `mp_coro::frame_context_promise`, reusable as is | |
| pass its context on to the coroutines it creates | `context()` | |
| give a stop token to what it awaits | `get_env()` answering `get_stop_token` (and `get_allocator`), as `std::execution::task`'s promise already does | |
| be cancelled by whoever awaits it | | an `await_suspend` that takes `std::coroutine_handle<P>` instead of `std::coroutine_handle<>`, reads `get_stop_token(get_env(h.promise()))` and hands the token to its own promise |
| complete as stopped | `return_stopped()`, which records the stop | `await_stopped()`, which reads it |

The mix-in of the first row is the candidate
[`frame_context_promise`](#frame_context_promise-a-candidate-for-a-separate-library-only-proposal). [The protocol without a
library](#example-the-protocol-without-a-library) shows the last row and `context()`. What these rows are for
`mp_coro::task` is in [The task](mp-coro.md#the-task).

## Against C++26

### Gained and lost

- **Gained:** a frame allocator that reaches the callee without `allocator_arg_t` at every call; a stopped completion
  for any coroutine type, not only for those with `unhandled_stopped()`; a stop that resumes the body, so that a handler
  and asynchronous cleanup become possible later.
- **Lost:** no existing feature is removed. Three member names (`context`, `await_stopped`, `return_stopped`) get a
  meaning in the protocol. If `frame_context` holds a `std::pmr::memory_resource*`, as here, a frame allocation is a
  virtual call, where `allocator_arg_t` with a concrete allocator can be inlined. `allocator_arg_t` remains for that
  case.
- **Different behavior:** none for code that declares none of the new members (see [Nothing that compiles today changes
  meaning](#nothing-that-compiles-today-changes-meaning)), except a stop in `std::execution::task`, which adopts
  `return_stopped()` (see [What changes in behavior](execution.md#what-changes-in-behavior)).

What `std::execution` gains and loses is in [execution.md](execution.md#against-c26).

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
- No ABI change in the language rules: the frame layout, `std::coroutine_handle` and every existing signature stay. A
  function that adopts the context parameter changes its own signature, as adding any parameter does. For an
  implementation that has shipped `std::execution::task`, the additions change the layout of its promise (see [Nothing
  in C++26 has to change first](execution.md#nothing-in-c26-has-to-change-first)).
- The protocols of `std::execution` stay (see [execution.md](execution.md#against-c26)). The await-time environment is
  the one of `std::execution` (`get_env`, `get_stop_token`, `get_allocator`). Only a stop in `std::execution::task`
  takes another path, because its promise adopts `return_stopped()`.
- A coroutine type that adopts nothing still works with one that does (see [Meeting a coroutine type that adopts
  nothing](#meeting-a-coroutine-type-that-adopts-nothing)).

### Meeting a coroutine type that adopts nothing

Here "an old coroutine" is one of a type whose promise has none of `context()`, `return_stopped()` and `get_env()`, "a
new coroutine" one of a type that adopts the rules, and "an old awaitable" one whose awaiter reads nothing from the
awaiting promise. Both old kinds keep working. Each row says what they do not take part in. The second column is what
the proposal implies for any new coroutine type. What `mp_coro::task` adds, and where each row is tested, is in [Meeting
other coroutine types](mp-coro.md#meeting-other-coroutine-types).

| Case | Under the proposal |
| --- | --- |
| An old coroutine creates a new one | a call there cannot use the default argument `std::current_coroutine_context()` (the promise has no `context()`), so it passes the context explicitly |
| An old coroutine awaits an awaiter that cannot stop | as today: a value or an exception |
| An old coroutine awaits an awaiter that may stop | ill-formed (no `return_stopped()`), not a stop lost at run time |
| An old coroutine whose promise has `get_env()` awaits a new one | the new one may read the stop token by the protocol of `std::execution` |
| An old coroutine without `get_env()` awaits a new one | nothing to read: the new one is never asked to stop. It may still stop by itself, so if its awaiter may stop, the row of an old coroutine awaiting an awaiter that may stop applies |
| A new coroutine awaits an old awaitable | as today: `await_suspend` may take `std::coroutine_handle<>`; a value or an exception comes back |
| A new coroutine awaits an awaitable that reads the environment | it gets what the new coroutine's environment answers, by the protocol of `std::execution`; it need not know the coroutine type |
| A new coroutine awaits an old awaitable that a stop cannot reach | it is not cancelled |
| A new coroutine creates a coroutine of an old type | the old type allocates its frame as before; the context reaches it only through the old type's own channel |
| An old awaitable reports a cancellation in its own way (an `error_code`, an exception) | a value or an exception, as before; turning it into a stop is the awaitable's or the user's choice |

## Open questions

- The Clang note `clang/docs/CoroutineContextPrototype.md` lists 13 wording questions the prototype raised. This
  document cites question 12, which reads there:

  > **A destructor that throws on the stop path.** The stop is a jump through the cleanups, so no handler and no
  > `unhandled_exception()` sees the stop itself. But in the prototype a destructor that throws on that path behaves as
  > one that throws during a `break`: a `catch` that encloses the destroyed object catches it, the coroutine goes on
  > from that handler, and the stop is lost: the coroutine may later call `return_void()` or `return_value()` after
  > `return_stopped()`, as after a `co_return` whose destructor throws. This is a hole in the prototype, not a design
  > choice. Should the wording say this, or say that the exception calls `std::terminate`, as an exception from a
  > destructor during the destruction of a suspended coroutine does?

- Whether [`frame_context`](#frame_context) should also carry other creation-time state.
- The names of the trait [whether an awaitable may stop](#whether-an-awaitable-may-stop) and of [a cancellation
  point](#a-cancellation-point).
- A coroutine that declares both `allocator_arg_t` and a `frame_context` parameter needs a rule (see [Nothing in C++26
  has to change first](execution.md#nothing-in-c26-has-to-change-first)).

## Later

A `stopped { }` handler block (D4482R0 placeholder syntax) and asynchronous cleanup (`co_await` in handlers, P1662R0's
`co_using`). Because the stopped coroutine is resumed, both can run in its own body. Until then a library adaptor covers
one await at a time (in `mp_coro`, `stopped_as_optional`).

[ce-1-context]: https://godbolt.org/z/EaYTYG9rd
[ce-2-stopped]: https://godbolt.org/z/7xc4bfE48
[ce-3-protocol]: https://godbolt.org/z/sxhxW37Gr
[ce-4-error-not-a-coroutine]: https://godbolt.org/z/4f7brxacW
[ce-5-error-no-return-stopped]: https://godbolt.org/z/enx6K6x7r
