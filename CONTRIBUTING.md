# Contributing to TinyMLDelta

Thanks for helping. This guide covers setting up, running the checks CI runs,
the quality bar a change has to meet, and how to submit it. Planned work is in
[docs/implementation-roadmap.md](docs/implementation-roadmap.md); an issue or a
draft pull request that links a roadmap item is the easiest way to start.

## Set up

You need Python 3.9 or newer, a C99 compiler and a C++11 compiler, and `make`.

```bash
git clone https://github.com/felixgalindo/TinyMLDelta.git
cd TinyMLDelta
python3 -m venv .venv && source .venv/bin/activate
pip install -r tests/requirements.txt lz4        # tests (lz4 enables the LZ4 cases)
pip install -r tests/requirements-lint.txt       # ruff, mypy, clang-format, clang-tidy
```

Optional:

- `arm-none-eabi-gcc` for the Cortex-M code-size check.
- `cppcheck` from your package manager (CI installs it).
- `pre-commit install` to format and lint the files you change on every commit.

## Run the checks

| What | Command |
|------|---------|
| All tests (Python, C unit, C integration, C fault tests, example self-tests) | `tests/run_all.sh` |
| The same under AddressSanitizer and UndefinedBehaviorSanitizer | `SAN=1 tests/run_all.sh` |
| Format check, lint and static analysis (clang-format, ruff, mypy, clang-tidy, cppcheck) | `tests/lint/run_lint.sh` |
| Core code size on Cortex-M4, against the budget | `tests/size/measure_size.sh --check` |
| Fuzz the apply entry point (clang with libFuzzer) | `tests/fuzz/run_fuzz.sh 60` |

The scripts honour `CC`, `CXX`, `MAKE` and `PY`, so you can pick tools
explicitly, for example `CC=clang CXX=clang++ PY=.venv/bin/python tests/run_all.sh`.
`CC` and `CXX` may include arguments. On macOS, `clang-tidy` from PyPI needs the
SDK headers: `TIDY_EXTRA_ARGS="-isysroot $(xcrun --show-sdk-path)" tests/lint/run_lint.sh`.
[tests/README.md](tests/README.md) describes each suite and the CI jobs.

## Quality bar

CI enforces most of this; reviewers check the rest.

### C core (`runtime/`)

- C99 with no heap, no recursion, no variable-length arrays, and no
  dependency on an RTOS, SDK or platform header. Only `string.h`, `stdint.h`,
  `stddef.h` and `stdbool.h` from libc. Everything platform-specific goes
  through `tmd_ports_t`.
- Every capability beyond the basic apply path is behind a `TMD_FEAT_*` flag.
- Builds clean with `-Wall -Wextra -Wpedantic -Wshadow -Wconversion
  -Wcast-align -Wstrict-prototypes -Wmissing-prototypes -Wundef -Wformat=2
  -Wcast-qual -Wvla -Werror` on clang, gcc and `arm-none-eabi-gcc`
  (`tests/c/common.sh` holds the list).
- Clean under ASan, UBSan, valgrind, `clang-tidy` and `cppcheck`. A suppression
  needs a comment saying why.
- Every length and offset read from a patch is validated with arithmetic that
  cannot overflow before it is used. Read wire fields byte by byte in
  little-endian order rather than casting structs onto the buffer.
- Check the return value of every port call.
- Keep functions short and single-purpose, and document the public API and the
  ports interface: preconditions, error codes, and behaviour on power loss.
- Core line coverage must not drop. CI fails below 70%; the floor rises to 90%
  once the core rewrite (roadmap M1) lands.
- If a change affects code size, include the before and after output of
  `tests/size/measure_size.sh`. CI fails a configuration over its budget in
  `tests/size/budget.txt`; raise a budget only with the reason in the pull
  request.

Some of these describe where the core is heading rather than where it is:
roadmap M1 replaces the struct casts and the remaining unchecked arithmetic.
New code should meet the bar now.

### Python (`cli/`, `bench/`, `tests/python/`)

- `ruff check` clean and `mypy` clean on `cli/`; type hints on public functions.
- Standard library plus optional extras only; a new dependency must be optional.
- No silent fallbacks: if an option cannot be honoured, exit with an error
  rather than quietly doing something else.
