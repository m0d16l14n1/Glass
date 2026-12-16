/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * The SoC sleep gate: how Glass drivers tell AppleCpuFreqPep that their hardware is stopped, so the
 * PEP may tell Aura (AURASTBY op 4, SOC_ALLOW) that the SoC may sleep during Modern Standby.
 *
 * Aura sleeps the SoC only from a whole freeze (every vCPU idle) inside a standby epoch, and only
 * while the guest allows it. A SoC sleep cuts power to every coprocessor and controller; a driver
 * that still runs its hardware then loses it under its feet (ANS: lost writes).
 *
 * Failure modes, each answered below by the number:
 *
 *  1. ALLOW while a device runs. The PEP sends op 4 only when every required role voted "down",
 *     and a driver votes down only after its hardware stopped.
 *  2. A driver that never votes (not converted yet, not loaded, failed to start). Its role stays
 *     "up", so the gate stays shut. Nothing is inferred from silence.
 *  3. The required set shrinks with who showed up. It does not: it is every role whose node the
 *     ADT has (AppleSocSleepGateRequired), whether a driver attached or not. No ANS in the ADT means
 *     the probe is broken, so nothing is required and nothing is allowed.
 *  4. A stale "down" from a driver that went away (update, rollback, removal). Detach clears the
 *     bit; the PEP also clears every vote at the start of each standby epoch and asks the attached
 *     drivers to say again what is stopped (APPLE_SOC_SLEEP_GATE_QUERY).
 *  5. A driver restarts while the PEP is sending op 4. The driver clears its bit, then sends op 5
 *     itself (Revoke), then asks the PEP to look again. The PEP reads Seq before it decides and
 *     again after op 4; if a vote moved, it decides again, which sends op 5. Until then the PEP's
 *     own thread runs, so no whole freeze and no sleep can happen in between.
 *  6. Votes from any IRQL (StorPort stop/restart may run at DIRQL). Votes are atomic operations on
 *     one nonpaged word; Evaluate, Revoke and Generation take no lock, touch no pageable memory,
 *     registry or file, and end in at most two HVCs.
 *  7. An Aura without the SoC sleep (no op 6 answer, bit 63 clear). The PEP never sends op 4.
 *  8. Aura refuses op 4 (no standby epoch, cannot commit). The PEP counts it as not sent and tries
 *     again on the next vote or epoch.
 *  9. No PEP, or no Aura. No gate is published, so drivers have nobody to vote to, and no HVC is
 *     made by a driver at all: Revoke and Generation are the PEP's functions, published only when
 *     Aura answered.
 * 10. A driver cannot tell whether its device lost power. It keeps the Generation word from its
 *     down vote; AppleSocSleepGateUp compares it with the one after the revoke and says "cold"
 *     when they differ or either is not valid.
 * 11. The standby epoch ends (EXIT). Aura drops the allowance itself; the PEP forgets it sent one.
 * 12. Evaluate runs while the boot disk is stopped. See 6: counters only, written out later at
 *     PASSIVE_LEVEL by the PEP.
 *
 * The protocol, all at PASSIVE_LEVEL except the vote helpers:
 *  - The PEP creates \Callback\AppleSocSleepGate, registers on it, and notifies
 *    (APPLE_SOC_SLEEP_GATE_ANNOUNCE, gate) once it is ready.
 *  - A driver opens the same object (Create = TRUE, as it may come first), registers on it, then
 *    notifies (APPLE_SOC_SLEEP_GATE_HELLO, &gatePointer); the PEP fills the pointer in.
 *  - At each epoch start the PEP notifies (APPLE_SOC_SLEEP_GATE_QUERY, gate); a driver whose
 *    hardware is stopped votes down again from its callback.
 *  - The gate is a static of the PEP, which never unloads, so the pointer stays valid.
 *  - A driver that unloads votes up (if down) and unregisters.
 */

#include <stdint.h>

#define APPLE_SOC_SLEEP_GATE_CALLBACK_NAME L"\\Callback\\AppleSocSleepGate"
#define APPLE_SOC_SLEEP_GATE_VERSION       1u

