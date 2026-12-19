#!/usr/bin/env bash
# Run the full local test suite the way CI does (minus valgrind and the lint
# job, which need Linux tools). Use this to reproduce CI locally:
#
#   tests/run_all.sh                                # defaults: cc, c++, make, python3
#   PY=.tinyenv/bin/python tests/run_all.sh         # pick a python
#   SAN=1 tests/run_all.sh                          # C tests under ASan+UBSan
#   CC=clang CXX=clang++ MAKE=gmake tests/run_all.sh
#
# CC and CXX may contain arguments (for example "clang -isysroot <sdk>").
#
# License: Apache-2.0
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
PY="${PY:-python3}"
CC="${CC:-cc}"
CXX="${CXX:-c++}"
MAKE="${MAKE:-make}"
export CC CXX

san_c="" san_cxx="" san_ex=""
if [ "${SAN:-0}" = "1" ]; then
  # -fno-sanitize-recover=all: a UBSan report aborts the run instead of only
  # printing, so undefined behaviour fails the suite.
  s="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g -O1"
  san_c="$s"; san_cxx="$s"
  # The example Makefiles take CFLAGS whole, so repeat their standard and warnings.
  san_ex="-std=c99 -Wall -Wextra $s"
fi

echo "== Python (PatchGen) tests =="
"$PY" -m pytest "$ROOT/tests/python" -q

echo; echo "== C example self-tests =="
for ex in capability_envelope io_schema posix; do
  "$MAKE" -C "$ROOT/examples/$ex" clean >/dev/null 2>&1 || true
  if [ -n "$san_ex" ]; then "$MAKE" -C "$ROOT/examples/$ex" CFLAGS="$san_ex" test;
  else "$MAKE" -C "$ROOT/examples/$ex" test; fi
  "$MAKE" -C "$ROOT/examples/$ex" clean >/dev/null 2>&1 || true
done

echo; echo "== C unit tests =="
if [ -n "$san_c" ]; then CFLAGS="$san_c" "$HERE/c/run_unit_tests.sh";
else "$HERE/c/run_unit_tests.sh"; fi

echo; echo "== C core integration test =="
if [ -n "$san_c" ]; then
  CFLAGS="$san_c" CXXFLAGS="$san_cxx" PY="$PY" "$HERE/c/run_core_tests.sh"
else
  PY="$PY" "$HERE/c/run_core_tests.sh"
fi

echo; echo "== C fault tests (corruption matrix, power loss) =="
if [ -n "$san_c" ]; then
  CFLAGS="$san_c" CXXFLAGS="$san_cxx" PY="$PY" "$HERE/c/run_fault_tests.sh"
else
  PY="$PY" "$HERE/c/run_fault_tests.sh"
fi
echo; echo "== Fuzz target: seed corpus replay (CI also fuzzes with libFuzzer) =="
if [ -n "$san_c" ]; then
  CFLAGS="$san_c" CXXFLAGS="$san_cxx" PY="$PY" "$ROOT/tests/fuzz/run_fuzz.sh"
else
  PY="$PY" "$ROOT/tests/fuzz/run_fuzz.sh"
fi
echo; echo "== Port conformance (NOR test port, POSIX example port, defects) =="
if [ -n "$san_c" ]; then
  CFLAGS="$san_c" CXXFLAGS="$san_cxx" PY="$PY" "$ROOT/tests/conformance/run_conformance.sh"
else
  PY="$PY" "$ROOT/tests/conformance/run_conformance.sh"
fi
echo; echo "ALL LOCAL TESTS PASSED"
