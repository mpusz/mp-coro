# Building and the prototype

Part of [Coroutine context and the stopped completion](README.md).

## Try it online

The examples of these documents run on Compiler Explorer, with the compiler `clang_coroutine_context` (listed as
"(experimental coroutine context)" in the group "Clang x86-64 (experimental forks)") and the library `mp-coro`, version
`feature-coroutine-context`. Both are built nightly from the GitHub branches.

- [1-context][ce-1-context] ([source](../../example/compiler-explorer/1-context.cpp)): [The caller's
  context](proposal.md#the-callers-context-stdcurrent_coroutine_context), every frame from the root's resource.
- [2-stopped][ce-2-stopped] ([source](../../example/compiler-explorer/2-stopped.cpp)): [The stopped
  completion](proposal.md#the-stopped-completion-await_stopped-and-return_stopped), a stop that unwinds two levels.
- [3-protocol][ce-3-protocol] ([source](../../example/compiler-explorer/3-protocol.cpp)): [both features without a
  library](proposal.md#example-the-protocol-without-a-library).
- [4-error-not-a-coroutine][ce-4-error-not-a-coroutine]
  ([source](../../example/compiler-explorer/4-error-not-a-coroutine.cpp)): a plain function that uses the default
  argument does not compile.
- [5-error-no-return-stopped][ce-5-error-no-return-stopped]
  ([source](../../example/compiler-explorer/5-error-no-return-stopped.cpp)): a promise without `return_stopped()` cannot
  await a task.
- [6-error-missing-context][ce-6-error-missing-context]
  ([source](../../example/compiler-explorer/6-error-missing-context.cpp)): a task coroutine without a `frame_context`
  parameter does not compile (`mp_coro` only).
- [7-stdexec][ce-7-stdexec] ([source](../../example/compiler-explorer/7-stdexec.cpp)): [a stop that crosses senders and
  coroutines](execution.md#a-stop-across-senders-and-coroutines). It uses stdexec 0.11.0 on Compiler Explorer.

Each example is also a test of `example/compiler-explorer/CMakeLists.txt`. A link embeds its source, so after a change
to an example `make_links.py` makes the links again.

## The prototype compiler

The two language features are implemented in Clang, branch
[`feature/coroutine-context`](https://github.com/mpusz/llvm-project/tree/feature/coroutine-context) of
`mpusz/llvm-project`. The note `clang/docs/CoroutineContextPrototype.md` there describes the prototype and lists 13
wording questions it raised (see [Open questions](proposal.md#open-questions)).

What the Clang prototype does (about 390 lines in Sema plus 33 of diagnostics, 50 in CodeGen, the rest is AST plumbing):

- **The builtin:** a new expression, rebuilt at every call site like `__builtin_source_location()`. Its uses are
  resolved when the enclosing function body ends, because only then is it known whether the function is a coroutine. It
  is diagnosed outside a coroutine, where the promise has no `context()`, and where `context()` does not convert to the
  parameter's type.
- **The stop check:** every `co_await` and `co_yield` expression whose awaiter may stop gets one more sub-expression,
  `await_stopped()`. The static "may stop" test looks for the member and evaluates a `static constexpr` one.
- **The stop path in CodeGen:** at the suspend point, a call of `return_stopped()`, then a branch through the cleanups
  to the final suspend point. This is the code `co_return` generates, without the handlers. It is emitted only for an
  await that may stop.
- **The diagnostics** for a missing or throwing `return_stopped()`, for an `await_stopped()` that is not convertible to
  `bool`, and for an awaiter of `initial_suspend()` or `final_suspend()` that may stop.
- **Tests:** Sema lit tests for both features, a CodeGen test of the stop path, and a PCH round trip that also checks
  the generated code of both.

Not done in the prototype: `stopped { }` blocks. A default argument whose own default argument is the builtin works, and
is tested for the library form, `current_coroutine_context(ctx = __builtin_current_coroutine_context())`. Deeper nesting
through user functions is not tested. A destructor that throws on the stop path is caught by an enclosing `catch`, and
the stop is lost (see [Open questions](proposal.md#open-questions), question 12).

## Building with the prototype

Build Clang from the `feature/coroutine-context` branch of `mpusz/llvm-project` (with `compiler-rt` for the sanitizers),
then point a Conan profile at it:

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

The configure step must report `MP_CORO_COROUTINE_LANGUAGE_RULES - Success`. Otherwise the examples that use the
features are not built. `conan create` builds only the library unless it gets `-c user.mp-coro.build:all=True`.

### Sanitizers

For AddressSanitizer and UndefinedBehaviorSanitizer, a second profile includes this one and adds
`-fsanitize=address,undefined` to `tools.build:cxxflags`, `exelinkflags` and `sharedlinkflags`. ASan found two
pre-existing lifetime bugs in `mp_coro`, fixed on `main` before this branch: `sync_await` returned a reference into the
frame it had just destroyed (`1827694`), and `make_task` and `when_all` kept a reference to a temporary awaitable in the
coroutine frame (`b4c7d6f`). On this branch it also found a stop source that `when_all` destroyed while its
`request_stop()` still ran (see [the stop token type](adopting.md#choices-left-to-the-task-type)).

## Files

- `src/include/mp-coro/task.h`, `frame_context.h`, `stop.h`, `inplace_stop_token.h`: the task, the caller context, the
  stopped completion, the stop token.
- `src/include/mp-coro/env.h`: `get_env`, `get_stop_token`, `never_stop_token`, `stop_callback_for_t` (C++26), until the
  standard library ships them. After that, they are the standard entities.
- `src/include/mp-coro/sync_await.h`, `when_all.h`, `when_any.h`, `spawn.h`: the algorithms.
- `src/include/mp-coro/bits/language_support.h`: the macros that select the language features or the emulation.
- `src/include/mp-coro/experimental/stdexec.h`: senders in a task, a task as a sender (needs stdexec).
- `example/coroutine_context.cpp`: a checked walk-through of the target form (needs the prototype).
- `example/stdexec_interop.cpp`: `mp_coro::task` and `std::execution` (needs the prototype and stdexec).
- `example/compiler-explorer/`: the Compiler Explorer examples, each built and checked as a test.
- `test/coroutine_context_test.cpp`: both features, in both modes.
- `test/inplace_stop_token_test.cpp`: the stop token.
- `test/stdexec_interop_test.cpp`: the groups, the pipeline environment, each library tool against its standard
  counterpart, and the cancellation point as a sender (needs stdexec).
- `bench/context_bench.cpp`, `bench/cancel_bench.cpp`, `bench/group_bench.cpp`, `bench/interface_bench.cpp`,
  `bench/halo_check.cpp`, `bench/logic_bench.cpp`: the measurements.
- `bench/rejected_variant_a/`: variant A, for comparison only.

[ce-1-context]: https://godbolt.org/z/EaYTYG9rd
[ce-2-stopped]: https://godbolt.org/z/7xc4bfE48
[ce-3-protocol]: https://godbolt.org/z/sxhxW37Gr
[ce-4-error-not-a-coroutine]: https://godbolt.org/z/4f7brxacW
[ce-5-error-no-return-stopped]: https://godbolt.org/z/enx6K6x7r
[ce-6-error-missing-context]: https://godbolt.org/z/sdPbnhefj
[ce-7-stdexec]: https://godbolt.org/z/zPre7cEGY
