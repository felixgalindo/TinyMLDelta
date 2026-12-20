#!/usr/bin/env bash
# Format check, lint and static analysis, as run by the CI lint job.
#
#   tests/lint/run_lint.sh                  # skips tools that are not installed
#   REQUIRE_ALL=1 tests/lint/run_lint.sh    # CI: a missing tool is an error
#
# On macOS, clang-tidy from PyPI needs the SDK headers, for example:
#   TIDY_EXTRA_ARGS="-isysroot $(xcrun --show-sdk-path)" tests/lint/run_lint.sh
#
# Install the pinned tools with: pip install -r tests/requirements-lint.txt
#
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
cd "$ROOT"
# shellcheck source=../c/common.sh
. "$ROOT/tests/c/common.sh"

RUFF="${RUFF:-ruff}"
CLANG_FORMAT="${CLANG_FORMAT:-clang-format}"
MYPY="${MYPY:-mypy}"
CLANG_TIDY="${CLANG_TIDY:-clang-tidy}"
CPPCHECK="${CPPCHECK:-cppcheck}"
TIDY_EXTRA_ARGS="${TIDY_EXTRA_ARGS:-}"

# Feature configurations clang-tidy analyses, each with the strict warning set
# from tests/c/common.sh: the defaults (COPY/ADD only), everything on,
# everything off, and positional chunks only. Together they reach both sides of
# every #if in runtime/src.
CONFIGS="
-DTMD_FEAT_LZ4TINY=1 -DTMD_FEAT_LEGACY_CHUNKS=1 -DTMD_FEAT_VERIFY_SIG=1 -DTMD_ENFORCE_IO_HASH=1 -DTMD_FEAT_LOG=1 -DTMD_FEAT_JOURNAL=1
-DTMD_FEAT_LOG=0 -DTMD_FEAT_RLE=0 -DTMD_FEAT_VERIFY_BASE=0 -DTMD_FEAT_JOURNAL=0 -DTMD_USE_CRC32=0 -DTMD_NO_CHECK=1
-DTMD_FEAT_COPYADD=0 -DTMD_FEAT_LEGACY_CHUNKS=1"

have() { command -v "$1" >/dev/null 2>&1; }
missing() {
  if [ "${REQUIRE_ALL:-0}" = "1" ]; then
    echo "error: $1 not found" >&2
    exit 2
  fi
  echo "skipped: $1 not found"
}

# Formatted code: C and C++ in runtime/, tests/c/, tests/fuzz/,
# tests/conformance/ and zephyr/ (not its generated fixture), Python in cli/,
# tests/, bench/ and zephyr/. examples/ keep their own style. New files count
# once they are added to git.
FORMAT_C_FILES="$(git ls-files -- 'runtime/*.[ch]' 'tests/c/*.[ch]' 'tests/c/*.cpp' \
  'tests/fuzz/*.cpp' 'tests/conformance/*.[ch]' 'tests/conformance/*.cpp' \
  'zephyr/src/*.[ch]' 'zephyr/include/*.[ch]' 'zephyr/tests/*.[ch]' 'zephyr/samples/*.[ch]')"
FORMAT_PY_DIRS="cli tests bench zephyr"

echo "== format check (clang-format, ruff format) =="
if have "$CLANG_FORMAT"; then
  # The file list holds several paths.
  # shellcheck disable=SC2086
  "$CLANG_FORMAT" --dry-run --Werror --style=file $FORMAT_C_FILES
else
  missing "$CLANG_FORMAT"
fi
if have "$RUFF"; then
  # shellcheck disable=SC2086
  "$RUFF" format --check $FORMAT_PY_DIRS
else
  missing "$RUFF"
fi

echo; echo "== ruff =="
if have "$RUFF"; then "$RUFF" check .; else missing "$RUFF"; fi

echo; echo "== mypy =="
if have "$MYPY"; then "$MYPY"; else missing "$MYPY"; fi

echo; echo "== clang-tidy (runtime/) =="
if have "$CLANG_TIDY"; then
  while read -r defines; do
    echo "config: ${defines:-(defaults)}"
    # defines and TIDY_EXTRA_ARGS hold several words each.
    # shellcheck disable=SC2086
    "$CLANG_TIDY" --quiet runtime/src/*.c -- \
      -std=c99 $TMD_WARN_CFLAGS -I runtime/include $defines $TIDY_EXTRA_ARGS
  done <<EOF
$CONFIGS
EOF
else
  missing "$CLANG_TIDY"
fi

echo; echo "== cppcheck (runtime/) =="
if have "$CPPCHECK"; then
  "$CPPCHECK" --std=c99 --enable=warning,style,performance,portability \
    --inline-suppr --error-exitcode=1 --quiet \
    --suppress=missingIncludeSystem \
    -I runtime/include runtime/src
else
  missing "$CPPCHECK"
fi

echo; echo "LINT PASSED"
