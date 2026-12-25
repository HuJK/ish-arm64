#!/bin/bash
# Builds dynarmic (deps/dynarmic, the ARM64 -> x86-64 translator of -Dengine=dynarmic) as static libraries.
# Usage: build-dynarmic.sh BUILD_DIR   (then: meson setup -Dengine=dynarmic -Ddynarmic_build=BUILD_DIR ...)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; src="$here/dynarmic"; out="${1:?build dir}"
# Azahar's dynarmic (0BSD) at a fixed commit, with dynarmic-indium.patch: the LSE atomics of x86Sim's fork, and what
# dynarmic/dyn.cpp needs (read and write page table entries, exact faults, cheap Jits).
if [ ! -d "$src" ]; then
    git clone -q https://github.com/azahar-emu/dynarmic "$src"
    git -C "$src" checkout -q a4660158
    git -C "$src" submodule update -q --init --depth 1 externals/{catch,fmt,mcl,robin-map,xbyak,zycore,zydis}
    git -C "$src" apply "$here/dynarmic-indium.patch"
fi
cmake -S "$src" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="${CC:-clang}" -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
    -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON -DDYNARMIC_FRONTENDS=A64 -DDYNARMIC_TESTS="${TESTS:-OFF}" -DDYNARMIC_WARNINGS_AS_ERRORS=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON ${CCACHE:+-DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache}
ninja -C "$out"
