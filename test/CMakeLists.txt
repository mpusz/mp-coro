# The MIT License (MIT)
#
# Copyright (c) 2026 Mateusz Pusz
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.


cmake_minimum_required(VERSION 3.10)

find_package(Threads REQUIRED)

add_executable(inplace_stop_token_test inplace_stop_token_test.cpp)
target_link_libraries(inplace_stop_token_test PRIVATE mp-coro::mp-coro Threads::Threads)
add_test(NAME inplace_stop_token_test COMMAND inplace_stop_token_test)

add_executable(coroutine_context_test coroutine_context_test.cpp)
target_link_libraries(coroutine_context_test PRIVATE mp-coro::mp-coro Threads::Threads)
add_test(NAME coroutine_context_test COMMAND coroutine_context_test)

# with a compiler that implements the language rules, the library's emulation of them is tested too
if(${projectPrefix}COROUTINE_LANGUAGE_RULES)
    add_executable(coroutine_context_test_emulated coroutine_context_test.cpp)
    target_link_libraries(coroutine_context_test_emulated PRIVATE mp-coro::mp-coro Threads::Threads)
    target_compile_definitions(
        coroutine_context_test_emulated PRIVATE MP_CORO_LANG_COROUTINE_CONTEXT=0 MP_CORO_LANG_AWAIT_STOPPED=0
    )
    add_test(NAME coroutine_context_test_emulated COMMAND coroutine_context_test_emulated)
endif()

# the library's `when_all` and `when_any` against std::execution's, when stdexec is available
find_package(stdexec CONFIG QUIET)
if(TARGET STDEXEC::stdexec)
    add_executable(stdexec_interop_test stdexec_interop_test.cpp)
    target_link_libraries(stdexec_interop_test PRIVATE mp-coro::mp-coro STDEXEC::stdexec Threads::Threads)
    add_test(NAME stdexec_interop_test COMMAND stdexec_interop_test)
endif()
