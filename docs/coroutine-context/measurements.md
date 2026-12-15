# Measurements

Part of [Coroutine context and the stopped completion](README.md).

The numbers behind the performance statements of the other pages, measured with `mp_coro` and the Clang prototype.

| Question | Benchmark |
| --- | --- |
| The same logic as coroutines and as senders: what a frame allocation costs, and how far its management gets | `logic_bench` |
| A stop through a chain: each level resumed and unwound (the stopped completion) or destroyed from outside (`unhandled_stopped()`) | `cancel_bench` |
| The price of cancellation support when no stop happens | `cancel_bench` (in parentheses), `context_bench` C |
| The frame allocator: the caller context, `allocator_arg_t`, a thread-local | `context_bench` A, and E for the frame sizes |
| `std::execution`'s groups over coroutines against a coroutine library's own | `group_bench` |
| The standard adaptors over a task against a coroutine library's own tools | `interface_bench` |

## Setup

A ThinkPad P1 Gen 8 (Intel Core Ultra 9 285H) on native Ubuntu 26.10, kernel 7.3, the `performance` governor, turbo
off, on AC power, every benchmark pinned to P-core 2. The compiler is the prototype (`mpusz/llvm-project` `3d1ede1`),
Release, static `libstdc++`, with stdexec 0.11.0. Each number is the median of 5 runs, each run the best of 15 timed
loops. The results below were measured on 2026-12-15, at mp-coro `cf8ac5c`; the rows "before a task was a sender"
at `d767b9f`, with the runs of the two interleaved. [Variant A, compared in the
compiler](#variant-a-compared-in-the-compiler) was measured on 2026-12-14, at mp-coro `d74d751`.

`std::execution::task` is measured without scheduler affinity, with `inline_scheduler` as its start scheduler, because
`mp_coro::task` has none: both resume where the awaited operation completes. Affinity is independent of the proposal.

## Results

### The same logic as coroutines and as senders

`logic_bench`: a tree of calls of depth D, in which every call makes two calls, the second with the result of the
first, and computes on the two results. Every version is written from templates on D with the same structure. The
senders are `level<D-1>(x) | let_value([](int a) { return level<D-1>(a ^ D) | then(mix); })`, started by a receiver on
the stack. The coroutines are `noinline`, except in the last column. Both task types allocate either from the global
heap or from the same bump arena, which `mp_coro::task` gets as the caller's context and `std::execution::task` through
`allocator_arg_t` with a `polymorphic_allocator`. ns per call, global-heap allocations per tree in parentheses,
2026-12-15:

| Depth (calls) | plain functions | senders | senders, type-erased | heap: `mp_coro::task` | heap: `std::execution::task` | arena: `mp_coro::task` | arena: `std::execution::task` | `mp_coro::task`, inlinable |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 (3) | 0.8 | 0.2 | 53.6 (2) | 18.2 (3) | 41.7 (3) | 10.1 | 35.2 | 5.7 |
| 4 (31) | 1.0 | 0.7 | 65.9 (30) | 19.6 (31) | 23.6 (31) | 10.8 | 15.4 | 6.9 |
| 8 (511) | 1.4 | 1.3 | 74.4 (510) | 20.3 (511) | 22.3 (511) | 12.9 | 15.2 | 8.3 |

- Senders whose whole pipeline the compiler sees cost what plain functions cost: the compiler folds them.
- Senders type-erased at every function (`exec::any_sender`), as a function compiled separately has to return
  them, allocate an operation state per call and take 54 to 74 ns per call.
- The arena saves both task types 6 to 9 ns per call against the global heap. The proposal changes how the arena reaches
  the frames, not what an allocation from it costs. With the same arena, `mp_coro::task` takes 10 to 13 ns per call, and
  `std::execution::task` about 15 ns in the trees of 31 calls or more. In the smallest tree its root, `sync_wait`, adds
  about 21 ns, shared by three calls.
- When the compiler sees the calls, the prototype elides every frame allocation of `mp_coro::task` (HALO) and a
  call takes 6 to 8 ns. What remains is the coroutine's resumption, which the compiler does not fold. HALO is an
  optimization Clang already had, not part of the proposal: unmodified Clang 22 elides the same frames, at 7 to 10 ns
  per call. Neither Clang elides a frame of `std::execution::task` (stdexec 0.11) in the same tree, with or without
  scheduler affinity. Whether a frame can be elided depends on how the task type is written, and we have not analysed
  what prevents it there.

With GCC 15 (the emulation; the same machine), the sender pipeline is not folded (4 to 5 ns), type-erased senders take
43 to 56 ns, `mp_coro::task` 23 to 25 ns from the heap and 15 to 18 ns from the arena, `std::execution::task` 27 to 46
ns and 24 to 37 ns, and GCC elides no frame: the inlinable coroutines allocate as the others do.

The caller's context takes the frame allocation off the global heap without any help from the optimizer, and HALO
removes it entirely where the compiler can see the calls. A coroutine then costs a few nanoseconds per call more than a
sender pipeline that is fully visible to the compiler, and several times less than one that is not.

### Cancellation, allocation, and the boundary with senders

**A stop through a chain** (`cancel_bench`, ns per chain). Each cell is the chain completed as stopped, and in
parentheses the same chain completed with a value:

| Depth | exception | `error_code` by hand | `unhandled_stopped()`, coroutine-only | `std::execution::task` (stdexec) | `mp_coro::task` (language) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 2312 (25.2) | 31.0 (30.2) | 25.0 (24.2) | 91.1 (93.2) | 25.7 (27.0) |
| 64 | 66587 (1647) | 1674 (1800) | 1700 (1713) | 1832 (1950) | 1759 (1810) |

The coroutine-only `unhandled_stopped()` is the task type of [variant A](alternatives.md#the-frame-hook-variant-a): a
stopped awaiter calls `unhandled_stopped()` of its parent's promise up to the root, and no coroutine is resumed. Its
numbers come from a later run of the same benchmark.

Every way but an exception stops a chain for what a completed value costs. Beyond depth 1 each costs 26 to 28 ns per
level, the cost of allocating, resuming and freeing a frame, whether the frame is resumed and unwinds itself
(`mp_coro::task`) or is destroyed from outside (`unhandled_stopped()`). The differences between the columns are those
of the task types, and the value paths show them too. An exception costs 90 times as much at depth 1 and 38 times at
depth 64. At depth 1 most of `std::execution::task`'s time is `sync_wait`, and its value path costs the same.

**The happy path** (`context_bench` C, ns per call at depth 64, no stop requested, every frame from the global heap):
32.4 without a cancellation point, 32.2 with `co_await stop_if_requested` in every frame, 32.3 with a live stop token.

**The frame allocator** (`context_bench` A, ns per call). The three channels allocate from the same bump arena.
`allocator_arg_t` and the thread-local use the task type of variant A with an allocator or thread-local policy:

| Depth | `mp_coro::task`, global heap | `mp_coro::task`, caller context | `allocator_arg_t` | thread-local |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 20.4 | 10.7 | 9.6 | 10.1 |
| 64 | 32.4 | 12.9 | 11.8 | 11.6 |

The caller context is about a nanosecond, or 10 percent, slower than the other two, and none of the three touches the
global heap. The columns are not the same task type: the caller context is measured on `mp_coro::task`, and
`allocator_arg_t` and the thread-local on the task type of variant A, so part of that nanosecond is the difference
between the task types. A frame of `mp_coro::task` (`context_bench` E) is 136 bytes, with an 8-byte resource footer.

**Groups** (`group_bench`, ns per group of n operations, inside an `mp_coro::task`):

| `when_all` | n = 2 | n = 4 | n = 16 |
| --- | ---: | ---: | ---: |
| native, before a task was a sender | 86.1 | 140.5 | 578.6 |
| native | 64.4 | 111.5 | 377.7 |
| `stdexec::when_all` over a generic bridge (a frame per task) | 135.8 | 257.4 | 1043.6 |
| `stdexec::when_all` over tasks that are senders | 58.2 | 101.0 | 388.3 |
| the same, with `mp_coro`'s own stop token type | 107.3 | 196.4 | 809.7 |
| `stdexec::when_all` rewritten to the native group by the task's domain | 67.1 | 104.5 | 401.9 |
| `stdexec::when_all` of `std::execution::task`s under `sync_wait` | 109.4 | 156.3 | 423.7 |

| `when_any` (n - 1 operations stopped by the winner) | n = 2 | n = 4 | n = 16 |
| --- | ---: | ---: | ---: |
| native, before a task was a sender | 161.1 | 336.3 | 1510.1 |
| native | 151.6 | 303.7 | 1309.0 |
| `exec::when_any` over a generic bridge | 255.1 | 556.4 | 2381.2 |
| `exec::when_any` over tasks that are senders | 144.0 | 299.2 | 1240.0 |

A task that is a sender and shares the stop token type of `std::execution` makes the standard groups as fast as the
native ones. With a token type of its own every operation forwards the stop through one more stop source, and much of
the cost of the bridge comes back. The rows "before a task was a sender" and "over a generic bridge" are earlier designs
of `mp_coro`, kept to show what each recommendation of [Stage 2](adopting.md#stage-2-coroutines-with-senders) saves.
They are not baselines of C++26: `std::execution::task` is a sender already.

**The standard adaptors over a task** (`interface_bench`, ns per operation, the task a sender):

| Tool | `mp_coro` | standard | standard / `mp_coro` |
| --- | ---: | ---: | ---: |
| read the stop token | 0.2 | 3.7 | n/a |
| `stopped_as_optional`, value | 12.6 | 18.4 | 1.5x |
| `stopped_as_optional`, stopped | 22.4 | 28.3 | 1.3x |
| a synchronous root | 26.3 | 74.3 | 2.8x |
| a task created in `connect` | 79.3 | 81.0 | 1.0x |
| `spawn` | 18.6 | 32.2 | 1.7x |

Through the generic bridge the same standard compositions took 39.4, 48.4, 88.4, 97.0 and 62.9 ns. The synchronous root
and `spawn` still differ because `sync_wait` runs a `run_loop` and `spawn` needs an async scope. The compiler folds the
native reads of the stop token into one, so that row has no ratio.

## Without the language features

The `_emulated` benchmarks are built with the same prototype and the language features switched off. They show what a
library pays for the semantics of the stopped completion, a body that leaves its scopes itself, without the features
(see [Without the language features](adopting.md#without-the-language-features-what-a-library-pays)). A library that
destroys a stopped coroutine from outside, as `std::execution::task` does, pays none of this: see the
`unhandled_stopped()` columns of `cancel_bench` above. Each comparison below is between the language and the emulated
build of a later run, so its numbers for the language build differ slightly from the tables above.

- A stop is an exception. It takes 2676 ns against 26.1 ns at depth 1 (`cancel_bench`), and 86008 ns against 1775 ns at
  depth 64: 103 and 48 times as long. That is 15 and 27 percent more than a plain exception through the same chain.
  `stopped_as_optional` of a stopped task takes 1257 ns against 22.4 ns. `when_any` of 16 operations, which stops the
  losers, takes 21105 ns against 1312 ns.
- Every other exception costs twice as much. The emulated `unhandled_exception()` rethrows it to tell its own stop
  from a user's exception. The chain of `context_bench` B that throws at its leaf takes 4219 ns against 2084 ns at depth
  1, and 114099 ns against 46002 ns at depth 64.
- The other paths are within 7 percent, some of them faster in the emulated build, and the frame sizes are the
  same. A chain completed with a value takes 28.9 ns against 27.1 ns at depth 1 and 1841 ns against 1834 ns at depth
  64; `when_all` of 16 takes 396.9 ns against 377.0 ns.

## Variant A, compared in the compiler

[Variant A](alternatives.md#the-frame-hook-variant-a) is also implemented in Clang from the same base (branch
`feature/coroutine-context-frame-hook` of `mpusz/llvm-project` `0e70c14` and of `mpusz/mp-coro` `84ce9f8`), so both
prototypes branch from the same Clang commit:

| Depth 1 / 64 | Variant A (frame hook) | This proposal (`mp_coro::task`, language) |
| --- | ---: | ---: |
| a stop through the chain of `context_bench` B | 34.6 / 1859 ns | 36.8 / 1933 ns |
| a stop through the chain of `cancel_bench` | 22.3 / 1628 ns | 24.5 / 1645 ns |
| the same chain, completed with a value | 23.1 / 1634 ns | 24.8 / 1703 ns |
| `stop_if_requested` in every frame, no stop, per call | 18.2 / 29.3 ns | 18.6 / 30.6 ns |
| frame of one link, global heap | 120 bytes | 128 bytes |

Variant A is ahead in every row, by 1 to 10 percent. But the rows compare different task types from different library
commits, and the drift between the two builds is of the same size: the frame-hook branch's own `mp_coro::task` runs 28.7
ns per call at depth 64 without a stop check, and this branch's 30.6 ns. Speed does not separate the two designs, so
[the choice](alternatives.md#the-frame-hook-variant-a) rests on what the user can do. The frame sizes in the table
compare two task types that store different members, which is why variant A's frame is smaller although its hook adds 8
bytes to every frame. At `cf8ac5c` the frame of `mp_coro::task` is 136 bytes: 8 more for the pointer to the operation
state (see [Stage 2](adopting.md#make-the-task-a-sender-with-no-frame-of-its-own)). The language features of this
proposal add none: the frame of `mp_coro::task` is the same size in the language and the emulated build.