#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
GDIFFUSER_PS4="${GDIFFUSER_PS4:-$HOME/gdiffuserps4}"
HOST_BUILD="${HOST_BUILD:-$HERE/build}"
PS4_BUILD="${PS4_BUILD:-$HERE/build-ps4}"
export LD_LIBRARY_PATH="$HOME/.local/lib:${LD_LIBRARY_PATH:-}"

if [ ! -f "$HOST_BUILD/rels-runtime/fze.main.rel" ]; then
    echo ">>> Running host bootstrap build to generate rels-runtime/fze.main.rel..."
    rm -rf "$HOST_BUILD"
    env -u CC -u CXX -u CFLAGS -u CXXFLAGS -u LDFLAGS \
        cmake -S "$HERE" -B "$HOST_BUILD" -G Ninja \
        -DCMAKE_C_COMPILER=/usr/bin/cc \
        -DCMAKE_CXX_COMPILER=/usr/bin/c++ \
        -DGCN_BENCH_ONLY=ON \
        -DCMAKE_BUILD_TYPE=Release
    cmake --build "$HOST_BUILD" --target fzerogx_bench -j"$(nproc)"
fi

echo ">>> Configuring PS4 build..."
rm -rf "$PS4_BUILD"
env -u CC -u CXX -u CFLAGS -u CXXFLAGS -u LDFLAGS \
    cmake -S "$HERE" -B "$PS4_BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$GDIFFUSER_PS4/toolchain/ps4-dolphin.cmake" \
    -DGDIFFUSER_PS4_DIR="$GDIFFUSER_PS4" \
    -DGCN_HOST_BUILD_DIR="$HOST_BUILD" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DGCN_PS4_PROF="${GCN_PS4_PROF:-OFF}"

echo ">>> Building fzerogx_eboot..."
cmake --build "$PS4_BUILD" --target fzerogx_eboot -j"$(nproc)"

echo ">>> Built: $PS4_BUILD/fzerogx_eboot/eboot.bin"
