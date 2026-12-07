#!/usr/bin/env bash
#
# mayhem/build.sh — build the fuzz harnesses and the unit suite for noise-suppression-for-voice.
#
# Runs inside the commit image (mayhem/Dockerfile) as `mayhem` in /mayhem. The base image
# (ghcr.io/savantenvs/base) already exports the build contract — use these, don't redefine:
#   CC, CXX             stock clang / clang++
#   LIB_FUZZING_ENGINE  -fsanitize=fuzzer   (link into each harness that has a LLVMFuzzer entry)
#   SANITIZER_FLAGS     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
#                       (ASan + UBSan, both set to HALT — so Mayhem catches memory AND UB defects)
#   DEBUG_FLAGS         -g -gdwarf-3   (DWARF debug info — always on for fuzz/standalone builds,
#                       independent of the sanitizer off-switch; DWARF version must be < 4)
#   RUST_DEBUG_FLAGS    -C debuginfo=2 -C force-frame-pointers=yes -C llvm-args=-gdwarf-3
#                       (thread through RUSTFLAGS on every cargo-fuzz build)
#   GO_DEBUG_FLAGS      -gcflags=all=-N -l
#                       (thread through go build / go-fuzz-build so the linked ELF keeps symbols)
#   SRC                 /mayhem (the repo source)
#
# Contract: build EVERYTHING here — one runnable binary per fuzz harness, AND the project's test
# suite (so mayhem/test.sh only has to RUN it, never compile). Keep it ADDITIVE (build upstream as
# upstream documents; don't edit upstream files). IMPORTANT: build the PROJECT ITSELF with
# $SANITIZER_FLAGS and $DEBUG_FLAGS (not just the harness) so the fuzzed code is instrumented
# AND carries DWARF < 4 symbols — otherwise ASan/UBSan only see the harness, not the library
# you're trying to find bugs in, and backtraces won't resolve project source lines. Build the TEST
# suite with the project's NORMAL flags (a clean, independent build) so test.sh stays an honest
# functional oracle and won't false-fail on benign UB. Leave the test binary/runner where test.sh
# expects it.
set -euo pipefail

# clang rejects SOURCE_DATE_EPOCH='' (empty) — it must be unset or a valid integer.
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

# Build knobs come from the ENVIRONMENT (overridable), with sane defaults — no if-statements,
# just parameter-expansion fallbacks. Default sanitizers are the base's ASan+UBSan (halting); override
# per build via the Dockerfile's `--build-arg SANITIZER_FLAGS="..."`.
# NB: SANITIZER_FLAGS uses `=` (no colon) on purpose — `=` only fills when the var is UNSET, so an
# explicit EMPTY value (`--build-arg SANITIZER_FLAGS=`) is honored and builds with NO sanitizers
# (useful when you want the program's natural crash / full backtrace, not an ASan report). The other
# knobs use `:=` (default on empty too). MAYHEM_JOBS sets build parallelism (falls back to nproc).
: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
# DEBUG_FLAGS carries DWARF debug info INDEPENDENTLY of the sanitizer off-switch (so an empty
# SANITIZER_FLAGS still yields DWARF symbols). DWARF MUST be < 4 (Mayhem triage can't read >=4); clang-19's
# plain `-g` emits DWARF-5, so `-gdwarf-3` is explicit. Apply $DEBUG_FLAGS to the fuzz/harness/standalone
# builds (NOT the test/oracle build). Rust/Go carry the same intent via their language flags below.
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${RUST_DEBUG_FLAGS:=-C debuginfo=2 -C force-frame-pointers=yes -C llvm-args=-gdwarf-3}"
: "${GO_DEBUG_FLAGS:=-gcflags=all=-N -l}"
: "${CC:=clang}" ; : "${CXX:=clang++}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${MAYHEM_JOBS:=$(nproc)}"
# COVERAGE_FLAGS: empty by default → no effect on the normal oracle build. Set it via the Dockerfile's
# `--build-arg COVERAGE_FLAGS="-fprofile-instr-generate -fcoverage-mapping"` to instrument the TEST
# build for source-coverage measurement (how much of the project the test suite actually exercises —
# a quality signal for the oracle; complements the anti-reward-hack sabotage check). APPEND it to the
# test build's compile+link flags in step 3 (NOT the fuzz build); after `test.sh` runs, merge with
# `llvm-profdata` and report with `llvm-cov`. Empty value is honored (`=`, not `:=`).
: "${COVERAGE_FLAGS=}"
export SANITIZER_FLAGS DEBUG_FLAGS RUST_DEBUG_FLAGS GO_DEBUG_FLAGS CC CXX LIB_FUZZING_ENGINE MAYHEM_JOBS COVERAGE_FLAGS

cd "$SRC"

