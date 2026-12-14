# The `mp_coro` library

Part of [Coroutine context and the stopped completion](README.md). Label: `mp_coro` only.

This file describes choices of this library and of the experiment (`mp_coro::task`, its algorithms, the bridge to
stdexec, the emulation). None of it is proposed.

## The task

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
`mp_coro::current_coroutine_context()` in place of `std::current_coroutine_context()`. Like
`std::source_location::current()` as implementations write it, the library's function is an ordinary function whose own
default argument is the compiler's builtin (`__builtin_current_coroutine_context()` in the prototype). The compiler
evaluates that default argument at the outermost call site.

The example is `mp_coro` code. What comes from the proposed rules is in [Rule
1](proposal.md#rule-1-stdcurrent_coroutine_context) and [Rule 2](proposal.md#rule-2-await_stopped-and-return_stopped).
What comes from `mp_coro::task`:

- **One template parameter.** `mp_coro::task<T>` has neither the allocator nor the stop token nor an environment in its
  type. The allocator travels as a call parameter, the stop token through the await.
- **A missing context does not compile.** A `task` coroutine without a `frame_context` parameter is ill-formed (the
  library's promise constructor says so in a `static_assert`), so a context cannot be dropped by accident halfway down a
  chain. `frame_context{}` means `operator new`.
- **The names** `stop_if_requested`, `stopped_as_optional`, `sync_await` and the token type are the library's.

[Run it on Compiler Explorer][ce-6-error-missing-context]
([source](../../example/compiler-explorer/6-error-missing-context.cpp)). A task coroutine declared without a
`frame_context` parameter does not compile. This is the library's `static_assert`, not a language rule. The compiler
reports ``static assertion failed due to requirement 'detail::has_frame_context<int>': a coroutine of this task type
needs a `frame_context` parameter, e.g. `frame_context ctx = current_coroutine_context()` ``.

For `mp_coro::task`, [what a coroutine framework adds](proposal.md#what-a-coroutine-framework-adds) is the whole change
of `task.h` without the emulation: two base classes (`frame_context_promise` and `detail::stop_promise`), the
constructor, which requires a `frame_context` among the parameters, an `await_suspend` that is now a template and hands
the token on in three lines, and a one-line `await_stopped()` (`git diff main -- src/include/mp-coro/task.h`).
`make_task` takes a `frame_context` (a default argument with the language rule). The rest of the branch is new library
code (the stop token types until the standard library ships them, the leaves and adaptors, the group semantics of
`when_all` and `when_any`). A user's coroutine changes by one parameter in its declaration, and its call sites do not
change.

The stop part of the promise (`detail::stop_promise`) is not proposed. It is a stop token, a flag and `get_env()`. The
standard part is the protocol (`get_env`, `return_stopped()`, `await_stopped()`), and each framework stores the token of
its own type. It stays in `detail`.

## Algorithms

They show what the rules allow a library to write. None of them is proposed.

- **`sync_await(a, token = {})`** returns `T` when `a` cannot complete as stopped and an optional when it may, with or
  without a token. An awaitable may complete as stopped when `may_stop<A>` holds, that is when its awaiter declares an
  `await_stopped()` that is not a `static constexpr` `false` (see [Rule
  2](proposal.md#rule-2-await_stopped-and-return_stopped)). The optional is `stopped_optional<T>`: `std::optional<T>`,
  with `std::monostate` for `void` and `std::reference_wrapper` for a reference. It is empty whether the stop was
  requested through `token` or an awaited operation decided to stop by itself. `std::this_thread::sync_wait` returns an
  optional for the same reason.
- **`when_all(a...)`** owns an `inplace_stop_source` for its operations and forwards the awaiting coroutine's stop
  request to it. An operation that fails or completes as stopped asks the others to stop. The group completes with the
  exception that arrived first if any operation failed, otherwise as stopped if any stopped, otherwise with the values.
  These are the semantics of `std::execution::when_all`. A group may stop only if one of its operations may.
- **`when_any(a...)`**: the first operation to complete, with a value, an exception or as stopped, decides the result,
  and the others are asked to stop. The group completes when all of them did. It completes as stopped if the awaiting
  coroutine requested a stop and one of the operations may stop. These are the semantics of stdexec's `exec::when_any`
  with one difference. `exec::when_any` completes as stopped on any stop request from the awaiting side, even when no
  operation can stop. If the stop was requested before it started, it does not start the operations at all.
- **`spawn(a)`**: an operation that completes as stopped has nothing to report. An exception still terminates.
- **Leaves and adaptors** (`mp-coro/stop.h`): `stop_if_requested` (a cancellation point), `until_stopped` (suspends
  until a stop is requested, a stand-in for pending I/O), `co_await get_stop_token` (a convenience of this library,
  written `co_await read_env(get_stop_token)` in `std::execution::task`), `stopped_as_optional(a)` (handles the stop of
  one await and can be awaited in a coroutine whose promise has no `return_stopped()`), and the concept `may_stop<A>`.

## Meeting other coroutine types

An awaiter written for `std::execution::task` gets the stop token of a `mp_coro::task`, and a `mp_coro::task` gets the
stop token of any coroutine whose promise provides an environment. A token of another type is forwarded (see [The stop
token](#the-stop-token)). With a standard library that ships them, `mp-coro/env.h` only names the `std::` entities, so
no call is ambiguous.

What `mp_coro::task` adds to each row of [Meeting a coroutine type that adopts
nothing](proposal.md#meeting-a-coroutine-type-that-adopts-nothing), and where the row is tested:

| Case | In `mp_coro` | Tested in |
| --- | --- | --- |
| An old coroutine creates a new one | `f(x, frame_context{})` for `operator new`, or `frame_context{&r}` | `example/stdexec_interop.cpp` (`std_task_awaiting_task`) |
| An old coroutine awaits an awaiter that cannot stop | | |
| An old coroutine awaits an awaiter that may stop | it awaits `stopped_as_optional(t)`, which cannot stop, or, if its promise has `unhandled_stopped()`, the task's sender: `co_await as_sender(t)`. In the emulation a run-time error instead: `await_resume()` throws `operation_stopped` | `test/coroutine_context_test.cpp`, `example/stdexec_interop.cpp` |
| An old coroutine whose promise has `get_env()` awaits a new one | the task takes it: an `inplace_stop_token` as is, another token type (`std::stop_token`, stdexec's) through a forwarding `inplace_stop_source` | `a_task_reads_the_stop_token_of_another_coroutine_type` |
| An old coroutine without `get_env()` awaits a new one | | |
| A new coroutine awaits an old awaitable | | `example/stdexec_interop.cpp` (`task_awaiting_std_task`) |
| A new coroutine awaits an awaitable that reads the environment | the task answers its stop token and the allocator of its frame | `a_standard_awaiter_reads_the_stop_token_of_a_task` |
| A new coroutine awaits an old awaitable that a stop cannot reach | a requested stop takes effect at the task's next cancellation point | |
| A new coroutine creates a coroutine of an old type | for example `allocator_arg_t` with an allocator built from `context()`'s resource | |
| An old awaitable reports a cancellation in its own way (an `error_code`, an exception) | | |

## The bridge to stdexec

This section shows how this library uses the interfaces of [Integration with `std::execution`](execution.md) with
stdexec.

- **The new branch of `as_awaitable`, emulated.** `mp_coro` cannot change stdexec's `as_awaitable`, so
  `experimental::sender_awaiter`, reached through the promise's `await_transform`, implements both proposed points: it
  resumes on `set_stopped()` and reports it through `await_stopped()`, and it has a `static constexpr` `await_stopped()`
  for a sender that cannot stop. The library's `await_transform` wraps every sender in `experimental::sender_awaiter`,
  also one that defines its own `as_awaitable` member (`stdexec::task` does). So in `mp_coro` every sender awaited in a
  task gets the new branch, which is what the updated semantic requirements of `as_awaitable` would ask of the standard
  senders.
- **What the task's environment answers.** `get_stop_token` answers with the task's token, `get_allocator` with the
  allocator the task's frame came from (a `std::pmr::polymorphic_allocator` over the `frame_context`'s resource), so the
  senders a task awaits, and the tasks they create, allocate from the same memory. `std::execution::task` answers
  `get_allocator` with the receiver's allocator converted to its `allocator_type` instead (a default-constructed one if
  the receiver's allocator does not convert). The two agree when the task is created in `connect`. They differ for a
  task created first with an arena and then connected to a pipeline with another allocator. Its senders get the
  pipeline's allocator (if it converts) in `std::execution` and the arena in `mp_coro`. The standard's choice lets
  whoever starts the work decide the memory. This library's choice keeps the allocations of a chain in the memory its
  frames come from.
- **A task as a sender** (`as_sender(t)`). Its operation owns an `inplace_stop_source` and forwards the receiver's stop
  request to it. Every completion (value, `std::exception_ptr`, stopped) reaches the operation through the task's
  `final_suspend`, which transfers to a small completion frame: one extra coroutine frame per operation.
- **A task created in `connect`** (`as_sender([x](frame_context c) { return f(x, c); })`), from the receiver's
  `get_allocator`: a `std::pmr::polymorphic_allocator` gives its resource, `std::allocator` (or no allocator) `operator
  new`, and any other allocator a `memory_resource` adapter over it (`counted_allocator_resource`), which lives as long
  as anything it allocated. The completion frame comes from the same memory. A coroutine that the task creates with this
  context may outlive the operation (`a_frame_may_outlive_the_operation_that_allocated_it`). Ian Petersen's draft
  D4471R0, as we read it, also allocates at `connect`, but only for functions returning `std::execution::function`,
  which are not promise-based coroutines.
- **The cancellation point as a sender** (`experimental::stop_point`). In `start()` it reads `get_stop_token` from the
  receiver's environment and completes with `set_stopped()` if a stop was requested, `set_value()` otherwise. In a
  pipeline it stops what follows. Awaited in an `mp_coro::task`, it unwinds the task. Awaited in stdexec's
  `std::execution::task` (which has not adopted the proposal), it calls `unhandled_stopped()`, as any stopped sender
  does there (`stop_point_stops_only_after_a_request`).
- **stdexec's own queries.** stdexec 0.11 has its own `get_stop_token` and `get_allocator` tags, and the task's
  environment answers them too. The task also reads the stop token of a coroutine whose environment answers only
  stdexec's tags (`exec::task`'s), so that each library's coroutines and awaiters work with the other's. With a standard
  library that ships `std::execution`, these are the same tags.

`example/stdexec_interop.cpp` builds with stdexec 0.11.0 from ConanCenter (`-o "&:with_stdexec=True"`), with a Conan
profile for the prototype (see [Building with the prototype](building.md#building-with-the-prototype)). It shows a stop
traveling through both kinds of task side by side, senders awaited in a task, and the two task types awaiting each
other. It also shows `stdexec::when_all` stopping a task when the task's sibling fails: the task is suspended on this
thread, and the stop comes from another one. Last, it shows a pipeline whose allocator and stop token a task takes and
passes on. Every frame comes from the pipeline's arena, and the pipeline's stop reaches a sender that is written only
against `std::execution` and awaited inside the task. `test/stdexec_interop_test.cpp` checks the same: the frames
counted in the pipeline's resource, an allocator that is not polymorphic, the stop from another thread, and a coroutine
type with no stop hook awaiting a sender that cannot stop. It also counts the frames of a task created in `connect` by
`as_sender(factory)`.

### Open question: native groups or `std::execution`'s

`mp_coro::when_all` and `mp_coro::when_any` are native algorithms: the operations are coroutines, and the group needs no
sender adaptor. The alternative is to drop them and use `std::execution`'s (`stdexec::when_all(as_sender(a),
as_sender(b))`), at the price of one adaptor frame per operation and the receiver machinery.
`test/stdexec_interop_test.cpp` checks that both give the same results in the same scenarios (values, a failure, a stop
from inside, a stop from another thread, and the two kinds mixed), and `bench/group_bench.cpp` measures the price (see
[Measurements](measurements.md)).

## The library's tools against `std::execution`

This section says which of `mp_coro`'s tools the standard already has, and what a user gets by taking the standard one
instead: the same behavior or not, and what the adaptation costs. The tools that are proposed are listed in [Library
support](proposal.md#library-support).

**Already in the standard: not proposed.** Each standard counterpart works on senders, so an `mp_coro::task` is adapted
with `as_sender` first.

| `mp_coro` | The standard counterpart | Behavior | Tested in |
| --- | --- | --- | --- |
| `when_all(a...)` | `when_all(as_sender(a)...)` | the same: values, the first error, stopped, a stop from inside and from another thread | `when_all_*` |
| `co_await get_stop_token` | `co_await read_env(get_stop_token)` | the same token | `read_env_gives_the_same_stop_token` |
| `stopped_as_optional(a)` | `stopped_as_optional(as_sender(a))` | the same for a value. For `void` the standard one is ill-formed ([exec.stopped.opt] requires a value type), and `mp_coro`'s gives `optional<monostate>` | `std_stopped_as_optional_gives_the_same_result` |
| `sync_await(a, token)` | `this_thread::sync_wait(write_env(as_sender(a), prop{get_stop_token, token}))` | the same completions: a value, a rethrown exception, stopped as an empty `optional`. The standard result is always `optional<tuple<T>>`; `mp_coro`'s is `T`, or `optional<T>` only when the operation may stop | `sync_wait_gives_the_same_result` |
| `spawn(a)` | `spawn(as_sender(a) \| upon_error(terminating), scope.get_token())` | different. The standard one needs an async scope that someone joins, gives the operation the scope's stop token (`counting_scope`), and rejects at compile time a sender that may complete with an error. `mp_coro`'s has no scope and no stop token, and terminates on an exception at run time. With `upon_error` and a `noexcept` callable that calls `std::terminate`, the completions behave the same. A callable that is not `noexcept` adds `set_error_t(exception_ptr)` back, and `spawn` rejects the sender | `std_spawn_with_a_scope_behaves_the_same` |
| `as_sender(factory)` | `read_env(get_allocator) \| let_value([](auto a) { return as_sender(f(context_from(a))); })` | the same for a `polymorphic_allocator`: the task is created when the pipeline runs, its frames from the pipeline's memory. For another allocator the composition must also own the adapting resource | `let_value_creates_the_task_from_the_pipeline_allocator` |
| `when_any(a...)` | none in C++26 (stdexec has `exec::when_any`) | close to stdexec's. `exec::when_any` may always complete as stopped and does so on any stop request from the awaiting side, even when no operation can stop | `when_any_*` |
| `inplace_stop_token` | `std::inplace_stop_token` | the same. `mp_coro` uses the standard one when the library ships it | `inplace_stop_token_test` |

All the tests are in `test/stdexec_interop_test.cpp`, except the last.

**What the standard path costs.** A standard adaptor takes a sender. A task becomes one through `as_sender` (or, with
the proposed change to `connect`, through `connect-awaitable`). Each of them puts one more coroutine frame and a
receiver between the task and the adaptor, and `as_awaitable` resumes the awaiting coroutine from inside `start()`
rather than by symmetric transfer. `bench/interface_bench.cpp` measures each row of the table. The first numbers are in
[Measurements](measurements.md#results).

**`mp_coro` only, not proposed:** `until_stopped` (a stand-in for pending I/O in tests and examples), the answers to
stdexec's own query tags, and the native groups themselves (see [Open question: native groups or
`std::execution`'s](#open-question-native-groups-or-stdexecutions)).

## The stop token

The proposal works with any stop token the awaiting coroutine's environment answers. This section describes the one
`mp_coro::task` stores.

The stop token is `inplace_stop_token` ([stoptoken.inplace], C++26). A token is one pointer to the nearest
`inplace_stop_source`, which is the root's or that of a group in between. A stop callback is an intrusive list node
inside the object that registers it (a leaf, a group or a sender operation). So, within a chain of `mp_coro` coroutines,
neither a request nor a registration allocates, and copying a token touches no reference count. A token of another type
(a `std::stop_token`, or stdexec's own `inplace_stop_token`) is forwarded to an `inplace_stop_source` that the awaiter
allocates. `std::stop_token` would allocate the shared state in `std::stop_source` and pay an atomic increment and
decrement for every copy. libstdc++ 15 and 16 and libc++ 23 do not ship `std::inplace_stop_token` yet, so
`mp-coro/inplace_stop_token.h` implements it (the standard types are used when `__cpp_lib_senders` is defined).
`test/inplace_stop_token_test.cpp` checks the implementation, and the test was also run under ThreadSanitizer.

A stop callback may complete an operation on the thread that requested the stop, inside `request_stop()`. Whoever owns
the stop source must not let that completion destroy the stop source while `request_stop()` still runs: `when_all`
counts its forwarding of the parent's stop request as one more pending operation, and `as_sender` delivers its
completion only after `request_stop()` returned. AddressSanitizer found the first of these two cases in this branch's
own code.

## Without compiler support: the emulation

This section describes how the library runs today, and it is not part of the proposal.

The library builds on any C++23 compiler. Two macros, from `mp-coro/bits/language_support.h`, select the language rules
or the emulation: `MP_CORO_LANG_COROUTINE_CONTEXT` and `MP_CORO_LANG_AWAIT_STOPPED`. Both default to whether the
compiler has `__builtin_current_coroutine_context`. `-D...=0` forces the emulation, and forcing `1` without the compiler
support is an error. Every piece of the emulation is under `#if !MP_CORO_LANG_...` (or in the `#else` of `#if
MP_CORO_LANG_...`) and marked `WORKAROUND(no compiler support)`, so removing it is a search.

The examples that use the rules show only the target form and are built only with the prototype (`concepts`, `generator`
and `when_all` build everywhere). The test (`test/coroutine_context_test.cpp`) is built in both modes. With the
prototype it is also built as `coroutine_context_test_emulated`, so both paths are checked on the same compiler. The
exception is the case in the last row of the table below, which the prototype rejects at compile time. The benchmarks,
except `halo_check`, likewise have `_emulated` twins.

| Language rule | Emulation | What is lost |
| --- | --- | --- |
| `std::current_coroutine_context()` in a default argument | `f(x, co_await mp_coro::current_context)` at every call | clean call sites; a plain function that drops the context compiles (a task coroutine without the parameter still does not) |
| the check of `await_stopped()` after every resumption | the promise's `await_transform` wraps every awaiter that may stop, and the wrapper's `await_resume()` does the check | only awaits that go through the library's promises are checked |
| `return_stopped()`, then leaving the body | the wrapper calls `return_stopped()` and throws `stop_unwind`; the promise's `unhandled_exception()` recognizes it by its type | an exception per level; a `catch (...)` in the body is entered (the coroutine still completes as stopped, unless the body then throws, and then that exception is reported) |
| ill-formed without `return_stopped()` | in a coroutine whose promise does not check `await_stopped()`, a task's `await_resume()` throws `operation_stopped` | the compile error |

The cost of the emulation is to be measured (see [Measurements](measurements.md#the-emulations-cost)).

[ce-6-error-missing-context]: https://godbolt.org/z/sdPbnhefj
