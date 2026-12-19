# Shared settings for the C test scripts. Source this file; do not run it.
#
# Every variable can be overridden from the environment, for example to use a
# specific compiler or to add sanitizer flags:
#
#   CC=clang CXX=clang++ CFLAGS="-std=c99 -O1 -g -fsanitize=address" tests/run_all.sh
#
# License: Apache-2.0

CC="${CC:-cc}"
CXX="${CXX:-c++}"
CFLAGS="${CFLAGS:--std=c99 -O1 -g}"
CXXFLAGS="${CXXFLAGS:--std=c++11 -O1 -g}"

# Warnings every C build of the core and the C tests must pass. They are kept
# separate from CFLAGS so that overriding CFLAGS (sanitizers, coverage) never
# drops them.
TMD_WARN_CFLAGS="${TMD_WARN_CFLAGS:--Wall -Wextra -Wpedantic -Wshadow -Wconversion \
-Wcast-align -Wstrict-prototypes -Wmissing-prototypes -Wundef -Wformat=2 \
-Wcast-qual -Wvla -Werror}"

# The C++ harness and test ports use designated initializers, which -Wpedantic
# rejects before C++20, so C++ files get the strict set without it.
TMD_WARN_CXXFLAGS="${TMD_WARN_CXXFLAGS:--Wall -Wextra -Wshadow -Werror}"
