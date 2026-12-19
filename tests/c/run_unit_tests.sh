#!/usr/bin/env bash
# Build and run the C unit tests (tests/c/unit_tests.c).
#
# Honors CC, CFLAGS and TMD_WARN_CFLAGS (see common.sh), RUNNER, which wraps
# the test binary (for example RUNNER="valgrind --error-exitcode=1"), and
# BUILD_DIR, which keeps the build output (used by the coverage job).
#
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
# shellcheck source=common.sh
. "$HERE/common.sh"

if [ -n "${BUILD_DIR:-}" ]; then
  WORK="$BUILD_DIR"; mkdir -p "$WORK"
else
  WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fi

# CC, CFLAGS and the warning flags are deliberately unquoted: each may hold
# several words.
# shellcheck disable=SC2086
$CC $CFLAGS $TMD_STD_CFLAGS $TMD_WARN_CFLAGS -I "$ROOT/runtime/include" \
  -o "$WORK/unit_tests" "$HERE/unit_tests.c"
# shellcheck disable=SC2086
${RUNNER:-} "$WORK/unit_tests"
