---
name: Platform port
about: Propose or request a port to a new MCU, RTOS or flash device
labels: port
---

**Target**
- MCU or SoC, and RTOS or SDK (with version):
- Where the model slots live: internal flash / external flash / other

**Flash characteristics**
- Erase unit (sector or page size):
- Write unit (minimum program size and alignment):
- Can the slots be memory-mapped for reading?
- How the active-slot marker would be stored (flash record, settings, NVS):

**Patch delivery**
- Transport (BLE, LoRaWAN, Wi-Fi, serial, ...) and where the patch is staged:

**Testing**
- Can you run the port on hardware? Which board?

**Anything else**
<!-- Existing code, constraints, or links. -->
