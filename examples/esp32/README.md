# ESP32 Port (ESP-IDF)

Reference platform port of the TinyMLDelta core for ESP32 / ESP-IDF. It
implements the `tmd_ports_t` / `tmd_layout_t` HAL against the ESP-IDF partition
API, with A/B model slots in a custom flash partition and the active-slot
index in NVS.

> **Reference port — validate on hardware.** This is written against the
> documented ESP-IDF API and structured like the tested POSIX port, but has not
> yet been run on a device. Verify `esp_partition` write/erase alignment and NVS
> behaviour on real hardware before production use. The port-conformance
> program ([docs/porting-guide.md](../../docs/porting-guide.md)) checks the
> flash calls and the slot flip on a development board; the flip under power
> loss needs a separate test, described in the guide.

## Files

| File | Purpose |
|------|---------|
| `tinymldelta_ports_esp32.c` | the `tmd_ports_t` implementation (flash/CRC/slots/log) |
| `partitions.csv` | example partition table with a `tmd_models` data partition |

## Layout

The `tmd_models` partition holds (offsets are partition-relative):

```
[ slot A : 256 KiB ][ slot B : 256 KiB ]
```

Override `TMD_ESP32_SLOT_BYTES` at build time to resize. Slots must be 4 KiB-sector
aligned (the defaults are). If power fails during an update, slot A or B stays
active and intact (the active-slot index is only changed after the new slot
passes the target digest check), and the same patch can be applied again.
On an encrypted partition set `write_block` in the layout to 16.

## Use

```c
#include "tinymldelta.h"

extern bool tmd_esp32_init(void);   // from tinymldelta_ports_esp32.c

void app_main(void) {
    if (!tmd_esp32_init()) { /* partition/NVS error */ return; }

    // ... receive a .tmd patch over BLE / Wi-Fi / MQTT into `patch` ...
    tmd_status_t st = tmd_apply_patch_from_memory(patch, patch_len);
    // on TMD_STATUS_OK the inactive slot holds the new model and is now active.
}
```

## Build (ESP-IDF component)

Add the core + this port to a component's `CMakeLists.txt`:

```cmake
idf_component_register(
    SRCS "tinymldelta_ports_esp32.c"
         "${TINYMLDELTA}/runtime/src/tinymldelta_core.c"
    INCLUDE_DIRS "${TINYMLDELTA}/runtime/include"
    REQUIRES spi_flash nvs_flash esp_partition log)
```

Set the partition table in `menuconfig` → *Partition Table* → *Custom* →
`partitions.csv`.

## Optional features

The core's defaults suit SPI flash. It applies COPY/ADD patches,
PatchGen's default, by erasing the inactive slot and writing it in order. It
rejects positional patches, which need to rewrite bytes in place, before
anything is written, so leave `TMD_FEAT_LEGACY_CHUNKS` at 0.

Enable more via build flags (e.g. in `CMakeLists.txt` `target_compile_definitions`):

- `TMD_FEAT_LZ4TINY=1` — LZ4 ADD payloads (PatchGen `--lz4`), for smaller
  patches; costs a static buffer of `TMD_LZ4_WINDOW` bytes (4 KiB).
- `TMD_FEAT_VERIFY_SIG=1` — require patch authenticity; provide a `verify_patch`
  in the ports table (mbedTLS Ed25519/ECDSA, a secure element, or SUIT/COSE).
  See [../../docs/security.md](../../docs/security.md).
- `TMD_REQUIRE_META=0x06` — reject a patch without the arena and TFLite
  schema version tags, which PatchGen writes for a TFLite model; set
  `TMD_FIRMWARE_ARENA_BYTES` to the application's tensor arena. The default, 0,
  requires none, so a patch without metadata skips the guardrails.
