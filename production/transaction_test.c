/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <errno.h>
#include "transaction.h"

struct fake {
	unsigned int calls[8];
	unsigned int count;
	unsigned int failures;
	unsigned int bad_ack;
};

static int write_fake(void *context, unsigned int payload, unsigned int *ack)
{
	struct fake *fake = context;
	unsigned int call = fake->count++;

	assert(call < 8);
	fake->calls[call] = payload;
	*ack = fake->bad_ack & (1U << call) ? 0 : 0xac;
	return fake->failures & (1U << call) ? -EIO : 0;
}

int main(void)
{
	unsigned int failure;
	struct fake fake = {0};
	struct tb21j8_transaction state = { .write = write_fake, .context = &fake };

	assert(tb21j8_set_pair(&state, 0, 2301) == 0);
	assert(fake.count == 3);
	assert(fake.calls[0] == 0x64);
	assert(fake.calls[1] == 0x61);
	assert(fake.calls[2] == 0x1862);
	assert(state.mode == TB21J8_MANUAL && state.possibly_manual);
	assert(state.requested[1] == 2301 && state.applied[1] == 2400);
	assert(state.applied_valid);
	assert(tb21j8_reset(&state) == 0);
	assert(state.mode == TB21J8_AUTOMATIC && !state.possibly_manual);
	assert(!state.applied_valid);
	for (failure = 0; failure < 3; failure++) {
		struct fake f = { .failures = 1U << failure };
		struct tb21j8_transaction s = { .write = write_fake, .context = &f };

		assert(tb21j8_set_pair(&s, 4600, 0) == -EIO);
		assert(f.count == (failure ? failure + 2 : 1));
		assert(!s.applied_valid);
		assert(s.mode == (failure ? TB21J8_AUTOMATIC : TB21J8_FAULT));
	}
	{
		struct fake f = { .bad_ack = 2, .failures = 4 };
		struct tb21j8_transaction s = { .write = write_fake, .context = &f };

		assert(tb21j8_set_pair(&s, 4600, 4600) == -EIO);
		assert(s.mode == TB21J8_FAULT && s.possibly_manual);
		assert(s.recovery_error == -EIO && s.operation_error == -EIO);
		assert(f.count == 3 && f.calls[2] == 0x64);
	}
	{
		struct fake f = {0};
		struct tb21j8_transaction s = { .write = write_fake, .context = &f };

		assert(tb21j8_set_pair(&s, 4601, 0) == -EINVAL);
		assert(f.count == 0 && s.mode == TB21J8_UNKNOWN);
	}
	return 0;
}
