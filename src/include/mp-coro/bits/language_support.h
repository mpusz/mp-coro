// The MIT License (MIT)
//
// Copyright (c) 2026 Mateusz Pusz
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#pragma once

// EXPERIMENT: which of the two proposed coroutine language rules the compiler implements (docs/coroutine-context.md).
//
//   MP_CORO_LANG_COROUTINE_CONTEXT  `std::current_coroutine_context()`: in a default argument, the calling
//                                   coroutine's `promise.context()`. Prototype spelling:
//                                   `__builtin_current_coroutine_context()`.
//   MP_CORO_LANG_AWAIT_STOPPED      an awaiter may declare `bool await_stopped()`; on true the coroutine's promise gets
//                                   `return_stopped()` and the coroutine leaves every scope (no handler sees it). A
//                                   coroutine whose promise has no `return_stopped()` cannot await such an awaiter.
//
// Both default to 1 with the Clang prototype (mpusz/llvm-project, branch `feature/coroutine-context`) and to 0
// elsewhere; either can be forced with `-D...=0` (or `=1`). With 0, the library emulates the rule: every such piece of
// code is marked `WORKAROUND(no compiler support)` and compiled only under `#if !MP_CORO_LANG_...`. The emulation
// exists for unit tests and measurements on today's compilers; the examples and the documentation show the language
// version.

#if defined(__has_builtin)
#if __has_builtin(__builtin_current_coroutine_context)
#define MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE 1
#endif
#endif
#ifndef MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE
#define MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE 0
#endif

#ifndef MP_CORO_LANG_COROUTINE_CONTEXT
#define MP_CORO_LANG_COROUTINE_CONTEXT MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE
#endif

#ifndef MP_CORO_LANG_AWAIT_STOPPED
#define MP_CORO_LANG_AWAIT_STOPPED MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE
#endif

#if MP_CORO_LANG_COROUTINE_CONTEXT && !MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE
#error "MP_CORO_LANG_COROUTINE_CONTEXT=1 needs a compiler that implements `std::current_coroutine_context()`"
#endif
#if MP_CORO_LANG_AWAIT_STOPPED && !MP_CORO_DETAIL_HAS_COROUTINE_CONTEXT_PROTOTYPE
#error "MP_CORO_LANG_AWAIT_STOPPED=1 needs a compiler that implements `await_stopped()`"
#endif
