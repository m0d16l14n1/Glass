/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_NVME_SLEEP_CORE_H
#define NTASI_APPLE_NVME_SLEEP_CORE_H

/*
 * The ANS side of a SoC sleep: AppleNvme's half of the SoC sleep gate's ANS role
 * (include/AppleSocSleepGate.h). It follows the Linux T8142 driver (apple.c, the generic
 * needs_ioq_registers path): the device suspend flushes, quiesces and sends the shutdown
 * notification with SHN = 3 and CC.EN kept, and leaves RTKit running and SART open. Aura then
 * checks the controller at the commit (CSTS.SHST complete), idles the firmware and clears the
 * run bit (its hv_s2r_ans.c). The way back starts from what Aura left: a run bit still set
 * means nothing touched ANS and a controller reset is enough; a clear one means the firmware
 * was idled and maybe powered off, so SART goes back in, then the run bit, then RTKit, then the
 * controller.
 *
 * Failure modes, each answered below by the number:
 *
 * Park (the device suspend):
 *  P1. I/O still in flight at the shutdown notification: lost writes. The caller drains its
 *      queues and flushes before it parks; the park refuses a controller that is not started.
 *  P2. A controller that is not up (never started, or CC.EN clear): NOT_ENABLED, nothing written.
 *  P3. The controller reports a fatal status (CSTS.CFS) before or during the shutdown: FATAL.
 *  P4. The shutdown never completes: TIMEOUT after the poll budget. The I/O queues are gone
 *      either way once SHN is written, so the controller says so (io_queues_created false): a
 *      full stop after a failed park must not send admin commands to a shut-down controller.
 *  P5. The wrong shutdown: Aura's check wants SHN = 3 (both bits) with CC.EN set, as Linux's
 *      sleep_shn on T8132/T8140/T8142. The park writes exactly that and keeps every other CC bit.
 *  P6. Firmware messages during the wait (syslog, ioreport) go unanswered and the firmware
 *      stalls. The park services RTKit on every poll.
 *  P7. The firmware is not running (crashed, or stopped by someone): NOT_RUNNING; Aura's check
 *      would refuse it as NOT_RUNNING too.
 *  P8. A message waits in the mailbox when the vote goes: Aura refuses BUSY at every try. The
 *      park services RTKit once more after SHST and refuses BUSY itself.
 *  P9. A second park while parked: nothing written, the first park's report stays.
 *  P10. A refusal after the shutdown notification (P3, P4, P7, P8): the firmware may be fine but
 *      the controller has no queues left, and I/O sent to it never ends. The caller asks
 *      ntasi_ans_sleep_needs_restart and starts the controller again before it takes I/O.
 *  Any refusal leaves the role up: the caller votes only on PARK_OK.
 *
 * Return (the device resume), after AppleSocSleepMemberStarting has revoked the allowance:
 *  R1. A return without a park: NOT_PARKED; the caller's ordinary start runs.
 *  R2. The run bit still set: Aura never stopped ANS (no SoC sleep, or a refusal before its
 *      stop). CONTROLLER: the controller start's own disable/enable resets it; RTKit, SART and
 *      PMGR are not touched.
 *  R3. The run bit clear: Aura idled the firmware and the SoC may have powered it off. RTKIT:
 *      never a PMGR reset (ps_ans2 resets SError on T8142); SART first, then the run bit, then
 *      the RTKit boot (HELLO), then the controller.
 *  R4. A saved SART slot now holds a different armed entry: SART_CONFLICT before any SART write;
 *      nothing is restarted and the park stands, so the caller drops it and stops in full (R8).
 *  R5. SART kept its entries (no power loss): equal entries are not written again.
 *  R6. The driver's own SART grants are not saved: the RTKit boot grants its buffers again, and
 *      a replayed grant would be read as protected at the next start and leak a slot per sleep.
 *  R7. Owned grants still armed on the RTKIT path (power kept): they are revoked with the
 *      replay (after its conflict check, before its writes), while the firmware is halted, for
 *      the same reason as R6.
 *  R8. A full stop (shutdown, hibernation, adapter stop, bus reset) while parked: the caller
 *      revokes first (Starting) and drops the park (ntasi_ans_sleep_forget), then stops in full.
 *  R9. The adapter stop StorPort sends right after the power-down that parked: it belongs to that
 *      power-down, and a full stop there ends the park and its vote at once, so no SoC sleep is
 *      ever allowed and every idle period costs a full stop and a cold start of the firmware.
 *      Linux keeps the RTKit session for every sleep that is not a power-off. The first stop
 *      after a runtime power-down keeps what that power-down left (the park, or a role that
 *      stayed up after a refusal); the next one is a real stop (R8). Any other power request, a
 *      return and a dropped park end the expectation, so it cannot swallow a later stop.
 *
 * No function here blocks beyond its poll budget, allocates, or touches pageable memory.
 */