/* Argument1 of ExNotifyCallback; Argument2 is the gate (ANNOUNCE, QUERY) or APPLE_SOC_SLEEP_GATE ** (HELLO). */
#define APPLE_SOC_SLEEP_GATE_ANNOUNCE ((void *)(uintptr_t)0x47415445u) /* "GATE" */
#define APPLE_SOC_SLEEP_GATE_HELLO    ((void *)(uintptr_t)0x48454c4fu) /* "HELO" */
#define APPLE_SOC_SLEEP_GATE_QUERY    ((void *)(uintptr_t)0x51554552u) /* "QUER" */

/*
 * Roles: the coprocessors Aura's T8142 sleep needs stopped or handed over by their owner, by the
 * ADT node name under /arm-io that Aura's hv_soc_sleep.c resolves too. PMP is Aura's own, so it has
 * no role here.
 */
enum apple_soc_sleep_role {
    APPLE_SOC_ROLE_ANS = 0,  /* "ans":     AppleNvme */
    APPLE_SOC_ROLE_MTP,      /* "mtp":     AppleMtpHid */
    APPLE_SOC_ROLE_AOP,      /* "aop":     AppleAopBus */
    APPLE_SOC_ROLE_SMC,      /* "smc":     AppleSmc */
    APPLE_SOC_ROLE_SEP,      /* "sep":     the SEP owner */
    APPLE_SOC_ROLE_DCP,      /* "dcp":     AppleDcp */
    APPLE_SOC_ROLE_DCPEXT0,  /* "dcpext0": the external display owner */
    APPLE_SOC_ROLE_DCPEXT1,  /* "dcpext1" */
    APPLE_SOC_ROLE_GPU,      /* "gfx-asc": AppleAgxWddm */
    APPLE_SOC_ROLE_COUNT,
};

#define APPLE_SOC_ROLE_BIT(r) (1ull << (unsigned)(r))
#define APPLE_SOC_ROLE_ALL    (APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_COUNT) - 1ull)

/* The ADT node of each role, under /arm-io; same order as the enum. */
#define APPLE_SOC_ROLE_ADT_NAMES                                                     \
    { "ans", "mtp", "aop", "smc", "sep", "dcp", "dcpext0", "dcpext1", "gfx-asc" }

/* AURASTBY op 6 (SOC_GENERATION): bit 63 valid, the rest counts the SoC sleeps of this boot. */
#define APPLE_SOC_SLEEP_GEN_VALID (1ull << 63)

typedef struct apple_soc_sleep_gate APPLE_SOC_SLEEP_GATE;

struct apple_soc_sleep_gate {
    uint32_t Version;            /* APPLE_SOC_SLEEP_GATE_VERSION */
    uint32_t Size;               /* sizeof(APPLE_SOC_SLEEP_GATE) */
    volatile uint64_t Down;      /* 1, 4: a bit per role whose hardware is stopped */
    volatile uint64_t Seq;       /* 5: grows on every vote */
    /* 5, 6: the PEP looks again; any IRQL. */
    void (*Evaluate)(APPLE_SOC_SLEEP_GATE *Gate);
    /* 5, 9: op 5, no SoC sleep from now on until the PEP allows again; any IRQL. */
    void (*Revoke)(APPLE_SOC_SLEEP_GATE *Gate);
    /* 10: the op 6 word; any IRQL. */
    uint64_t (*Generation)(APPLE_SOC_SLEEP_GATE *Gate);
    /* The PEP's own state below; drivers do not touch it. */
    uint64_t Required;           /* 3 */
    volatile uint32_t EpochActive;
    volatile uint32_t GenerationValid;
    volatile uint32_t Sent;      /* the PEP believes Aura holds its op 4 */
    volatile uint32_t Allows;    /* op 4 accepted */
    volatile uint32_t Refusals;  /* 8 */
    volatile uint32_t Revokes;   /* op 5 by the PEP */
    volatile uint32_t DriverRevokes;
    volatile uint32_t Rechecks;  /* 5 */
    volatile uint64_t LastAllowRet;
};

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define APPLE_SOC_GATE_OR64(p, v)  ((uint64_t)_InterlockedOr64((volatile __int64 *)(p), (__int64)(v)))
#define APPLE_SOC_GATE_AND64(p, v) ((uint64_t)_InterlockedAnd64((volatile __int64 *)(p), (__int64)(v)))
#define APPLE_SOC_GATE_INC64(p)    ((uint64_t)_InterlockedIncrement64((volatile __int64 *)(p)))
#define APPLE_SOC_GATE_LOAD64(p)   ((uint64_t)_InterlockedOr64((volatile __int64 *)(p), 0))
#else
#define APPLE_SOC_GATE_OR64(p, v)  __atomic_fetch_or((p), (uint64_t)(v), __ATOMIC_SEQ_CST)
#define APPLE_SOC_GATE_AND64(p, v) __atomic_fetch_and((p), (uint64_t)(v), __ATOMIC_SEQ_CST)
#define APPLE_SOC_GATE_INC64(p)    __atomic_add_fetch((p), 1ull, __ATOMIC_SEQ_CST)
#define APPLE_SOC_GATE_LOAD64(p)   __atomic_load_n((p), __ATOMIC_SEQ_CST)
#endif

