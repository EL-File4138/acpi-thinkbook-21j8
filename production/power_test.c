/* SPDX-License-Identifier: GPL-2.0-only */
#include "power.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

struct fake {
	struct tb21j8_power_sample state;
	struct tb21j8_power_transaction *owner;
	unsigned int reads, writes, channel[2], value[2];
	unsigned int fail_read, unstable, fail_write, after_write;
	unsigned int drift, drift_after_read;
};

static int read_sample(void *context, struct tb21j8_power_sample *sample)
{
	struct fake *f = context;

	f->reads++;
	if (f->reads == f->fail_read)
		return -EIO;
	*sample = f->state;
	if (f->unstable)
		sample->limit[0] += f->reads & 1U;
	if (f->reads == f->drift_after_read)
		f->state.limit[1]++;
	return 0;
}

static int write_limit(void *context, unsigned int channel, unsigned int value)
{
	struct fake *f = context;

	assert(f->owner->dirty);
	assert(!f->owner->owned);
	assert(f->writes < 2);
	f->channel[f->writes] = channel;
	f->value[f->writes] = value;
	f->writes++;
	if (f->writes == f->fail_write && !f->after_write)
		return -EIO;
	f->state.limit[channel] = value;
	switch (f->drift) {
	case 1: f->state.limit[channel]++; break;
	case 2: f->state.limit[1 - channel]++; break;
	case 3: f->state.ac_online ^= 1; break;
	case 4: f->state.policy.sube ^= 1; break;
	case 5: f->state.policy.gaming ^= 1; break;
	default: break;
	}
	return f->writes == f->fail_write ? -EIO : 0;
}

static void initialize(struct fake *f, struct tb21j8_power_transaction *t)
{
	memset(f, 0, sizeof(*f));
	memset(t, 0, sizeof(*t));
	f->state.limit[0] = 60;
	f->state.limit[1] = 90;
	f->state.ac_online = 1;
	f->state.policy.fcmo = 11;
	f->state.policy.sube = 1;
	f->state.policy.function = 11;
	f->state.policy.mode = 2;
	f->state.policy.flags = TB21J8_POLICY_FLAG_VSTD | TB21J8_POLICY_FLAG_VMMC;
	f->state.policy.smmc = 2;
	f->owner = t;
	t->read = read_sample;
	t->write = write_limit;
	t->context = f;
	t->qualified = 1;
	t->minimum[0] = t->minimum[1] = 10;
	t->maximum[0] = t->maximum[1] = 150;
}

static void invalid_requests(void)
{
	struct fake f;
	struct tb21j8_power_transaction t;
	unsigned int limits[2] = { 70, 100 };
	unsigned int mask;

	initialize(&f, &t);
	assert(tb21j8_power_apply(NULL, 3, limits) == -EINVAL);
	assert(tb21j8_power_apply(&t, 3, NULL) == -EINVAL);
	for (mask = 0; mask < 8; mask++) {
		if (mask && !(mask & ~3U))
			continue;
		assert(tb21j8_power_apply(&t, mask, limits) == -EINVAL);
	}
	t.qualified = 0;
	assert(tb21j8_power_apply(&t, 3, limits) == -EOPNOTSUPP);
	t.qualified = 2;
	assert(tb21j8_power_apply(&t, 3, limits) == -EOPNOTSUPP);
	t.qualified = 1;
	t.dirty = 1;
	assert(tb21j8_power_apply(&t, 3, limits) == -EBUSY);
	t.dirty = 0;
	limits[0] = 9;
	assert(tb21j8_power_apply(&t, 3, limits) == -EINVAL);
	limits[0] = 151;
	assert(tb21j8_power_apply(&t, 3, limits) == -EINVAL);
	limits[0] = 70;
	limits[1] = 69;
	assert(tb21j8_power_apply(&t, 3, limits) == -EINVAL);
	limits[1] = 100;
	t.maximum[1] = 4096;
	assert(tb21j8_power_apply(&t, 1, limits) == -EINVAL);
	t.maximum[1] = 9;
	assert(tb21j8_power_apply(&t, 1, limits) == -EINVAL);
	assert(!f.reads && !f.writes);
	/* Single-channel request violating CPL2 >= CPL1 is rejected without writing. */
	initialize(&f, &t);
	limits[0] = 95;
	assert(tb21j8_power_apply(&t, 1, limits) == -EINVAL);
	assert(!f.writes && !t.dirty);
	limits[1] = 55;
	assert(tb21j8_power_apply(&t, 2, limits) == -EINVAL);
	assert(!f.writes && !t.dirty);
}

static void success_paths(void)
{
	struct fake f;
	struct tb21j8_power_transaction t;
	unsigned int limits[2] = { 70, 100 }, mask;

	for (mask = 1; mask <= 3; mask++) {
		initialize(&f, &t);
		assert(!tb21j8_power_apply(&t, mask, limits));
		assert(!t.dirty && t.owned && t.observed_valid);
		assert(t.before.limit[0] == 60 && t.before.limit[1] == 90);
		assert(t.observed.limit[0] == (mask & 1 ? 70U : 60U));
		assert(t.observed.limit[1] == (mask & 2 ? 100U : 90U));
		assert(f.writes == (mask == 3 ? 2U : 1U));
		assert(f.reads == 2 + f.writes * 2);
		assert(f.channel[0] == (mask & 1 ? 0U : 1U));
		if (mask == 3)
			assert(f.channel[1] == 1);
		assert(!tb21j8_power_apply(&t, mask, limits));
		assert(f.writes == (mask == 3 ? 2U : 1U));
	}
	initialize(&f, &t);
	limits[0] = 10;
	limits[1] = 150;
	assert(!tb21j8_power_apply(&t, 3, limits));
	assert(f.value[0] == 10 && f.value[1] == 150);
	/* Raising CPL1 above current CPL2 writes CPL2 first, then CPL1. */
	initialize(&f, &t);
	f.state.limit[0] = 70;
	f.state.limit[1] = 85;
	limits[0] = 95;
	limits[1] = 115;
	assert(!tb21j8_power_apply(&t, 3, limits));
	assert(f.writes == 2);
	assert(f.channel[0] == 1 && f.value[0] == 115);
	assert(f.channel[1] == 0 && f.value[1] == 95);
}