#include "AppleNvmeControllerCore.h"
#include "../AppleDart/AppleSartRuntimeCore.h"

enum ntasi_ans_sleep_result {
    NTASI_ANS_SLEEP_OK = 0,
    NTASI_ANS_SLEEP_ERR_ARGUMENT = -1,
    NTASI_ANS_SLEEP_ERR_NOT_ENABLED = -2,  /* P2 */
    NTASI_ANS_SLEEP_ERR_FATAL = -3,        /* P3 */
    NTASI_ANS_SLEEP_ERR_TIMEOUT = -4,      /* P4 */
    NTASI_ANS_SLEEP_ERR_NOT_RUNNING = -5,  /* P7 */
    NTASI_ANS_SLEEP_ERR_BUSY = -6,         /* P8 */
    NTASI_ANS_SLEEP_ERR_NOT_PARKED = -7,   /* R1 */
    NTASI_ANS_SLEEP_ERR_SART_CONFLICT = -8, /* R4 */
};

enum ntasi_ans_sleep_path {
    NTASI_ANS_SLEEP_PATH_NONE = 0,
    NTASI_ANS_SLEEP_PATH_CONTROLLER, /* R2 */
    NTASI_ANS_SLEEP_PATH_RTKIT,      /* R3 */
};

/* What the park needs besides the controller's registers. */
struct ntasi_ans_sleep_ops {
    bool (*cpu_running)(void *opaque);   /* the ASC run bit and status (P7, R2/R3) */
    bool (*mailbox_empty)(void *opaque); /* nothing waits in I2A (P8) */
    void (*service)(void *opaque);       /* answers RTKit (P6, P8) */
};

struct ntasi_ans_sleep {
    bool parked;
    bool stop_due;      /* R9: the stop of a runtime power-down has not come yet */
    int last_park;      /* the last park's result */
    uint32_t cc;        /* CC and CSTS after the park */
    uint32_t csts;
    uint32_t polls;     /* SHST polls the park took */
    uint32_t replayed;  /* SART entries the last return wrote */
    enum ntasi_ans_sleep_path last_path;
    struct ntasi_sart_saved sart;
};

/*
 * The park (P1-P9). The caller has drained and flushed. On OK the controller is shut down with
 * CC.EN kept, the firmware runs with an empty mailbox, and the SART entries in `sart`'s
 * protected set are saved. Anything else: the role stays up, and the caller stops in full.
 */
int ntasi_ans_sleep_park(struct ntasi_ans_sleep *sleep,
                         struct ntasi_ans_controller *controller,
                         struct ntasi_sart_runtime *sart,
                         const struct ntasi_ans_sleep_ops *ops, void *opaque,
                         uint32_t poll_limit);

/*
 * The start of the return (R1-R7): picks the path from the run bit and, on the RTKIT path,
 * revokes the driver's own grants and puts the saved SART entries back. The caller then runs
 * the path: CONTROLLER, the controller start; RTKIT, the run bit, the RTKit boot and the
 * controller start, with no PMGR reset.
 */
int ntasi_ans_sleep_return(struct ntasi_ans_sleep *sleep,
                           struct ntasi_sart_runtime *sart,
                           const struct ntasi_ans_sleep_ops *ops, void *opaque,
                           enum ntasi_ans_sleep_path *path);

/* R8: drops a park without a return. */
void ntasi_ans_sleep_forget(struct ntasi_ans_sleep *sleep);

/* P10: after a refused park, whether the controller must be started again before any I/O. */
bool ntasi_ans_sleep_needs_restart(const struct ntasi_ans_sleep *sleep,
                                   const struct ntasi_ans_controller *controller);

/*
 * R9: every adapter power request says whether it was a runtime power-down whose result the
 * adapter stop after it must keep.
 */
void ntasi_ans_sleep_expect_stop(struct ntasi_ans_sleep *sleep, bool expected);

/* R9: an adapter stop. True once per expected stop: keep the state. False: stop in full. */
bool ntasi_ans_sleep_take_stop(struct ntasi_ans_sleep *sleep);

#endif
