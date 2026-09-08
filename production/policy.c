/* SPDX-License-Identifier: GPL-2.0-only */
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif
#include "policy.h"

int tb21j8_policy_validate(const struct tb21j8_policy *policy)
{
	if (!policy || policy->fcmo > 255 || policy->sube > 1 ||
	    policy->function > 15 || policy->mode > 15 ||
	    policy->flags & ~TB21J8_POLICY_FLAGS || policy->gaming > 1 ||
	    policy->smyh > 255 || policy->smmc > 255 || policy->saim > 255)
		return -EINVAL;
	return 0;
}

int tb21j8_policy_status(const struct tb21j8_policy *policy,
			 unsigned long long normal, unsigned long long gaming)
{
	unsigned int mode = 15;
	unsigned long long expected;
	int ret = tb21j8_policy_validate(policy);

	if (ret)
		return ret;
	switch (policy->function) {
	case 3: mode = policy->smyh; break;
	case 11: mode = policy->smmc; break;
	case 13: mode = policy->saim; break;
	}
	if (mode > 15 || policy->mode != mode)
		return -EUCLEAN;
	expected = ((unsigned long long)policy->flags << 16) |
		(mode << 12) | (policy->function << 8) | 1;
	if (normal != expected)
		return -EUCLEAN;
	expected = ((unsigned long long)policy->gaming << 16) |
		(15U << 12) | (policy->function << 8) | 1;
	return gaming == expected ? 0 : -EUCLEAN;
}

int tb21j8_policy_command(unsigned int function, unsigned int mode,
			  unsigned int enable, unsigned int *command)
{
	/* AML checks intelligent mode after mutating flags: reject bad pairs here. */
	if (!command || enable > 1)
		return -EINVAL;
	if (function == 11) {
		if (mode != 2 && mode != 3 && mode != 15)
			return -EINVAL;
	} else if (function >= 4 && function <= 8) {
		if (mode != 15)
			return -EINVAL;
	} else if (function == 13) {
		if ((enable && mode != 1 && mode != 2) || (!enable && mode != 15))
			return -EINVAL;
	} else {
		return -EOPNOTSUPP;
	}
	*command = 1 | (function << 12) | (mode << 16) | (enable << 20);
	return 0;
}

int tb21j8_gaming_command(unsigned int enable, unsigned int *command)
{
	if (!command || enable > 1)
		return -EINVAL;
	*command = 0x000f100bU | (enable << 20);
	return 0;
}

/*
 * Canonical clean states follow the documented DYTC semantics and the
 * validated canonical-profile captures (DISCOVERY_DIGEST.md; INVESTIGATION.md
 * profile mapping and snapshot research): MMC SET sets VMMC with SMMC and the
 * effective state resolves SMMC 2 with SUBE cleared to FCMO 1 and set to
 * FCMO 0x0b, SMMC 3 to FCMO 2; the VAQM branch yields function 6, mode 0x0f
 * and FCMO 4. Reset 0x1ff clears the normal flags VFBC, VMYH, VSTP, VAPM,
 * VAQM, VIEP, VIBS, VAAA, VMMC and VAIM, plus SMYH and SAIM, and restores
 * SMMC 0x0f with function 0, mode 0x0f, FCMO 0. Gaming, VSTD and SUBE survive
 * reset, so reset alone does not prove canonical balanced state. VSTD is free;
 * every other latent bit, gaming, or a stale hidden mode stays CUSTOM.
 */
static int profile_matches(const struct tb21j8_policy *policy,
			   unsigned int fcmo, unsigned int function,
			   unsigned int mode, unsigned int smmc,
			   unsigned int flags, int sube)
{
	if (policy->fcmo != fcmo || policy->function != function ||
	    policy->mode != mode || policy->smmc != smmc)
		return 0;
	if (policy->gaming || policy->smyh || policy->saim)
		return 0;
	if ((policy->flags & ~TB21J8_POLICY_FLAG_VSTD) != flags)
		return 0;
	if (sube >= 0 && policy->sube != (unsigned int)sube)
		return 0;
	return 1;
}

enum tb21j8_profile tb21j8_profile_classify(const struct tb21j8_policy *policy)
{
	if (tb21j8_policy_validate(policy))
		return TB21J8_PROFILE_CUSTOM;
	if (profile_matches(policy, 2, 0x0b, 3, 3,
			    TB21J8_POLICY_FLAG_VMMC, -1))
		return TB21J8_PROFILE_LOW_POWER;
	if (profile_matches(policy, 4, 6, 0x0f, 0x0f,
			    TB21J8_POLICY_FLAG_VAQM, -1))
		return TB21J8_PROFILE_QUIET;
	if (profile_matches(policy, 0, 0, 0x0f, 0x0f, 0, -1))
		return TB21J8_PROFILE_BALANCED;
	if (profile_matches(policy, 1, 0x0b, 2, 2,
			    TB21J8_POLICY_FLAG_VMMC, 0))
		return TB21J8_PROFILE_BALANCED_PERFORMANCE;
	if (profile_matches(policy, 0x0b, 0x0b, 2, 2,
			    TB21J8_POLICY_FLAG_VMMC, 1))
		return TB21J8_PROFILE_PERFORMANCE;
	return TB21J8_PROFILE_CUSTOM;
}

int tb21j8_profile_intent(enum tb21j8_profile profile,
			  struct tb21j8_profile_intent *intent)
{
	if (!intent)
		return -EINVAL;
	switch (profile) {
	case TB21J8_PROFILE_LOW_POWER:
		*intent = (struct tb21j8_profile_intent){
			.sube = -1, .has_command = 1,
			.function = 11, .mode = 3, .enable = 1,
		};
		return 0;
	case TB21J8_PROFILE_QUIET:
		*intent = (struct tb21j8_profile_intent){
			.sube = -1, .has_command = 1,
			.function = 6, .mode = 15, .enable = 1,
		};
		return 0;
	case TB21J8_PROFILE_BALANCED:
		*intent = (struct tb21j8_profile_intent){
			.sube = -1, .restore_default = 1,
		};
		return 0;
	case TB21J8_PROFILE_BALANCED_PERFORMANCE:
		*intent = (struct tb21j8_profile_intent){
			.sube = 0, .has_command = 1,
			.function = 11, .mode = 2, .enable = 1,
		};
		return 0;
	case TB21J8_PROFILE_PERFORMANCE:
		*intent = (struct tb21j8_profile_intent){
			.sube = 1, .has_command = 1,
			.function = 11, .mode = 2, .enable = 1,
		};
		return 0;
	default:
		return -EINVAL;
	}
}

int tb21j8_policy_collect(int (*read)(void *, struct tb21j8_policy *),
			 void *context, struct tb21j8_policy *output)
{
	struct tb21j8_policy previous = {0}, next;
	int attempt, ret;

	if (!read || !output)
		return -EINVAL;
	for (attempt = 0; attempt < 4; attempt++) {
		memset(&next, 0, sizeof(next));
		ret = read(context, &next);
		if (ret)
			return ret;
		ret = tb21j8_policy_validate(&next);
		if (ret)
			return ret;
		if (attempt && !memcmp(&previous, &next, sizeof(next))) {
			*output = next;
			return 0;
		}
		previous = next;
	}
	return -EAGAIN;
}
