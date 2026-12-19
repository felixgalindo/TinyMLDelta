/**
 * @file tmd_conformance.h
 * @brief Port-conformance check: link tmd_conformance.c and the TinyMLDelta
 *        core with a port, and call tmd_conformance_run() on the target.
 *
 * It checks what the core relies on: the layout rules, erase, program and read
 * on the model slots, the port's CRC-32, the slot flip, and one full apply of
 * a patch it builds itself. See docs/porting-guide.md.
 *
 * It ERASES AND OVERWRITES BOTH MODEL SLOTS and flips the active slot several
 * times; run it on a device whose slots hold nothing you need.
 *
 * License: Apache-2.0
 */
#ifndef TMD_CONFORMANCE_H_
#define TMD_CONFORMANCE_H_

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Receives one line of the report: "PASS <check>", "FAIL <check>:
 *        <reason>" or the summary. The line has no trailing newline.
 */
typedef void (*tmd_conformance_report_fn)(const char* line);

/**
 * @brief Run every check against tmd_ports() and tmd_layout().
 *
 * @param report Called once per line of the report; may be NULL.
 * @return The number of failed checks; 0 means the port conforms.
 */
int tmd_conformance_run(tmd_conformance_report_fn report);

#ifdef __cplusplus
}
#endif

#endif /* TMD_CONFORMANCE_H_ */
