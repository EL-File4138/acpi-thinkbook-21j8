/* SPDX-License-Identifier: GPL-2.0-only */
#include "power.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

static int sample_valid(const struct tb21j8_power_sample *p)
{
	return p->limit[0] <= 4095 && p->limit[1] <= 4095 && p->ac_online <= 1 &&
		!tb21j8_policy_validate(&p->policy);
}

static int equal(const struct tb21j8_power_sample *a,
		 const struct tb21j8_power_sample *b)
{
	return a->limit[0] == b->limit[0] && a->limit[1] == b->limit[1] &&
		a->ac_online == b->ac_online &&
		!memcmp(&a->policy, &b->policy, sizeof(a->policy));
}

static int collect(struct tb21j8_power_transaction *t,
		   struct tb21j8_power_sample *result)
{
	struct tb21j8_power_sample previous, current;
	unsigned int i;
	int ret;

	memset(&previous, 0, sizeof(previous));
	for (i = 0; i < 4; i++) {
		memset(&current, 0, sizeof(current));
		ret = t->read(t->context, &current);
		if (ret)
			return ret;
		if (!sample_valid(&current))
			return -EINVAL;
		if (i && equal(&previous, &current)) {
			*result = current;
			return 0;
		}
		previous = current;
	}
	return -EAGAIN;
}

static int observe(struct tb21j8_power_transaction *t)
{
	struct tb21j8_power_sample observed;
	int ret;

	t->observed_valid = 0;
	ret = collect(t, &observed);
	t->observation_error = ret;
	if (!ret) {
		t->observed = observed;
		t->observed_valid = 1;
	}
	return ret;
}

void tb21j8_power_invalidate(struct tb21j8_power_transaction *t, int error)
{
	if (!t)
		return;
	if (t->owned)
		t->dirty = 1;
	t->owned = 0;
	t->observed_valid = 0;
	t->observation_error = error;
}

int tb21j8_power_observe(struct tb21j8_power_transaction *t)
{
	int ret;

	if (!t || !t->read)
		return -EINVAL;
	ret = observe(t);
	if (ret) {
		if (t->owned) {
			t->owned = 0;
			t->dirty = 1;
		}
		return ret;
	}
	if (t->owned && !equal(&t->observed, &t->expected)) {
		/* Stop claiming ownership on any policy, AC/DC or limit drift. */
		t->owned = 0;
		t->dirty = 1;
		t->observation_error = -EUCLEAN;
		return -EUCLEAN;
	}
	return 0;
}

int tb21j8_power_adopt(struct tb21j8_power_transaction *t)
{
	int ret;

	if (!t || !t->read)
		return -EINVAL;
	ret = observe(t);
	if (!ret) {
		t->dirty = 0;
		t->owned = 0;
	} else if (t->owned) {
		t->owned = 0;
		t->dirty = 1;
	}
	return ret;
}

int tb21j8_power_apply(struct tb21j8_power_transaction *t,
		      unsigned int mask, const unsigned int limits[2])
{
	struct tb21j8_power_sample expected;
	unsigned int channel, order[2], step;
	unsigned int target[2];
	int ret;

	if (!t || !t->read || !t->write || !limits || !mask || (mask & ~3U))
		return -EINVAL;
	if (t->qualified != 1)
		return -EOPNOTSUPP;
	for (channel = 0; channel < 2; channel++) {
		if (t->minimum[channel] > t->maximum[channel] ||
		    t->maximum[channel] > 4095 ||
		    ((mask & (1U << channel)) &&
		     (limits[channel] < t->minimum[channel] ||
		      limits[channel] > t->maximum[channel])))
			return -EINVAL;
	}
	if (mask == 3 && limits[1] < limits[0])
		return -EINVAL;
	if (t->dirty)
		return -EBUSY;
	t->operation_error = 0;
	ret = tb21j8_power_observe(t);
	if (ret)
		goto error;
	t->before = t->observed;
	target[0] = (mask & 1U) ? limits[0] : t->before.limit[0];
	target[1] = (mask & 2U) ? limits[1] : t->before.limit[1];
	if (target[1] < target[0]) {
		ret = -EINVAL;
		goto error;
	}
	expected = t->before;
	/* Never let intermediate CPL1 exceed CPL2: raise CPL2 first, lower CPL1 first. */
	if (mask == 3 && target[0] > t->before.limit[1]) {
		order[0] = 1;
		order[1] = 0;
	} else {
		order[0] = 0;
		order[1] = 1;
	}
	for (step = 0; step < 2; step++) {
		channel = order[step];
		if (!(mask & (1U << channel)) || expected.limit[channel] == target[channel])
			continue;
		/* Mark uncertainty before dispatch; no ACK-shaped return is assumed. */
		t->dirty = 1;
		t->owned = 0;
		expected.limit[channel] = target[channel];
		ret = t->write(t->context, channel, target[channel]);
		if (ret)
			goto uncertain;
		ret = observe(t);
		if (ret)
			goto uncertain;
		if (!equal(&t->observed, &expected)) {
			ret = -EUCLEAN;
			goto uncertain;
		}
	}
	t->expected = expected;
	t->owned = 1;
	t->dirty = 0;
	return 0;
uncertain:
	/* Refresh evidence only. An error cannot be turned into clean completion. */
	t->operation_error = ret;
	observe(t);
	return ret;
error:
	t->operation_error = ret;
	return ret;
}
