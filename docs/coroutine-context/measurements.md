# Measurements

Part of [Coroutine context and the stopped completion](README.md).

`mp_coro` and the prototype, measured. The numbers back the performance statements against C++26.

## What is measured

The emulation throws on a stop, and neither the language rule nor `std::execution::task` does. So whatever the rule
gains over it does not come from avoiding an exception. What is to be measured, and where:

| Question | Benchmark |
| --- | --- |
| A stop through a chain: each level resumed and unwound (the rule) or destroyed from outside (`unhandled_stopped()`) | `cancel_bench`: the columns `mp_coro::task (language)` and `std::execution::task (stdexec)` |
| The price of cancellation support when no stop happens | `cancel_bench`, the times in parentheses (completed with a value); `context_bench` C |
| The allocator channel: `allocator_arg_t`, a thread-local, the caller context | `context_bench` A, and E for the frame sizes |
| A group: the native `when_all`/`when_any` or `std::execution`'s over `as_sender` | `group_bench` |
| Each `mp_coro` tool against its standard composition ([the table](mp-coro.md#the-librarys-tools-against-stdexecution)) | `interface_bench` |

The `allocator_arg_t` column of `context_bench` uses a task of this experiment, not `std::execution::task`.

## Results

One run on 2026-12-14, on a ThinkPad P1 Gen 8 (Intel Core Ultra 9 285H) on native Ubuntu 26.10, kernel 7.3, the
`performance` governor, turbo off, every benchmark pinned to P-core 2, on AC power. Each number below is the median of 5
runs, each run the best of 15 timed loops. The compiler is the prototype (`mpusz/llvm-project` `3d1ede1`, mp-coro
`d74d751`), Release, static `libstdc++`. Times are per chain at depths 1 and 64, unless stated otherwise.

**A stop through a chain** (`cancel_bench`). Each cell is the chain completed as stopped, and in parentheses the same
chain completed with a value:

| Depth | exception | `error_code` (Capy) | `std::execution::task` (stdexec) | `mp_coro::task` (language) |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 2203 ns (22.5 ns) | 31.3 ns (30.6 ns) | 103.6 ns (106.1 ns) | 24.5 ns (24.8 ns) |
| 64 | 64301 ns (1636 ns) | 1619 ns (1754 ns) | 2230 ns (2345 ns) | 1645 ns (1703 ns) |

A stop costs `mp_coro::task` what a completed value costs. At depth 64 that is about as much as an `error_code` returned
at every level. At depth 1 the `error_code` chain takes 31.3 ns against 24.5 ns, and `std::execution::task` about four
times as much, but that is mostly fixed cost, not the stop. `std::execution::task` runs under `sync_wait`, and its value
path costs the same. `mp_coro::task` runs under `run_inline`, which has no frame of its own. Per level beyond depth 1, a
stop costs about 26 ns in `mp_coro::task` and about 34 ns in `std::execution::task`. An exception costs about 90 times
as much as a stop in `mp_coro::task` at depth 1 and 39 times as much at depth 64.

On the happy path (`context_bench` C, ns per coroutine call, no stop requested, on the chain that allocates every frame
from the global heap), `co_await stop_if_requested` in every frame costs nothing measurable. At depth 64, 30.6 ns
without it, 30.6 ns with it, 30.7 ns with a live stop token.

**The allocator channel** (`context_bench` A, ns per coroutine call). The arena channels all allocate from the same bump
arena, and `allocator_arg_t` and the thread-local use the library task type of variant A (`basic_task` with an
allocator or thread-local policy):

| Depth | `mp_coro::task`, global heap | `mp_coro::task`, caller context | `allocator_arg_t` | thread-local |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 18.7 ns | 11.0 ns | 10.8 ns | 10.7 ns |
| 64 | 30.2 ns | 12.9 ns | 12.8 ns | 11.9 ns |

The caller context is as fast as `allocator_arg_t` and within about a nanosecond of a thread-local, and none of the
three touches the global heap. The frames of `mp_coro::task` (`context_bench` E) are 128 bytes, each with its 8-byte
resource footer.

For a group of 16 operations (`group_bench`), `when_all` takes 553 ns native and 1016 ns through `stdexec::when_all`
over `as_sender`. With `std::execution` alone it takes 479 ns, less than native, so the overhead is the `as_sender`
bridge. `when_any` takes 1486 ns native and 2256 ns through `exec::when_any`. The bridge costs about 29 ns per operation
for `when_all` and about 48 ns for `when_any`. For operations that do I/O that is noise. For fine-grained operations,
`when_all` takes 1.84 times as long and `when_any` 1.5 times.

**Each tool against its standard composition** (`interface_bench`, ns per operation):

| Tool | `mp_coro` | standard | standard / `mp_coro` |
| --- | ---: | ---: | ---: |
| stop token | 0.1 ns | 3.8 ns | n/a |
| `stopped_as_optional`, value | 12.1 ns | 39.2 ns | 3.2x |
| `stopped_as_optional`, stopped | 21.2 ns | 48.3 ns | 2.3x |
| sync root | 31.1 ns | 87.9 ns | 2.8x |
| created in `connect` | 91.4 ns | 96.7 ns | 1.06x |
| `spawn` | 15.6 ns | 62.5 ns | 4.0x |

The fine-grained tools take 2.3 to 4 times as long on the standard path. A task created in `connect` is within 6%,
because the allocation dominates. The compiler folds the native reads of the stop token into one. The 0.1 ns is the
task's own cost spread over 64 reads, so its row has no ratio. `read_env` costs about 4 ns per read.

## The emulation's cost

The `_emulated` benchmarks, built with the same prototype and the language rules switched off, against the language
build:

- A stop unwinds with an exception, and costs more than one. It takes 2543 ns against 24.5 ns at depth 1
  (`cancel_bench`), 81502 ns against 1645 ns at depth 64. That is 16 and 28 percent more than the exception column of
  `cancel_bench` in the same build (2190 ns and 63607 ns). `stopped_as_optional` of a stopped task takes 1193 ns against
  21.2 ns, and `when_any`, which stops the losers, 42079 ns against 1486 ns for 16 operations.
- Every other exception that leaves an `mp_coro::task` is rethrown once more at every level. The emulated
  `unhandled_exception()` rethrows it to tell its own `stop_unwind` from a user's exception. With the extra wrapper the
  emulation adds, that more than doubles the cost. The chain of `context_bench` B that throws at its leaf takes 4019 ns
  against 1951 ns at depth 1, and 108828 ns against 42986 ns at depth 64. The exception column of `cancel_bench`, whose
  task type has no emulation, takes the same in both builds.
- The frame sizes are identical, and the other paths are at most 6 percent slower (the global-heap and happy-path chains
  at depth 16 by 6 percent, `spawn` by 5 percent, `when_all` by 2.8 percent). The stop-token row, 0.1 against 0.2 ns, is
  below the resolution. Some rows at depth 1 are slightly faster in the emulated build.

## Variant A, compared in the compiler

The emulation of [variant A](alternatives.md#the-frame-hook-variant-a) is kept in `bench/rejected_variant_a/` only as a
column of the benchmarks. That column measures library code standing in for a compiler. To compare the speed of the two
designs, variant A is also implemented in Clang from the same base (branch `feature/coroutine-context-frame-hook` of
`mpusz/llvm-project` and of `mpusz/mp-coro`), so both can be measured against the same unmodified compiler.

Both prototypes, measured in the same setup as above, the same evening (variant A: `mpusz/llvm-project` `0e70c14`,
mp-coro `84ce9f8`):

| Depth 1 / 64 | Variant A (frame hook) | This proposal (`mp_coro::task`, language) |
| --- | ---: | ---: |
| a stop through the chain of `context_bench` B | 34.6 / 1859 ns | 36.8 / 1933 ns |
| a stop through the chain of `cancel_bench` | 22.3 / 1628 ns | 24.5 / 1645 ns |
| the same chain, completed with a value | 23.1 / 1634 ns | 24.8 / 1703 ns |
| `stop_if_requested` in every frame, no stop, per call | 18.2 / 29.3 ns | 18.6 / 30.6 ns |
| frame of one link, global heap | 120 bytes | 128 bytes |

Variant A is ahead in every row, by 1 to 10 percent. The rows, however, compare different task types from different
library commits (`variant_a::basic_task<int, default_new_policy>` with the native hook against `mp_coro::task`), and the
drift between the two builds is of the same size. The frame-hook branch's `mp_coro::task` (its stopped completion
emulated there, 112-byte frames) runs 28.7 ns per call at depth 64 without a stop check, and this branch's 30.6 ns.
Variant A's library emulation on this proposal's compiler (32.6 ns) beats native variant A (34.6 ns) at depth 1 of
`context_bench` B. Speed does not separate the two designs, so [the choice](alternatives.md#the-frame-hook-variant-a)
rests on what the user can do.

Variant A's hook adds 8 bytes to every frame. The language rules of this proposal add none. On this proposal's compiler
the frame of `mp_coro::task` is 128 bytes in both the language and the emulated build. It is 16 bytes larger than on the
frame-hook branch, whose frames also carry the hook's 8. This branch's library adds 24: the memory-resource pointer the
promise keeps, and the stop token with its bridge that the task's awaiter holds.
