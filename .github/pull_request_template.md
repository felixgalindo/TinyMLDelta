## What and why
<!-- Two or three sentences. Link the roadmap item or issue this addresses. -->

## How it was verified
- Tests added: <!-- list -->; failing before this change: <!-- which -->
- Commands run and results: <!-- e.g. tests/run_all.sh -> 24 pytest, 17 C unit, 10 integration passed -->
- Code size, if `runtime/` changed (`tests/size/measure_size.sh`): <!-- config: before -> after -->

## Interface or format changes
<!-- Ports interface, public API, wire format, CLI flags. Write "none" if none. -->

## Not run here
<!-- What needs CI, Linux or hardware to check. -->

## Follow-ups
<!-- Things noticed but deliberately left out. -->

## Checklist
- [ ] Tests written first; `tests/run_all.sh` and `SAN=1 tests/run_all.sh` pass
- [ ] `tests/lint/run_lint.sh` passes
- [ ] Code size checked if `runtime/` changed
- [ ] Affected documentation updated
- [ ] Line added to `CHANGELOG.md` under "Unreleased"
- [ ] No private or confidential information (credentials, customer names, internal product details)
