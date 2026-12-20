/**
 * @file tmd_conformance.h
 * @brief Port-conformance check: link tmd_conformance.c and the TinyMLDelta
 *        core with a port, and call tmd_conformance_run() on the target.
 *
 * It checks what the core relies on: the layout rules, erase, program and read
 * on the model slots, the port's CRC-32 if it has one, the slot flip, and one
 * full apply of a patch it builds itself; tmd_conformance_persist() checks
 * over three boots that the flip survives a reset. See docs/porting-guide.md.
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
 *        <reason>", "SKIP <check>: <reason>" or the summary. The line has no
 *        trailing newline.
 */
typedef void (*tmd_conformance_report_fn)(const char* line);

/**
 * @brief Run every check against tmd_ports() and tmd_layout().
 *
 * @param report Called once per line of the report; may be NULL.
 * @return The number of failed checks; 0 means the port conforms.
 */
int tmd_conformance_run(tmd_conformance_report_fn report);

/**
 * @brief One stage of the check that the slot flip survives a reset.
 *
 * Run stage 1, reset the device (power off and on, so nothing in RAM
 * survives), run stage 2, reset again, run stage 3. Stage 1 makes slot 1
 * active; stage 2 expects slot 1 and makes slot 0 active; stage 3 expects
 * slot 0. It does not erase or write the model slots.
 *
 * @param stage  1, 2 or 3.
 * @param report Called with one line, "PASS persist <stage>: ..." or
 *               "FAIL persist <stage>: <reason>"; may be NULL.
 * @return 0 if the stage passed, 1 if not.
 */
int tmd_conformance_persist(int stage, tmd_conformance_report_fn report);

#ifdef __cplusplus
}
#endif

#endif /* TMD_CONFORMANCE_H_ */