/* 3: every role the ADT has; nothing when it has no ANS (the probe is broken). */
static inline uint64_t
AppleSocSleepGateRequired(uint64_t AdtPresent)
{
    if ((AdtPresent & APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_ANS)) == 0)
        return 0;
    return AdtPresent & APPLE_SOC_ROLE_ALL;
}

/* 1, 7, 11: the PEP's decision. */
enum apple_soc_sleep_action {
    APPLE_SOC_SLEEP_KEEP = 0,
    APPLE_SOC_SLEEP_ALLOW,
    APPLE_SOC_SLEEP_REVOKE,
};

static inline enum apple_soc_sleep_action
AppleSocSleepGateDecide(uint64_t Required, uint64_t Down, int EpochActive, int GenerationValid, int Sent)
{
    int ok = EpochActive && GenerationValid && Required != 0 && (Down & Required) == Required;

    if (ok && !Sent)
        return APPLE_SOC_SLEEP_ALLOW;
    if (!ok && Sent)
        return APPLE_SOC_SLEEP_REVOKE;
    return APPLE_SOC_SLEEP_KEEP;
}

/*
 * 1, 10: call after the role's hardware stopped (no DMA, no interrupt, coprocessor halted or handed
 * over). Returns the generation to keep for AppleSocSleepGateUp. Any IRQL.
 */
static inline uint64_t
AppleSocSleepGateDown(APPLE_SOC_SLEEP_GATE *Gate, enum apple_soc_sleep_role Role)
{
    uint64_t gen;

    if (Gate == 0 || (unsigned)Role >= APPLE_SOC_ROLE_COUNT)
        return 0;
    gen = Gate->Generation(Gate);
    APPLE_SOC_GATE_OR64(&Gate->Down, APPLE_SOC_ROLE_BIT(Role));
    APPLE_SOC_GATE_INC64(&Gate->Seq);
    Gate->Evaluate(Gate);
    return gen;
}

/*
 * 5, 10: call first on the way back, before anything touches the role's hardware. Returns nonzero
 * when the SoC slept since the down vote (or that cannot be told): restart the device cold.
 * Any IRQL.
 */
static inline int
AppleSocSleepGateUp(APPLE_SOC_SLEEP_GATE *Gate, enum apple_soc_sleep_role Role, uint64_t DownGeneration)
{
    uint64_t now;

    if (Gate == 0 || (unsigned)Role >= APPLE_SOC_ROLE_COUNT)
        return 1;
    APPLE_SOC_GATE_AND64(&Gate->Down, ~APPLE_SOC_ROLE_BIT(Role));
    APPLE_SOC_GATE_INC64(&Gate->Seq);
    Gate->Revoke(Gate);
    Gate->Evaluate(Gate);
    now = Gate->Generation(Gate);
    if ((now & APPLE_SOC_SLEEP_GEN_VALID) == 0 || (DownGeneration & APPLE_SOC_SLEEP_GEN_VALID) == 0)
        return 1;
    return now != DownGeneration;
}