FUZZ_BUILD="$SRC/mayhem/build-fuzz"
TEST_BUILD="$SRC/mayhem/build-tests"
# -fsanitize=fuzzer-no-link: SanCov on the project and harness objects (always, also with empty
# SANITIZER_FLAGS); $LIB_FUZZING_ENGINE is only on the fuzzer link line.
FLAGS="$SANITIZER_FLAGS $DEBUG_FLAGS -fsanitize=fuzzer-no-link"

# 1) The project itself (vendored rnnoise C library + RnNoisePluginCommon), instrumented with
#    $SANITIZER_FLAGS $DEBUG_FLAGS. The JUCE plugin formats are off (they need the JUCE GUI stack and
#    only wrap RnNoiseCommonPlugin, which the harnesses drive directly). Build dirs live under
#    mayhem/ and are gitignored by mayhem/.gitignore (SPEC 6.2 item 16).
cmake -S "$SRC" -B "$FUZZ_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_C_FLAGS="$FLAGS" -DCMAKE_CXX_FLAGS="$FLAGS" \
    -DCMAKE_C_FLAGS_DEBUG="-O1" -DCMAKE_CXX_FLAGS_DEBUG="-O1" \
    -DBUILD_TESTS=OFF -DBUILD_LADSPA_PLUGIN=ON -DBUILD_AUDIO_EVAL_TOOL=ON \
    -DBUILD_VST_PLUGIN=OFF -DBUILD_VST3_PLUGIN=OFF -DBUILD_LV2_PLUGIN=OFF \
    -DBUILD_AU_PLUGIN=OFF -DBUILD_AUV3_PLUGIN=OFF -DBUILD_RTCD=OFF
cmake --build "$FUZZ_BUILD" -j"$MAYHEM_JOBS" --target RnNoise RnNoisePluginCommon
LIBS="$FUZZ_BUILD/lib/libRnNoisePluginCommon.a $FUZZ_BUILD/lib/libRnNoise.a -latomic -lpthread -lm"
INCS="-I$SRC/src/common/include -I$SRC/external/rnnoise/include -I$SRC/src/ladspa_plugin"

# 2) Harnesses: each linked twice (libFuzzer + the standalone run-once reproducer), with the LSan-off hook.
$CC $FLAGS -c "$STANDALONE_FUZZ_MAIN" -o "$FUZZ_BUILD/standalone_main.o"
$CXX $FLAGS -c "$SRC/mayhem/lsan_off.cc" -o "$FUZZ_BUILD/lsan_off.o"
# The LADSPA plugin TU (upstream's own source, the code the rnnoise_ladspa .so is built from).
$CXX $FLAGS -std=c++14 -O1 $INCS -c "$SRC/src/ladspa_plugin/RnNoiseLadspaPlugin.cpp" \
    -o "$FUZZ_BUILD/RnNoiseLadspaPlugin.o"

build_harness() {  # <name> <extra objects...>
    local name="$1"; shift
    $CXX $FLAGS -std=c++14 -O1 $INCS -c "$SRC/mayhem/$name.cpp" -o "$FUZZ_BUILD/$name.o"
    $CXX $FLAGS $LIB_FUZZING_ENGINE "$FUZZ_BUILD/$name.o" "$@" "$FUZZ_BUILD/lsan_off.o" $LIBS \
        -o "$SRC/$name"
    $CXX $FLAGS "$FUZZ_BUILD/standalone_main.o" "$FUZZ_BUILD/$name.o" "$@" "$FUZZ_BUILD/lsan_off.o" $LIBS \
        -o "$SRC/$name-standalone"
}
build_harness fuzz_ladspa "$FUZZ_BUILD/RnNoiseLadspaPlugin.o"
build_harness fuzz_common_plugin
build_harness fuzz_audio_eval_wav

# 3) Upstream's Catch2 unit suite (common_plugin_tests) with the project's NORMAL flags, for test.sh.
#    (Upstream's own CMake adds non-halting -fsanitize=undefined to the test exe.)
cmake -S "$SRC" -B "$TEST_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="$COVERAGE_FLAGS" -DCMAKE_CXX_FLAGS="$COVERAGE_FLAGS" \
    -DBUILD_TESTS=ON -DBUILD_LADSPA_PLUGIN=OFF -DBUILD_AUDIO_EVAL_TOOL=OFF \
    -DBUILD_VST_PLUGIN=OFF -DBUILD_VST3_PLUGIN=OFF -DBUILD_LV2_PLUGIN=OFF \
    -DBUILD_AU_PLUGIN=OFF -DBUILD_AUV3_PLUGIN=OFF -DBUILD_RTCD=OFF
cmake --build "$TEST_BUILD" -j"$MAYHEM_JOBS" --target common_plugin_tests
test -x "$TEST_BUILD/src/common/common_plugin_tests"
echo "build.sh: done"
