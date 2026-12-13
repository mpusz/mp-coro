# Measurements

Part of [Coroutine context and the stopped completion](README.md). Label: Prototype.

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

The `allocator_arg_t` column of `context_bench` uses a task of this experiment, not `std::execution::task`. Until the
results are in, nothing here claims a speedup.

## Results

TODO(results): filled in from the run on a quiet machine.

First numbers, from one round on an unquiet machine (WSL):

- **The standard path for a group.** It costs about 18 ns per operation: `group_bench`, 16 operations, 330 ns native
  against 616 ns through `stdexec::when_all`. For operations that do I/O, that difference is noise. For a group of
  fine-grained operations it is about twice the time.
- **The standard path for each tool.** The first run of `bench/interface_bench.cpp`, on the same machine, with the
  prototype, shows that the standard path takes 2 to 3.5 times as long for the fine-grained rows (`stopped_as_optional`
  of a value 10 ns against 34 ns, the sync root 24 ns against 69 ns, `spawn` 16 ns against 46 ns), and is within 10% for
  a task created in `connect` (71 ns against 76 ns), where the allocation dominates. Reading the stop token costs about
  3 ns through `read_env`, and the native read folds away entirely.

## The emulation's cost

TODO(results): the cost of the emulation, from the `_emulated` benchmarks.

## Variant A, compared in the compiler

The emulation of [variant A](alternatives.md#the-frame-hook-variant-a) is kept in `bench/rejected_variant_a/` only as a
column of the benchmarks. That column measures library code standing in for a compiler. To compare the speed of the two
designs, variant A is also implemented in Clang from the same base (branch `feature/coroutine-context-frame-hook` of
`mpusz/llvm-project` and of `mpusz/mp-coro`), so both can be measured against the same unmodified compiler.
