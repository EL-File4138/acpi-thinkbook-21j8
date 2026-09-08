/* SPDX-License-Identifier: GPL-2.0-only */
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif
#include "control.h"
#include "transaction.h"

static int write_ack(struct tb21j8_transaction *state, unsigned int payload)
{
	unsigned int ack = 0;
	int ret = state->write(state->context, payload, &ack);

	if (ret)
		return ret;
	return ack == 0xac ? 0 : -EIO;
}

int tb21j8_reset(struct tb21j8_transaction *state)
{
	int ret;

	if (!state || !state->write)
		return -EINVAL;
	ret = write_ack(state, 0x64);
	state->recovery_error = ret;
	state->applied_valid = 0;
	if (ret) {
		state->mode = TB21J8_FAULT;
		return ret;
	}
	state->possibly_manual = 0;
	state->applied[0] = 0;
	state->applied[1] = 0;
	state->mode = TB21J8_AUTOMATIC;
	return 0;
}

int tb21j8_set_pair(struct tb21j8_transaction *state,
		    unsigned int first_rpm, unsigned int second_rpm)
{
	unsigned int payload[2], i;
	int applied[2], ret;

	if (!state || !state->write)
		return -EINVAL;
	applied[0] = tb21j8_target(0, first_rpm, &payload[0]);
	applied[1] = tb21j8_target(1, second_rpm, &payload[1]);
	if (applied[0] < 0 || applied[1] < 0)
		return -EINVAL;
	state->operation_error = 0;
	state->recovery_error = 0;
	/* Establish known ownership before a fresh or failed session. */
	if (state->mode == TB21J8_UNKNOWN || state->mode == TB21J8_FAULT) {
		ret = tb21j8_reset(state);
		if (ret) {
			state->operation_error = ret;
			return ret;
		}
	}
	state->requested[0] = first_rpm;
	state->requested[1] = second_rpm;
	for (i = 0; i < 2; i++) {
		/* A transport error cannot prove that the setter did not apply. */
		state->possibly_manual = 1;
		state->applied_valid = 0;
		ret = write_ack(state, payload[i]);
		if (ret) {
			state->operation_error = ret;
			tb21j8_reset(state);
			return ret;
		}
		state->applied[i] = (unsigned int)applied[i];
	}
	state->applied_valid = 1;
	state->mode = TB21J8_MANUAL;
	return 0;
}