- The same inputs must give byte-identical patches.

### Tests

- Write the test first and watch it fail for the right reason.
- Every bug fix comes with a test that fails without the fix.
- Assert exact bytes, not just success codes. Negative tests assert the specific
  error and that flash and the active-slot marker are unchanged.
- No sleeps, no network access, no dependence on test order; fix random seeds.
- Never weaken, skip or delete a test to get a green run. If a test is wrong,
  fix it in its own commit and say why.

### Formatting

`.clang-format` and the ruff settings in `pyproject.toml` define the style. The
lint job fails on unformatted code in `runtime/`, `tests/`, `cli/` and `bench/`;
run `clang-format -i` and `ruff format` on the files you change, or let
`pre-commit` do it. `examples/` keep their own style.

## Submit a change

1. Fork, then branch from `main` (`fix/...`, `feat/...`, `docs/...`).
2. Keep one logical change per commit, with a short lower-case imperative
   subject such as `add nor flash simulator test port`. Tests should pass at
   every commit.
3. Update the documentation the change affects in the same pull request, and
   add a line to [CHANGELOG.md](CHANGELOG.md) under "Unreleased".
4. Run `tests/run_all.sh`, `SAN=1 tests/run_all.sh` and `tests/lint/run_lint.sh`.
5. Open a pull request against `main` and fill in the template. Keep it
   reviewable: under about 600 changed lines outside tests and generated files,
   split if it grows past that.
6. Changes to the wire format or to `tmd_ports_t` need a note in the pull
   request, because they affect every port and every deployed device. A
   wire-format change also updates [docs/wire-format.md](docs/wire-format.md).

## Add a platform port

A port implements `tmd_ports_t` and `tmd_layout_t` from
[runtime/include/tinymldelta_ports.h](runtime/include/tinymldelta_ports.h):
flash erase, write and read, CRC-32, the active-slot marker, and optionally
logging and signature verification. Existing ports to start from:

- [examples/posix/](examples/posix/) — file-backed flash, used by the demo.
- [examples/esp32/](examples/esp32/) — ESP-IDF partitions; not yet validated on
  hardware.
- [examples/stm32l4_sensortile/](examples/stm32l4_sensortile/) — STM32L4 bare
  metal, tested on hardware; keeps a flash page in RAM.
- [tests/c/ports/tmd_port_nor.h](tests/c/ports/tmd_port_nor.h) — simulated NOR
  flash for the tests: sector erase, whole write blocks, each block programmed
  once.
- [tests/c/ports/tmd_port_ram.h](tests/c/ports/tmd_port_ram.h) — RAM-backed, for
  the positional-patch tests.

Set `tmd_layout_t.write_block` to the flash's write-block size, and make the
slots sector-aligned. With the default build the core applies COPY/ADD
patches: it erases the inactive slot and writes it once, in whole blocks, in
order, which NOR flash handles without help. Positional patches write over
bytes already programmed. A core applies them only when built with
`TMD_FEAT_LEGACY_CHUNKS=1`, and then the port needs RAM-like storage or a page
cache, as the STM32L4 port has; other builds reject them before writing
anything. `tinymldelta_ports.h` describes what the core asks of
each flash function, and [docs/porting-guide.md](docs/porting-guide.md) walks
through a port. Run the port-conformance program it describes on the target,
including its three reset stages, and paste its report into the pull
request. Also say how the port handles erase and write granularity, and how
you tested the flip under power loss, which the program does not.

The active-slot marker must meet the flip contract documented at
`set_active_slot` in `tinymldelta_ports.h`: a true return is durable, and after
a power loss during the flip `get_active_slot()` returns 0 or 1 without
faulting. A port needs no journal: the core never writes the active slot, so
an interrupted update is applied again from the start.

## Report a bug

Use the bug report template and include the platform, the commit, the steps to
reproduce, and the patch file and logs if you can. Report security issues
privately as described in [SECURITY.md](SECURITY.md), not in a public issue.

## Code of conduct

Be professional and constructive. TinyMLDelta aims to be a welcoming space for
embedded AI developers.

## License

Contributions are accepted under the project's
[Apache-2.0 license](LICENSE).
