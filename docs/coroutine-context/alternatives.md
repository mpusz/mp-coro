# Alternatives set aside

Part of [Coroutine context and the stopped completion](README.md). The first four sections are designs for the
standard that were considered and not proposed, with the reasons. The comparison with Capy and Corosio sets a task type
that adopts the proposal against an existing design.

The section on a cancellation point at every `co_await` also says what a task type may do on its own.

## An implicit context parameter

With [the caller's context](proposal.md#the-callers-context-stdcurrent_coroutine_context), every coroutine of the task
type declares `frame_context = std::current_coroutine_context()`. The examples on this branch show the cost: it is the
one line that changes in every coroutine. Making the parameter implicit is tempting, but it is not proposed:

- The promise type opts in, for example with a member `using context_type = frame_context;`. Every function that returns
  that task type gets a hidden parameter of the context type, a plain function included. A declaration does not say
  whether the function is a coroutine, so the parameter can follow only the return type. The promise constructor and
  `operator new` see it as they see the explicit one today.
- Every call to such a function from a function that has the hidden parameter passes the caller's context:
  `promise.context()` from a coroutine, its own hidden parameter from a plain function. The user never names the
  context, so `task<int> middle_twice(int x) { return middle(2 * x); }` passes it on. A call through a function pointer,
  `std::invoke` or `std::function<task<int>(int)>` passes it too, which a default argument cannot do.

We do not know how to make it work well, because there are cases where it cannot work:

- **A function that returns something holding tasks has no hidden parameter.** `std::optional<task<int>>`,
  `std::vector<task<int>>`, a struct with a task member and a view all hold tasks, but "holds a task" cannot be defined,
  so the rule follows only the exact return type. Such a function is a root for the tasks it creates.
- **Generic code breaks the chain where the user cannot reach it.** A group over a range of tasks:

  ```cpp
  co_await when_all(ids | std::views::transform([](int i) { return middle(i); }) | std::ranges::to<std::vector>());
  ```

  The lambda returns a task, so it has the hidden parameter. The `operator*` of `transform_view`'s iterator returns a
  task too, so it also has a hidden parameter and passes it to the lambda. `ranges::to` returns a vector, so it has no
  context to pass when it dereferences the iterator. The resulting compile error is reported inside the standard
  library, and capturing the context in the lambda does not help: the lambda still expects it from its caller.

Every way we know to force those cases to work is unintuitive:

- the user passes an argument to a parameter the declaration does not show: `middle(i, ctx)` for `task<int>
  middle(int)`;
- or a parameter of the context type silently becomes the context of every call in the body.

Either way, whoever reads the code sees neither where the context comes from nor where the chain breaks. The explicit
default argument makes that boundary visible. A call in a lambda that is not a coroutine cannot use the default
argument, so the user writes `[ctx = std::current_coroutine_context()](int i) { return middle(i, ctx); }` at exactly the
place where the context stops flowing by itself.

It would also change the ABI. A task type that opts in when it is introduced changes no existing binary. A task type
that already shipped cannot opt in later: the parameter changes the calling convention of every function that returns
it. For `std::execution::task`, the decision has to be made before it ships in an implementation, or it can never opt
in. Further open questions: how a root names the context, whether the hidden parameter is part of the function type, and
mangling.

## Injecting the context parameter by reflection

Writing `frame_context ctx = std::current_coroutine_context()` in every coroutine is the cost [an implicit
parameter](#an-implicit-context-parameter) would remove. Reflection looks like a way to remove it without another
language change, so this section assumes more than any reflection paper offers. C++26 reflection ([P2996], [P3096])
reads declarations and cannot change an existing function's declaration. Token injection ([P3294]) adds new declarations
and does not edit existing ones. Assume instead a metafunction that adds the whole parameter, default argument included,
to a coroutine declaration before its first use, so that the user writes only:

```cpp
[[=mp_coro::with_context]] mp_coro::task<int> leaf(int x);   // becomes leaf(int x, frame_context = ...)
```

Even with that capability, it gives less than the implicit parameter, and it does not replace either language feature:

- **It still needs `std::current_coroutine_context()`.** The injected default argument must name the caller's context at
  the call site, and only the language feature does that. Reflection changes how the declaration is spelled, not what it
  means.
- **It keeps the limits of a default argument.** Default arguments do not survive a function pointer, `std::function` or
  `std::invoke`, so there the user has to pass a parameter they never wrote. An error message and IDE signature help
  also show `leaf(int, frame_context)` where the source shows `leaf(int)`. The implicit parameter is keyed on the return
  type, so it reaches those calls too.
- **Something must trigger the injection on every declaration.** Reflection acts on declarations, but whether a
  coroutine takes a context is a property of its task type. It must therefore be asked for per declaration, as with the
  annotation above. That is shorter than the parameter but still one token per coroutine, and a forgotten one fails the
  promise's `static_assert` as a forgotten parameter does today. A hook on the task type, which would remove the
  annotation as well, is discussed below.
- **Every redeclaration must agree.** A declaration in a header and a definition in a source file must both get the
  parameter, and the default argument may appear only once in a scope. A definition left without the annotation declares
  a different overload, and the mistake shows up only as an undefined symbol at link time.

A coroutine body needs no name for the injected parameter: `std::current_coroutine_context()` written directly in a
coroutine body is that coroutine's context. The ABI is that of the explicit form: an ordinary parameter, added to each
function that adopts it. So reflection only saves typing. Only a language feature can make the parameter disappear.

A hook on the task type (an annotation on the class that names a metafunction the compiler calls for every function
declared with that class as its return type) would remove the per-declaration annotation too. But it would be a new
language feature, and it would also:

- change a plain function that returns a task, which then needs an injected name the user never declared;
- reach generic code and the standard library's instantiations (`std::function<task<int>(int)>::operator()`, whose
  signature would then depend on its argument);
- give one function two signatures in two translation units, with no diagnostic, where only a forward declaration of
  the task type is visible, unless such a class is complete at every declaration of a function that returns it;
- make overrides stop matching: a virtual function declared where the hook was not visible and its override declared
  where it was have different parameter lists.

Restricted until it works, it becomes [the implicit parameter](#an-implicit-context-parameter), with the same cases
where it cannot work and the same open questions, and its convention would be written by each library instead of by the
standard, so a library could change the signatures of functions it did not write.

## The frame hook (variant A)

`unhandled_stopped()` becomes a core promise hook, reached through a new `std::coroutine_handle<>::set_stopped()`. The
stopped coroutine is never resumed, its frame is destroyed from outside, and the hook returns the coroutine to run next.
This is today's `std::execution` model made a language feature. It was set aside for the reasons below, even without
counting that a new entry in the frame would break the ABI:

- the stopped coroutine cannot handle its own stop (no `stopped { }` block, no `co_await` in a handler). Only a separate
  frame or adaptor above it can;
- in draft [D4471R0], "stopped" is the outcome of one await, and the body of an asynchronous function passes it on as
  its own completion. An awaiter that reports a stop under this proposal means the same;
- the destructors run when the frame is destroyed from outside, by the hook or by the owner, never from the body.

The choice rests on these differences in what the user can do, and speed is not part of it. How the speed of the two
designs is compared is in [Measurements](measurements.md#variant-a-compared-in-the-compiler).

## A cancellation point at every `co_await`

A coroutine could stop by itself at every resumption at which a stop has been requested, without `co_await
stop_if_requested` written in its body. Python (asyncio, Trio) and Kotlin (`kotlinx.coroutines`) work this way, and it
is easy to use. Two cases have to be told apart, because the first already works without it:

- **A stop requested while the coroutine waits for an operation that can be cancelled.** The leaf completes as stopped
  and every level above it unwinds with no code written by the user (see [The stopped
completion](README.md#the-stopped-completion)). `stop_if_requested` is only needed in stretches that compute
  between two awaits, or before new work starts.
- **A stop requested while an operation that cannot be cancelled runs.** The operation completes normally. Only here
  would an implicit cancellation point change anything: the coroutine would unwind at the resumption instead of going
  on.

That gain is smaller than what it costs:

- **The result of a completed operation is lost.** After `co_await db.write(x); journal.record(x);`, a stop at the
  resumption leaves the write done and its record missing. A coroutine can no longer keep an invariant across two
  awaits.
- **The languages that do it need a way out.** Python has `asyncio.shield` and Kotlin `withContext(NonCancellable)`,
  above all for cleanup code that has to await. The user then marks where a stop must not happen.
- **A mistake becomes a correctness bug.** A forgotten explicit cancellation point only delays a stop, while a forgotten
  opt-out of an implicit one corrupts state.

The language features leave the choice to the task type. They say what happens when an awaiter reports a stop, and the
task type decides which awaiters report one. A task type that wants a cancellation point at every `co_await` wraps every
awaiter in its `await_transform` with one that also reports a stop when `stop_requested()` is true after the resumption.
This takes a few lines of library code, so the paper describes it as a design choice of the task type, with the
arguments above. `mp_coro::task` keeps cancellation points explicit.

[Forbidding a stop at `initial_suspend`](proposal.md#the-stopped-completion-await_stopped-and-return_stopped) takes
nothing away from such a task type. A task that should not start once a stop has been requested is handled by the
awaiter in the parent: it checks the token before it resumes the child and, if a stop has been requested, does not
resume it and reports the stop itself. The child's frame is then destroyed before its body runs.

## Compared with Capy and Corosio

A task type that adopts the proposal, against Capy. The names in the right column (`sync_await`, `stopped_as_optional`)
are those of the reference implementation; any task type that adopts the proposal has the same behavior under its own
names.

Capy sources read at `cppalliance/capy` `b2c6d83` (2026-12-09).

### What the user sees

| | Capy | A task type that adopts the proposal |
| --- | --- | --- |
| Declaration | `task<T> f(socket&)` | `task<T> f(socket&, frame_context = std::current_coroutine_context())` |
| Call site | `co_await f(s)` | `co_await f(s)` |
| Launch | `run_async(ex, token)(f(s))`: the wrapper sets the thread-local slot in its constructor, before `f(s)` is evaluated | `sync_await(f(s, frame_context{&arena}), token)`: the context is an argument |
| Forgetting the allocator | compiles; the frame silently comes from the default resource ([P4506R0] §5) | does not compile: a plain function that drops the context, and, if the task type requires the parameter, a coroutine without it |
| Creating a task outside the launcher (`auto t = f(s);` first) | compiles; wrong allocator, silently | the argument is still required |
| Seeing a stop | the awaited I/O completes with `error::canceled`; the body checks `ec` and returns, at every level | a cancellation point or a stoppable leaf; the chain unwinds by itself |
| Handling a stop | `if (ec == cond::canceled) ...` | `co_await stopped_as_optional(...)` (later a `stopped { }` block) |
| Awaiting a foreign awaitable | must satisfy `ContextAwaitable` (two-argument `await_suspend`), else a compile error | any awaitable. An awaitable that reads the stop token as `std::execution` does (`get_stop_token(get_env(h.promise()))`) gets it, and any other is not cancelled |

### What happens underneath

| | Capy | A task type that adopts the proposal |
| --- | --- | --- |
| Frame allocator channel | one `thread_local memory_resource*`, written by every launcher, by `initial_suspend`'s `await_resume` of every task, and on every resumption by the `ContextAwaitable` machinery. Any other `resume()` must go through `safe_resume` | one parameter per call; the promise stores it (one pointer); no thread-local |
| Freeing a frame | resource pointer in a footer behind the frame | the same footer |
| Await-time environment | `await_context const*` passed to `await_suspend(h, env)`, stored in the child's promise | the promise's `get_env()`, as in `std::execution`; the stop token is typically an `inplace_stop_token` (one pointer) |
| Stopped | not a completion: a stop is a value (`error_code`); each level resumes and returns. The `early-quitter` example (Steve Gerbino) builds an exception-free stop as a separate coroutine type that hands its operations an extra "gate" coroutine frame, walks up to the topmost quitter without resuming the stopped bodies, and turns the stop back into a `canceled` value at the first non-quitter | a third completion: each level is resumed, sees the stop through `await_stopped()`, unwinds and completes as stopped, up to the first handler; no extra frame |
| Why Capy needs the gate | `await_suspend` gets `std::coroutine_handle<>`, which cannot reach a promise hook | no promise hook is reached through a handle. The leaf calls `resume()`, and the leaf's awaiter carries the stop. Only the language feature can resume the body and leave it without an exception |

Capy's own `early-quitter` example shows that exception-free stopping is wanted, and what a library pays for it: an
extra frame per level and a conversion back to a value. It never resumes a stopped body, so it is [the frame hook
(variant A)](#the-frame-hook-variant-a) built in a library. Resuming the body and leaving it without an exception is
what only the language feature can do.

[P2996]: https://wg21.link/p2996
[P3096]: https://wg21.link/p3096
[P3294]: https://wg21.link/p3294
[P4506R0]: https://isocpp.org/files/papers/P4506R0.pdf
[D4471R0]: https://isocpp.org/files/papers/D4471R0.html
