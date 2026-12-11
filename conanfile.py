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

import os
import re

from conan import ConanFile
from conan.tools.build import can_run, check_min_cppstd
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
from conan.tools.files import copy, load, rm

required_conan_version = ">=2.0.0"


class MPCoroConan(ConanFile):
    name = "mp-coro"
    homepage = "https://github.com/mpusz/mp-coro"
    description = "A C++20 coroutine library for talks and trainings: tasks, generators and synchronization"
    topics = ("coroutines", "async", "task", "generator", "header-only")
    license = "MIT"
    url = "https://github.com/mpusz/mp-coro"
    package_type = "header-library"
    settings = "os", "arch", "compiler", "build_type"
    options = {
        # stdexec (std::execution reference implementation) for the experimental sender interoperation
        # (`mp-coro/experimental/stdexec_interop.h`); the rest of the library does not need it
        "with_stdexec": [True, False],
    }
    default_options = {"with_stdexec": False}
    exports_sources = (
        "cmake/*",
        "src/*",
        "example/*",
        "bench/*",
        "test/*",
        "CMakeLists.txt",
        "LICENSE.md",
    )
    no_copy_source = True

    @property
    def _build_all(self):
        # `-c user.mp-coro.build:all=True`: build and run the examples, tests and benchmarks too
        return bool(self.conf.get("user.mp-coro.build:all", default=False))

    def set_version(self):
        content = load(self, os.path.join(self.recipe_folder, "src/CMakeLists.txt"))
        version = re.search(r"project\([^)]*VERSION\s+(\d+\.\d+\.\d+)[^)]*\)", content).group(1)
        self.version = version.strip()

    def requirements(self):
        if self.options.with_stdexec:
            self.requires("stdexec/0.11.0", transitive_headers=True)

    def validate(self):
        check_min_cppstd(self, 23)

    def layout(self):
        cmake_layout(self)

    def generate(self):
        tc = CMakeToolchain(self)
        if self._build_all:
            tc.cache_variables["CMAKE_EXPORT_COMPILE_COMMANDS"] = True
        tc.generate()
        CMakeDeps(self).generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure(build_script_folder=None if self._build_all else "src")
        if self._build_all:
            cmake.build()
            if can_run(self):
                cmake.ctest(cli_args=["--output-on-failure"])

    def package(self):
        copy(self, "LICENSE.md", self.source_folder, os.path.join(self.package_folder, "licenses"))
        cmake = CMake(self)
        cmake.install()
        # CMakeDeps generates the package configuration from `package_info()`
        rm(self, "*.cmake", os.path.join(self.package_folder, "lib", "cmake", "mp-coro"))

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "mp-coro")
        self.cpp_info.set_property("cmake_target_name", "mp-coro::mp-coro")
        self.cpp_info.bindirs = []
        self.cpp_info.libdirs = []
        if self.settings.os in ["Linux", "FreeBSD"]:
            self.cpp_info.system_libs = ["pthread"]

    def package_id(self):
        self.info.clear()
