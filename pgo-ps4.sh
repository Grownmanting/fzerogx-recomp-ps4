#!/usr/bin/env bash
# Records a profile for profile-guided optimisation of the PS4 build.
#
# Builds the headless benchmark for this PC with clang 21 (the PS4 build's compiler),
# instrumented and with the PS4's code macros, runs the game in it for a while (its
# attract-mode demo races; no window, no sound), and merges what it recorded into
# fzerogx.profdata next to this script. The next ./build-ps4.sh picks that file up.
#
#   ./pgo-ps4.sh            run for 600 seconds of game time
#   PGO_SECONDS=300 ./pgo-ps4.sh
#
# Left alone the game sits in its menus, so the run plays it: START now and then for its
# first minute (the title screen), and A held most of the time throughout -- which takes
# the default choices through the menus into a Grand Prix and, in a race, is the
# accelerator. PGO_INPUT=<GCN_INPUT script> plays something else; PGO_INPUT=none, nothing.
# The run prints a line a second; races show as tens of thousands of vertices a second
# and more, menus as a few hundred.
#
# Needs clang-21's profiling runtime and llvm-profdata-21:
#   sudo apt install libclang-rt-21-dev llvm-21
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
PGO_BUILD="${PGO_BUILD:-$HERE/build-pgo}"
SECONDS_TO_RUN="${PGO_SECONDS:-600}"

for tool in clang-21 clang++-21 llvm-profdata-21; do
    command -v "$tool" >/dev/null || { echo "missing $tool (sudo apt install libclang-rt-21-dev llvm-21)"; exit 1; }
done

ISO="$(ls "$HERE"/rom/*.iso "$HERE"/rom/*.ciso 2>/dev/null | head -1 || true)"
[ -n "$ISO" ] || { echo "no game image in $HERE/rom"; exit 1; }

echo ">>> Configuring the instrumented benchmark..."
rm -rf "$PGO_BUILD"
# The modules the game assembles at run time, from the desktop build build-ps4.sh made,
# so this build does not have to make them again (a slow bootstrap of its own).
mkdir -p "$PGO_BUILD/rels-runtime"
cp "${HOST_BUILD:-$HERE/build}"/rels-runtime/*.rel "$PGO_BUILD/rels-runtime/"
env -u CC -u CXX -u CFLAGS -u CXXFLAGS -u LDFLAGS \
    cmake -S "$HERE" -B "$PGO_BUILD" -G Ninja \
    -DCMAKE_C_COMPILER=clang-21 \
    -DCMAKE_CXX_COMPILER=clang++-21 \
    -DGCN_BENCH_ONLY=ON \
    -DGCN_PGO_GENERATE=ON \
    -DCMAKE_BUILD_TYPE=Release

echo ">>> Building it..."
cmake --build "$PGO_BUILD" --target fzerogx_bench -j"$(nproc)"

echo ">>> Running the game for ${SECONDS_TO_RUN} s of game time..."
rm -f "$PGO_BUILD"/*.profraw
if [ -z "${PGO_INPUT:-}" ]; then
    # Frames here are the game's submitted frames: START for 10 every 120 up to 3600,
    # A for 50 of every 60 from 600 to 400000.
    PGO_INPUT="$(python3 -c "
p = [f'{f}:START:10' for f in range(300, 3600, 120)]
p += [f'{f}:A:50' for f in range(600, 400000, 60)]
print(','.join(p))")"
fi
[ "$PGO_INPUT" = none ] && PGO_INPUT=""
GCN_INPUT="$PGO_INPUT" LLVM_PROFILE_FILE="$PGO_BUILD/fzerogx-%p.profraw" \
    "$PGO_BUILD/fzerogx_bench" --seconds="$SECONDS_TO_RUN" "$ISO" | tee "$PGO_BUILD/bench.log"
echo ">>> Seconds of the run that look like racing (over 2 million vertices a second):"
awk '$1 ~ /s$/ && $3 ~ /k$/ { n++; v = $3; sub(/k$/, "", v); if (v + 0 > 2000) r++ } END { printf "    %d of %d\n", r, n }' "$PGO_BUILD/bench.log"

echo ">>> Merging the profile..."
llvm-profdata-21 merge -o "$HERE/fzerogx.profdata" "$PGO_BUILD"/*.profraw
ls -l "$HERE/fzerogx.profdata"
echo ">>> Done. Now: ./build-ps4.sh && ./package-ps4.sh (it says 'PGO: optimising with fzerogx.profdata')"
