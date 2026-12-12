#!/usr/bin/env bash
# Builds the benchmarks of docs/coroutine-context.md with the Clang prototype and packs them, with run_all.sh, into
# a tarball that runs on another Linux machine without a compiler (libstdc++ and libgcc are linked statically; the
# target needs a glibc at least as new as the one reported in MANIFEST.txt).
#
# Usage: bench/package.sh [output-dir]      (default: the current directory)
#
# Environment: PROFILE (default clang-coroutine-context), the Conan profile of the prototype.

set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
out_dir=$(realpath "${1:-.}")
profile=${PROFILE:-clang-coroutine-context}
export PATH=$HOME/.local/pip/cpp/bin:$PATH

cd "$repo"
preset=conan-coro-context-bench-23
conan install . -pr "$profile" -o "&:with_stdexec=True" -b missing \
  -c 'tools.cmake.cmake_layout:build_folder_vars=["const.coro-context-bench", "settings.compiler.cppstd"]' \
  -c 'tools.build:exelinkflags=["-static-libstdc++", "-static-libgcc"]'
cmake --preset "$preset"
grep -q '^MP_CORO_COROUTINE_LANGUAGE_RULES:INTERNAL=1' build/coro-context-bench-23/CMakeCache.txt ||
  { echo "the compiler does not implement the language rules: is the profile the prototype's?" >&2; exit 1; }
targets=(halo_check context_bench context_bench_emulated cancel_bench cancel_bench_emulated group_bench
         group_bench_emulated interface_bench interface_bench_emulated)
cmake --build --preset "$preset-release" --target "${targets[@]}"

bin_dir=build/coro-context-bench-23/bench/Release
hash=$(git rev-parse --short HEAD 2>/dev/null || cat SOURCE_COMMIT 2>/dev/null | cut -c1-7 || echo unknown)
name=mp-coro-bench-$hash
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/$name/bin"
for t in "${targets[@]}"; do cp "$bin_dir/$t" "$stage/$name/bin/"; done
cp bench/run_all.sh "$stage/$name/"

cxx=$(sed -n 's/^set(CMAKE_CXX_COMPILER "\(.*\)")$/\1/p' build/coro-context-bench-23/CMakeFiles/*/CMakeCXXCompiler.cmake |
  head -1)
glibc_needed=$(for t in "${targets[@]}"; do objdump -T "$bin_dir/$t"; done |
  grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
{
  if git rev-parse HEAD > /dev/null 2>&1; then
    echo "mp-coro:      $(git rev-parse HEAD) ($(git branch --show-current))$(git diff --quiet HEAD || echo ', with local changes')"
  else
    echo "mp-coro:      $(cat SOURCE_COMMIT 2>/dev/null || echo unknown) (source snapshot)"
  fi
  echo "compiler:     $("$cxx" --version | head -1)"  # names the llvm-project commit
  echo "flags:        Release, -static-libstdc++ -static-libgcc, Conan profile $profile"
  echo "built on:     $(. /etc/os-release && echo "$PRETTY_NAME"), $(uname -r)"
  echo "needs:        $glibc_needed or newer"
  echo "packed:       $(date -Iseconds)"
  for t in "${targets[@]}"; do
    if ldd "$bin_dir/$t" | grep -qE 'libstdc\+\+|libgcc_s'; then echo "warning: $t links libstdc++ dynamically"; fi
  done
} > "$stage/$name/MANIFEST.txt"
cat "$stage/$name/MANIFEST.txt"

tar -C "$stage" -czf "$out_dir/$name.tar.gz" "$name"
echo "packed: $out_dir/$name.tar.gz"
