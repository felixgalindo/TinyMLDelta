# Shared settings for the C test scripts. Source this file; do not run it.
#
# Every variable can be overridden from the environment, for example to use a
# specific compiler or to add sanitizer flags:
#
#   CC=clang CXX=clang++ CFLAGS="-O1 -g -fsanitize=address" tests/run_all.sh
#
# License: Apache-2.0

CC="${CC:-cc}"
CXX="${CXX:-c++}"
CFLAGS="${CFLAGS:--O1 -g}"
CXXFLAGS="${CXXFLAGS:--O1 -g}"

# Language standards. Like the warnings below, they are added after CFLAGS and
# CXXFLAGS, so an override cannot build the core as anything but C99.
TMD_STD_CFLAGS="-std=c99"
TMD_STD_CXXFLAGS="-std=c++11"

# Warnings every C build of the core and the C tests must pass. They are kept
# separate from CFLAGS so that overriding CFLAGS (sanitizers, coverage) never
# drops them.
TMD_WARN_CFLAGS="${TMD_WARN_CFLAGS:--Wall -Wextra -Wpedantic -Wshadow -Wconversion \
-Wcast-align -Wstrict-prototypes -Wmissing-prototypes -Wundef -Wformat=2 \
-Wcast-qual -Wvla -Werror}"

# The C++ harness and test ports use designated initializers, which -Wpedantic
# rejects before C++20, so C++ files get the strict set without it.
TMD_WARN_CXXFLAGS="${TMD_WARN_CXXFLAGS:--Wall -Wextra -Wshadow -Werror}"
