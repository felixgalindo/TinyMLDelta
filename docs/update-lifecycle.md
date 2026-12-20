# Update lifecycle: trial, confirm, revert (design)

Status: proposed for roadmap 4.4, for review before any code. Nothing in this
note is implemented yet.

## The problem

Today the flip ends an update: once the new model passes the target digest
check, its slot becomes active and stays active. The digest proves that the
bytes are the ones PatchGen meant to send. It does not prove that the model
works on this device. Its preprocessing may not match, the sensor may differ
from the training data, or its arena may not fit next to the application. An
application needs to:

1. run the new model;
2. keep it or go back;
3. go back even when the new model crashes the device before the application
   can decide.

A device should also be able to refuse a model older than the one it has
accepted (anti-rollback).

## States

The state belongs to the device, not to a slot:

- **CONFIRMED:** the active slot holds a model that the application accepted,
  or the factory model.
- **TRIAL:** the active slot holds the model the last apply built, not yet
  accepted. The inactive slot holds the last confirmed model.

Each transition is one write of a boot record (see Port, below):

| From | Event | To | What the record changes |
|---|---|---|---|
| CONFIRMED | an apply succeeds | TRIAL | active slot, the new slot's version, `boots_left = TMD_TRIAL_BOOTS` |
| TRIAL | `tmd_confirm()` | CONFIRMED | `min_version` = the active slot's version |
| TRIAL | `tmd_revert()` | CONFIRMED | active slot = the other slot |
| TRIAL | `tmd_boot()`, `boots_left > 0` | TRIAL | `boots_left - 1` |
| TRIAL | `tmd_boot()`, `boots_left == 0` | CONFIRMED | active slot = the other slot |
| TRIAL | an apply | refused, `TMD_STATUS_ERR_STATE` | nothing: building would erase the only confirmed model |

`tmd_boot()` counts boots, not time. A model that crashes the device in a loop
is therefore reverted after `TMD_TRIAL_BOOTS` restarts, without help from the
application. A CONFIRMED boot writes nothing, so the record is written only
while a trial runs.

With `TMD_FEAT_LIFECYCLE=0`, the default, nothing changes: the flip is final,
as today.

## API

```c
typedef enum { TMD_STATE_CONFIRMED = 0, TMD_STATE_TRIAL = 1 } tmd_state_t;

typedef struct {
  tmd_state_t state;
  uint8_t active;       /* 0 = slot A, 1 = slot B */
  uint8_t boots_left;   /* in TRIAL */
  uint32_t version[2];  /* each slot's model version, 0 when unknown */
  uint32_t min_version; /* the confirmed model's; an apply needs a greater one */
} tmd_lifecycle_t;

tmd_status_t tmd_boot(void);    /* once per boot, before the model is loaded */
tmd_status_t tmd_confirm(void); /* TRIAL -> CONFIRMED */
tmd_status_t tmd_revert(void);  /* TRIAL -> CONFIRMED, on the other slot */
tmd_status_t tmd_get_state(tmd_lifecycle_t* out);
```

A new status, `TMD_STATUS_ERR_STATE`, means the call does not fit the state:
an apply during TRIAL, `tmd_confirm()` or `tmd_revert()` while CONFIRMED, any
call before `tmd_boot()`, and every call while the record cannot be read (see
Port). It changes nothing.

## Port

With `TMD_FEAT_LIFECYCLE=1`, the slot marker becomes a small record that the
port stores whole:

```c
/* TMD_RECORD_OK: buf holds the record; TMD_RECORD_NONE: nothing has been
 * stored (a factory device); TMD_RECORD_ERROR: it could not be read. */
tmd_record_t (*record_read)(void* buf, uint32_t len);
bool (*record_write)(const void* buf, uint32_t len);
```

- **Atomic:** `record_write()` follows today's flip contract. After a power loss
  the next `record_read()` returns the old record or the new one, whole:
  never a mix of the two, and never NONE once a record has been written.
- **One write per flip:** the record holds the active slot, so these ports do
  not implement `get_active_slot()` or `set_active_slot()`. Keeping the marker
  next to the record would mean two writes per flip, and those cannot be
  atomic together.
- **Format:** the core adds a format byte and a CRC-32 to the record.
- **No record:** a factory device, where `record_read()` returns NONE, is
  CONFIRMED on slot 0 with every version 0.
