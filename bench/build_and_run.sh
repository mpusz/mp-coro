#!/usr/bin/env bash
# From nothing to the benchmark results of docs/coroutine-context.md on a fresh Linux machine: clones and builds the
# Clang prototype (mpusz/llvm-project, branch feature/coroutine-context), clones mp-coro (same branch), builds the
# benchmarks with the prototype (bench/package.sh), and runs them (bench/run_all.sh).
#
# Needs: git, python3 (with venv), a host C and C++ compiler able to build LLVM (build-essential), and a libstdc++
# with C++23 support (GCC 15 or newer; the prototype uses the system's libstdc++). CMake, Ninja and Conan are
# installed into a virtual environment under WORK. About 10 GB of disk, and an hour or more of build.
#
# Usage: build_and_run.sh [--tune]       (--tune is passed on to run_all.sh; it needs sudo)
#
# Environment:
#   WORK        where everything goes (default ~/mp-coro-bench); a second run reuses what is there
#   CLANG_PREFIX an installed (or unpacked) prototype Clang, with bin/clang++: no LLVM clone and no LLVM build
#   LLVM_SRC    an existing checkout of the prototype instead of cloning it (default: clone into WORK)
#   MP_CORO_SRC an existing checkout of mp-coro instead of cloning it (default: clone into WORK)
#   BRANCH      default feature/coroutine-context, for both repositories
#   JOBS        build parallelism (default: all cores); LINK_JOBS for LLVM's links (default 2, about 8 GB RAM each
#               at most)
#   REPEAT, CPU passed on to run_all.sh
#
# The result to bring back: $WORK/mp-coro-bench-<hash>/results-<host>-<date>.tar.gz (copy it to the Windows
# partition, e.g. D:\Claude, so that WSL can read it). Expect about 5 to 10 minutes per round, REPEAT rounds.
#
# ---- If something fails: notes for whoever (a person or a Claude session) fixes it on that machine ----
# Rules: fix the scripts or the environment, never the benchmark sources (bench/*.cpp) or the library, so that the
# numbers stay comparable; leave every change uncommitted and describe it in NOTES.txt next to the results tarball
# (what failed, what was changed, the diff). Rerunning this script reuses the venv, the clones and the LLVM build.
#
# 1. `git clone` fails with "Remote branch feature/coroutine-context not found" or the commit printed under
#    "sources" is older than expected: the branch is not pushed to GitHub. Push it from the machine that has it
#    (mp-coro: origin, llvm-project: the `fork` remote), or point LLVM_SRC / MP_CORO_SRC at a local checkout.
# 2. The LLVM build is killed (`c++: fatal error: Killed signal`, or the machine freezes) while linking: not enough
#    RAM. Rerun with LINK_JOBS=1, and JOBS=4 if it still happens. A failed configure: `rm -rf $WORK/llvm-build`.
# 3. The host compiler cannot build LLVM (too old): install a newer GCC or Clang and rerun with CC/CXX set, after
#    `rm -rf $WORK/llvm-build`.
# 4. mp-coro or stdexec fails to compile with errors inside the standard headers (a missing C++23 facility): the
#    system libstdc++ is too old for the prototype. Install a newer GCC (`sudo apt install g++-16`); Clang picks the
#    newest GCC installation by itself. Then `rm -rf $MP_CORO_SRC/build/coro-context-bench-23` and rerun.
# 5. mp-coro fails on a warning (`-Werror`) that does not appear on the author's machine (a different libstdc++):
#    in bench/package.sh, add `-c 'tools.cmake.cmaketoolchain:extra_variables={"MP_CORO_WARNINGS_AS_ERRORS": "OFF"}'`
#    to the `conan install` line, delete the build folder as in 4, and record the warning in NOTES.txt.
# 6. bench/package.sh stops with "the compiler does not implement the language rules": the Conan profile
#    ($WORK/clang-coroutine-context.profile) does not point at $WORK/llvm-build/bin/clang++, or the LLVM build is
#    not of the feature/coroutine-context branch. Check `$WORK/llvm-build/bin/clang --version`.
# 7. `conan install` cannot fetch stdexec/0.11.0 or another package: the ConanCenter remote is unreachable
#    (network, proxy); `conan remote list` must show conancenter enabled.
# 8. run_all.sh reports "halo_check FAILED": the compiler no longer elides a frame it used to. The benchmarks are
#    still valid; keep halo_check.txt and mention it in NOTES.txt.
# 9. A benchmark reports FAILED (a CHECK in its output file): a correctness failure, not a timing one. Do not fix
#    the benchmark; keep the output and mention it in NOTES.txt.
# 10. `--tune` fails on the cpufreq files (no intel_pstate and no cpufreq/boost, e.g. a virtual machine): run
#    without it; system.txt records the settings that were in effect.

