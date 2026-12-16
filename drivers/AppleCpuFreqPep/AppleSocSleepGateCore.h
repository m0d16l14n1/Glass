/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * The PEP's side of include/AppleSocSleepGate.h, without WDK types so the host tests build it.
 * Hvc is AURASTBY (magic in x0, op in x1, answer in x0); the PEP passes the real one, the tests a
 * model of Aura. The failure-mode numbers are the header's.
 */

#include "../../include/AppleSocSleepGate.h"

#define APPLE_SOC_GATE_OP_SOC_ALLOW      4ull
#define APPLE_SOC_GATE_OP_SOC_REVOKE     5ull
#define APPLE_SOC_GATE_OP_SOC_GENERATION 6ull

/* 5: rounds of Evaluate before it gives up and revokes. */
#define APPLE_SOC_GATE_EVALUATE_ROUNDS 8u

typedef uint64_t (*APPLE_SOC_GATE_HVC)(void *Context, uint64_t Op);

/* Zeroes the gate and sets Required (3). The caller fills in the three functions. */
void AppleSocSleepGateInit(APPLE_SOC_SLEEP_GATE *Gate, uint64_t AdtPresent);

/* 1, 5, 7, 8: decide and send op 4 or op 5. Any IRQL, no lock. */
void AppleSocSleepGateEvaluateWith(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context);

/* 5: a driver's op 5. Leaves Sent alone; the driver's Evaluate that follows settles it. */
void AppleSocSleepGateRevokeWith(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context);

/* 10: the op 6 word; 7: also refreshes GenerationValid. */
uint64_t AppleSocSleepGateGenerationWith(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context);

/*
 * 4: Aura accepted ENTER. Clears every vote and opens the epoch; the caller then sends QUERY to the
 * drivers and calls Evaluate.
 */
void AppleSocSleepGateEpochEnter(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context);

/* 11: after Aura's EXIT. */
void AppleSocSleepGateEpochExit(APPLE_SOC_SLEEP_GATE *Gate);