- **Fails closed:** a read error, or a record whose format byte or CRC is
  wrong, is not "no record", which would reset `min_version` and the active
  slot. `tmd_boot()` returns `TMD_STATUS_ERR_FLASH` or
  `TMD_STATUS_ERR_INTEGRITY`, and every later call `TMD_STATUS_ERR_STATE`,
  until a record is written again outside the core, by provisioning. The core does not pick a slot;
  the application decides what to run.
- **Migration:** a port moving a device in the field to a lifecycle build makes
  `record_read()` answer from its old marker until the first write.

## Model version and anti-rollback

- **The tag:** a `0x06 MODEL_VERSION` metadata tag, a u32, which PatchGen
  writes with `--model-version N`. Cores without the feature skip it, as they
  skip any unknown tag.
- **What the record keeps:** each slot's version.
- **The rule:** with `TMD_FEAT_ANTI_ROLLBACK=1`, which needs the lifecycle, the
  core refuses a patch before any flash write when it has no version tag or
  when its version is not greater than `min_version`. Greater, not greater or
  equal: `min_version` is the version of the confirmed model, so an equal
  version is not an update.
- **When `min_version` rises:** only on `tmd_confirm()`. A failed trial can
  therefore always go back.
- **What it protects against:** without signed patches (roadmap 4.7),
  anti-rollback guards against mistakes only, not against an attacker. It is
  also only as strong as the record's storage: anyone who can write that flash
  can reset it.

## Power loss

Every transition is one record write, so a power loss leaves the device in the
state before the transition or the one after it. Both states are in the table
above:

- **During an apply:** CONFIRMED on the old model, as today; the next apply
  rebuilds the inactive slot.
- **During `tmd_boot()`:** at most one extra trial boot.
- **During `tmd_confirm()`:** still TRIAL. If boots are left, the next boot
  counts one down and the application confirms again. If none are, the next
  boot reverts to the confirmed model, which is safe but drops the update
  until it is applied again. With `TMD_TRIAL_BOOTS=1` none are left by then:
  the first boot on the new model used the only one.
- **During `tmd_revert()`:** TRIAL or CONFIRMED, both on a complete model.

Tests: the fault simulator (`tests/c/run_fault_tests.sh`) cuts power at each
write of each transition on the NOR port. After each cut, a simulated reboot
must find one of the two states.

## Base-anchored mode

The rules above assume that the inactive slot holds the last confirmed model,
the one to go back to. Base-anchored mode (roadmap 4.6) keeps an immutable
base in one slot instead, and builds every variant in the other, so the
fallback is always the base:

- `tmd_confirm()` raises `min_version` but does not make the variant a
  fallback; `tmd_revert()` and a boot count that runs out go back to the base.
- An apply during TRIAL may build over the trial variant, since the base is
  untouched, so the refusal in the table does not apply.
- The record needs one more field: which slot holds the base.

This note does not design that mode. The record's format byte leaves room for
it, so it should not need a second port interface.

## Also in the change

- **Diagram:** `docs/diagrams/update-lifecycle.drawio.svg` gets the state
  machine above in place of its planned trial step.
- **Size:** a `lifecycle` configuration in `tests/size/measure_size.sh`, with
  its own code and stack budget.
- **Zephyr:** the module's port stores the record as a settings entry.

## Questions for review

1. **`TMD_TRIAL_BOOTS` default.** The proposal is 1: one more boot on the new
   model, then a revert unless it has been confirmed. MCUboot's test swap
   works the same way.
2. **`tmd_revert()` after confirm**, while the inactive slot still holds the
   previous model. The proposal is no: once a model is confirmed, the inactive
   slot is only the next build area, and anti-rollback would refuse it anyway.
3. **An apply during TRIAL.** The proposal is to refuse it. The alternative is
   to build over the confirmed model, which leaves no model to go back to.
4. **The record replacing `get_active_slot()` and `set_active_slot()`** when
   the feature is on. The alternative is two separate writes, which cannot be
   atomic together.
5. **Versions as plain u32 counters.** The proposal is the u32 tag above,
   compared with "greater than". Semantic versions would need a comparison
   rule in the core and a wider tag.
6. **Base-anchored mode.** The proposal is to add it later as a record field
   and a rule change, as sketched above, not to design it now.
