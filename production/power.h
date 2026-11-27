/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_POWER_H
#define TB21J8_POWER_H
#include "policy.h"

/* On 21J8 / LNVNB161216 / LRCN52WW / EC 1.46, WMI getter/setter values are
 * qualified integer watts matching intel-rapl-mmio:0 (PACKAGE_POWER_LIMIT
 * 1/8 W hardware fields at GMHB()+0x59a0/+4). Bounds below reflect the
 * observed native firmware envelope with CPL2 >= CPL1 enforced.
 */
#define TB21J8_POWER_CPL1_MIN 35U
#define TB21J8_POWER_CPL1_MAX 95U
#define TB21J8_POWER_CPL2_MIN 35U
#define TB21J8_POWER_CPL2_MAX 115U
struct tb21j8_power_sample {
	unsigned int limit[2];
	unsigned int ac_online;
	struct tb21j8_policy policy;
};

struct tb21j8_power_transaction {
	int (*read)(void *context, struct tb21j8_power_sample *sample);
	int (*write)(void *context, unsigned int channel, unsigned int value);
	void *context;
	unsigned int qualified, minimum[2], maximum[2];
	unsigned int dirty, observed_valid, owned;
	struct tb21j8_power_sample before, observed, expected;
	int operation_error, observation_error;
};

/* Caller holds the common owner/I/O lock, retains transport lifetime, and drains
 * writers before adoption. Firmware/NPCF is not excluded by that Linux lock.
 * Samples are historical observations, not proof of continuing ownership.
 * Every uncertain write remains dirty, even if observation matches its target.
 * No automatic rollback or reassertion against another owner is performed.
 */
int tb21j8_power_apply(struct tb21j8_power_transaction *t,
		      unsigned int mask, const unsigned int limits[2]);
int tb21j8_power_observe(struct tb21j8_power_transaction *t);
int tb21j8_power_adopt(struct tb21j8_power_transaction *t);
/* A lifecycle/owner boundary invalidates historical observation without writes.
 * Dirty ownership cannot silently disappear; only explicit adoption clears it.
 */
void tb21j8_power_invalidate(struct tb21j8_power_transaction *t, int error);
#endif
