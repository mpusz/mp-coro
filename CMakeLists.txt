# The MIT License (MIT)
#
# Copyright (c) 2018 Mateusz Pusz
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

cmake_minimum_required(VERSION 3.15)
project(mp-coro-dev
    LANGUAGES CXX
)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

# build, test and measure in the standard mode (-std=c++23), not with GNU extensions (-std=gnu++23)
set(CMAKE_CXX_EXTENSIONS OFF)

set(projectPrefix MP_CORO_)

# make sure that the file is being used as an entry point
include(modern_project_structure)
ensure_entry_point()

# use ccache if available
include(ccache)
enable_ccache(BASE_DIR ${PROJECT_SOURCE_DIR})

# set restrictive compilation warnings
include(warnings)
set_warnings()

# does the compiler implement the proposed coroutine rules (the Clang prototype, docs/coroutine-context/proposal.md)?
include(CheckCXXSourceCompiles)
check_cxx_source_compiles(
    "#if !__has_builtin(__builtin_current_coroutine_context)\n#error\n#endif\nint main() {}"
    ${projectPrefix}COROUTINE_LANGUAGE_RULES
)

# add project code
add_subdirectory(src)

# the examples are tests too
enable_testing()

# add usage example
add_subdirectory(example)

# add micro-benchmarks
add_subdirectory(bench)

# add unit tests
add_subdirectory(test)