static void uncertain_completion(void)
{
	struct fake f;
	struct tb21j8_power_transaction t;
	unsigned int limits[2] = { 70, 100 }, position, after;

	for (position = 1; position <= 2; position++) {
		for (after = 0; after <= 1; after++) {
			initialize(&f, &t);
			f.fail_write = position;
			f.after_write = after;
			assert(tb21j8_power_apply(&t, 3, limits) == -EIO);
			assert(t.dirty && !t.owned && t.observed_valid);
			assert(t.operation_error == -EIO);
			assert(f.writes == position);
			assert(t.observed.limit[position - 1] ==
				(after ? limits[position - 1] : t.before.limit[position - 1]));
			assert(tb21j8_power_apply(&t, 3, limits) == -EBUSY);
			assert(f.writes == position);
			assert(!tb21j8_power_adopt(&t));
			assert(!t.dirty && !t.owned);
			assert(t.operation_error == -EIO && f.writes == position);
		}
	}
}

static void observed_drift(void)
{
	struct fake f;
	struct tb21j8_power_transaction t;
	unsigned int limits[2] = { 70, 100 }, drift;

	for (drift = 1; drift <= 5; drift++) {
		initialize(&f, &t);
		f.drift = drift;
		assert(tb21j8_power_apply(&t, 3, limits) == -EUCLEAN);
		assert(t.dirty && !t.owned && t.observed_valid);
		assert(f.writes == 1);
	}
	/* Foreign writer after initial stable observation; first write cannot
	 * exclude it, but verification sees surviving divergence and stops.
	 */
	initialize(&f, &t);
	f.drift_after_read = 2;
	assert(tb21j8_power_apply(&t, 3, limits) == -EUCLEAN);
	assert(t.dirty && f.writes == 1 && t.observed.limit[1] == 91);
	initialize(&f, &t);
	assert(!tb21j8_power_apply(&t, 3, limits));
	f.state.ac_online = 0;
	assert(tb21j8_power_observe(&t) == -EUCLEAN);
	assert(!t.owned && t.dirty && t.observed_valid && f.writes == 2);
	assert(!tb21j8_power_adopt(&t));
	assert(!t.dirty && !t.owned && f.writes == 2);
}

static void observation_failures(void)
{
	struct fake f;
	struct tb21j8_power_transaction t;
	unsigned int limits[2] = { 70, 100 }, position;

	for (position = 1; position <= 6; position++) {
		initialize(&f, &t);
		f.fail_read = position;
		assert(tb21j8_power_apply(&t, 3, limits) == -EIO);
		assert(t.operation_error == -EIO);
		assert(f.writes == (position <= 2 ? 0U : position <= 4 ? 1U : 2U));
		assert(t.dirty == (position > 2));
	}
	initialize(&f, &t);
	f.unstable = 1;
	assert(tb21j8_power_apply(&t, 3, limits) == -EAGAIN);
	assert(f.reads == 4 && !f.writes && !t.observed_valid);
	initialize(&f, &t);
	f.state.limit[1] = 4096;
	assert(tb21j8_power_apply(&t, 3, limits) == -EINVAL);
	assert(f.reads == 1 && !f.writes);
	initialize(&f, &t);
	f.state.ac_online = 2;
	assert(tb21j8_power_adopt(&t) == -EINVAL);
	initialize(&f, &t);
	f.state.policy.sube = 2;
	assert(tb21j8_power_adopt(&t) == -EINVAL);
	initialize(&f, &t);
	assert(!tb21j8_power_apply(&t, 3, limits));
	f.fail_read = f.reads + 1;
	assert(tb21j8_power_observe(&t) == -EIO);
	assert(!t.owned && t.dirty && !t.observed_valid);
	f.unstable = 1;
	assert(tb21j8_power_adopt(&t) == -EAGAIN);
	assert(t.dirty && !t.observed_valid && f.writes == 2);
}

static void lifecycle_invalidation(void)
{
	struct fake f;
	struct tb21j8_power_transaction t;
	const unsigned int limits[2] = { 70, 100 };

	initialize(&f, &t);
	assert(!tb21j8_power_apply(&t, 3, limits));
	tb21j8_power_invalidate(&t, -EHOSTDOWN);
	assert(!t.owned && t.dirty && !t.observed_valid);
	assert(t.observation_error == -EHOSTDOWN && f.writes == 2);
	assert(tb21j8_power_apply(&t, 3, limits) == -EBUSY);
	assert(!tb21j8_power_adopt(&t));
	assert(!t.dirty && !t.owned && t.observed_valid && f.writes == 2);
	tb21j8_power_invalidate(&t, -ENODEV);
	assert(!t.dirty && !t.owned && !t.observed_valid);
	t.dirty = 1;
	tb21j8_power_invalidate(&t, -ESHUTDOWN);
	assert(t.dirty && f.writes == 2);
	tb21j8_power_invalidate(NULL, -EIO);
}

int main(void)
{
	invalid_requests();
	success_paths();
	uncertain_completion();
	observed_drift();
	observation_failures();
	lifecycle_invalidation();
	puts("power transaction tests passed (mock transport only)");
	return 0;
}
