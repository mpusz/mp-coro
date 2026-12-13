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

# The Compiler Explorer examples of docs/coroutine-context/. Each runs as a test here, so a link in the documents
# never shows code that does not behave as described. A link embeds its source: after changing an example, make the
# links again with make_links.py.

# an example that runs, and what its output must contain
function(add_ce_example name expected)
    add_executable(ce-${name} ${name}.cpp)
    target_link_libraries(ce-${name} PRIVATE ${ARGN})
    add_test(NAME ce-${name} COMMAND ce-${name})
    set_tests_properties(ce-${name} PROPERTIES PASS_REGULAR_EXPRESSION "${expected}")
endfunction()

# an example that must not compile, and the diagnostic it must give
function(add_ce_compile_error name expected)
    add_library(ce-${name} OBJECT EXCLUDE_FROM_ALL ${name}.cpp)
    target_link_libraries(ce-${name} PRIVATE mp-coro::mp-coro)
    add_test(NAME ce-${name} COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target ce-${name} --config $<CONFIG>)
    set_tests_properties(ce-${name} PROPERTIES PASS_REGULAR_EXPRESSION "${expected}")
endfunction()

add_ce_example(1-context "result 48, frames from the arena: 7" mp-coro::mp-coro)
add_ce_example(2-stopped "~leaf\n  ~middle\n  -> stopped\n.*using a fallback\n  ~top\n  -> -1" mp-coro::mp-coro)
set_tests_properties(ce-2-stopped PROPERTIES FAIL_REGULAR_EXPRESSION "catch \\(\\.\\.\\.\\)")
add_ce_example(3-protocol "leaf runs in context 'root'\n  ~leaf\n  ~parent\nparent completed as stopped")

add_ce_compile_error(4-error-not-a-coroutine "used in 'wrapper', which is not a coroutine")
add_ce_compile_error(5-error-no-return-stopped "does not declare the member 'return_stopped\\(\\)'")
add_ce_compile_error(6-error-missing-context "needs a .frame_context. parameter")

if(TARGET STDEXEC::stdexec)
    add_ce_example(
        7-stdexec "~leaf\n  ~parent\n  -> stopped\n.*~s_leaf\n  ~s_parent\n  -> stopped" mp-coro::mp-coro
        STDEXEC::stdexec
    )
endif()