set -euo pipefail

work=$(realpath -m "${WORK:-$HOME/mp-coro-bench}")
branch=${BRANCH:-feature/coroutine-context}
jobs=${JOBS:-$(nproc)}
link_jobs=${LINK_JOBS:-2}
mkdir -p "$work"
log() { printf '\n==== %s\n' "$*"; }

# ---- tools ----
log "tools (CMake, Ninja, Conan) in $work/venv"
if [[ ! -x $work/venv/bin/conan ]]; then
  python3 -m venv "$work/venv"
  "$work/venv/bin/pip" install --quiet --upgrade pip
  "$work/venv/bin/pip" install --quiet cmake ninja conan
fi
export PATH=$work/venv/bin:$PATH
conan profile detect --exist-ok > /dev/null

# ---- sources ----
clone() {  # url dir
  if [[ -d $2/.git || -f $2/.git ]]; then
    git -C "$2" fetch --depth 1 origin "$branch" && git -C "$2" checkout --detach FETCH_HEAD
  else
    git clone --depth 1 --branch "$branch" --single-branch "$1" "$2"
  fi
}
llvm_src=${LLVM_SRC:-$work/llvm-project}
mp_coro_src=${MP_CORO_SRC:-$work/mp-coro}
log "sources"
[[ -n ${LLVM_SRC:-} || -n ${CLANG_PREFIX:-} ]] || clone https://github.com/mpusz/llvm-project.git "$llvm_src"
[[ -n ${MP_CORO_SRC:-} ]] || clone https://github.com/mpusz/mp-coro.git "$mp_coro_src"
[[ -n ${CLANG_PREFIX:-} ]] || echo "llvm-project: $(git -C "$llvm_src" log -1 --format='%h %s')"
echo "mp-coro:      $(git -C "$mp_coro_src" log -1 --format='%h %s' 2>/dev/null || echo 'not a git checkout')"

# ---- the prototype compiler ----
if [[ -n ${CLANG_PREFIX:-} ]]; then
  llvm_build=$(realpath "$CLANG_PREFIX")
  log "Clang prototype from $llvm_build"
else
llvm_build=$work/llvm-build
log "Clang prototype in $llvm_build ($jobs jobs; the first build takes long)"
if [[ ! -f $llvm_build/build.ninja ]]; then
  cmake -S "$llvm_src/llvm" -B "$llvm_build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DLLVM_ENABLE_PROJECTS=clang \
    -DLLVM_TARGETS_TO_BUILD=X86 \
    -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DCLANG_INCLUDE_TESTS=OFF \
    -DLLVM_PARALLEL_LINK_JOBS="$link_jobs"
fi
ninja -C "$llvm_build" -j "$jobs" clang clang-resource-headers
fi
clang_major=$("$llvm_build/bin/clang" -dumpversion | cut -d. -f1)
echo "built: $("$llvm_build/bin/clang" --version | head -1)"

# ---- the Conan profile of the prototype ----
profile=$work/clang-coroutine-context.profile
cat > "$profile" <<EOF
[settings]
arch=x86_64
build_type=Release
compiler=clang
compiler.cppstd=23
compiler.libcxx=libstdc++11
compiler.version=$clang_major
os=Linux

[conf]
tools.build:compiler_executables={"c": "$llvm_build/bin/clang", "cpp": "$llvm_build/bin/clang++"}
tools.build:jobs=$jobs
EOF

# ---- the benchmarks ----
log "benchmarks, built with the prototype"
PROFILE=$profile "$mp_coro_src/bench/package.sh" "$work"
tarball=$(ls -t "$work"/mp-coro-bench-*.tar.gz | head -1)
name=$(basename "$tarball" .tar.gz)
rm -rf "${work:?}/$name"
tar -C "$work" -xzf "$tarball"

log "running"
"$work/$name/run_all.sh" "$@"
