/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <errno.h>
#include "policy.h"

struct reader {
	unsigned int calls, fail, changing;
};

static int read_sample(void *context, struct tb21j8_policy *p)
{
	struct reader *r = context;
	unsigned int index = r->calls++;
	if (r->calls == r->fail)
		return -EIO;
	p->fcmo = index < r->changing ? index : r->changing;
	return 0;
}

static void test_collect(void)
{
	struct tb21j8_policy output = { .fcmo = 99 };
	struct reader r = {0};
	unsigned int i;

	assert(tb21j8_policy_collect(read_sample, &r, &output) == 0);
	assert(r.calls == 2 && output.fcmo == 0);
	r = (struct reader){ .changing = 2 };
	assert(tb21j8_policy_collect(read_sample, &r, &output) == 0);
	assert(r.calls == 4 && output.fcmo == 2);
	output.fcmo = 99;
	r = (struct reader){ .changing = 4 };
	assert(tb21j8_policy_collect(read_sample, &r, &output) == -EAGAIN);
	assert(r.calls == 4 && output.fcmo == 99);
	for (i = 1; i <= 4; i++) {
		r = (struct reader){ .fail = i, .changing = 4 };
		assert(tb21j8_policy_collect(read_sample, &r, &output) == -EIO);
		assert(r.calls == i && output.fcmo == 99);
	}
}

static void test_classify(void)
{
	static const unsigned int latent_bits[] = {
		0, 2, 3, 4, 5, 6, 7, 8, 10, 11, 13,
	};
	static const struct {
		enum tb21j8_profile profile;
		unsigned int fcmo, sube, function, mode, flags, smmc, flag_bit;
	} canonical[] = {
		{ TB21J8_PROFILE_LOW_POWER, 2, 1, 0x0b, 3, 0x801, 3, 11 },
		{ TB21J8_PROFILE_QUIET, 4, 1, 6, 0x0f, 0x041, 0x0f, 6 },
		{ TB21J8_PROFILE_BALANCED, 0, 1, 0, 0x0f, 0x001, 0x0f, 16 },
		{ TB21J8_PROFILE_BALANCED_PERFORMANCE, 1, 0, 0x0b, 2, 0x801, 2, 11 },
		{ TB21J8_PROFILE_PERFORMANCE, 0x0b, 1, 0x0b, 2, 0x801, 2, 11 },
	};
	struct tb21j8_policy p;
	unsigned int i, bit, b;

	for (i = 0; i < sizeof(canonical) / sizeof(canonical[0]); i++) {
		p = (struct tb21j8_policy){
			.fcmo = canonical[i].fcmo, .sube = canonical[i].sube,
			.function = canonical[i].function,
			.mode = canonical[i].mode, .flags = canonical[i].flags,
			.smmc = canonical[i].smmc,
		};
		assert(tb21j8_profile_classify(&p) == canonical[i].profile);
		p.flags &= ~TB21J8_POLICY_FLAG_VSTD;
		assert(tb21j8_profile_classify(&p) == canonical[i].profile);
	}
	for (i = 0; i < sizeof(canonical) / sizeof(canonical[0]); i++) {
		for (b = 0; b < sizeof(latent_bits) / sizeof(latent_bits[0]); b++) {
			bit = latent_bits[b];
			p = (struct tb21j8_policy){
				.fcmo = canonical[i].fcmo,
				.sube = canonical[i].sube,
				.function = canonical[i].function,
				.mode = canonical[i].mode,
				.flags = canonical[i].flags,
				.smmc = canonical[i].smmc,
			};
			p.flags |= 1U << bit;
			if (bit == 0 || bit == canonical[i].flag_bit)
				assert(tb21j8_profile_classify(&p) ==
				       canonical[i].profile);
			else
				assert(tb21j8_profile_classify(&p) ==
				       TB21J8_PROFILE_CUSTOM);
		}
		p = (struct tb21j8_policy){
			.fcmo = canonical[i].fcmo, .sube = canonical[i].sube,
			.function = canonical[i].function, .mode = canonical[i].mode,
			.flags = canonical[i].flags, .smmc = canonical[i].smmc,
		};
		assert(tb21j8_profile_classify(&p) == canonical[i].profile);
		p.gaming = 1;
		assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	}
	/* Incoherent SUBE is not the profile its FCMO claims. */
	p = (struct tb21j8_policy){ .fcmo = 0x0b, .sube = 0, .function = 0x0b,
		.mode = 2, .flags = 0x801, .smmc = 2 };
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	p = (struct tb21j8_policy){ .fcmo = 1, .sube = 1, .function = 0x0b,
		.mode = 2, .flags = 0x801, .smmc = 2 };
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	/* Function/mode/hidden incoherence and stale hidden modes. */
	p = (struct tb21j8_policy){ .fcmo = 0x0b, .sube = 1, .function = 0x0b,
		.mode = 3, .flags = 0x801, .smmc = 2 };
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	p = (struct tb21j8_policy){ .fcmo = 2, .sube = 1, .function = 0x0b,
		.mode = 3, .flags = 0x801, .smmc = 3, .smyh = 1 };
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	p = (struct tb21j8_policy){ .fcmo = 4, .sube = 1, .function = 6,
		.mode = 0x0f, .flags = 0x041, .smmc = 0x0f, .saim = 1 };
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	/* Firmware-driven intelligent state is preserved, never a profile. */
	p = (struct tb21j8_policy){ .fcmo = 9, .sube = 1, .function = 0x0d,
		.mode = 1, .flags = 0x2001, .saim = 1 };
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	/* Invalid structures are CUSTOM, not canonical. */
	assert(tb21j8_profile_classify(0) == TB21J8_PROFILE_CUSTOM);
	p = (struct tb21j8_policy){ .fcmo = 0, .sube = 1, .function = 0,
		.mode = 0x0f, .flags = 3, .smmc = 0x0f };
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	p.flags = 1;
	p.fcmo = 256;
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
	p.fcmo = 0;
	p.gaming = 2;
	assert(tb21j8_profile_classify(&p) == TB21J8_PROFILE_CUSTOM);
}

static void test_intent(void)
{
	static const struct {
		enum tb21j8_profile profile;
		int sube, has_command, restore_default;
		unsigned int function, mode, enable;
	} wanted[] = {
		{ TB21J8_PROFILE_LOW_POWER, -1, 1, 0, 11, 3, 1 },
		{ TB21J8_PROFILE_QUIET, -1, 1, 0, 6, 15, 1 },
		{ TB21J8_PROFILE_BALANCED, -1, 0, 1, 0, 0, 0 },
		{ TB21J8_PROFILE_BALANCED_PERFORMANCE, 0, 1, 0, 11, 2, 1 },
		{ TB21J8_PROFILE_PERFORMANCE, 1, 1, 0, 11, 2, 1 },
	};
	struct tb21j8_profile_intent intent = { .function = 42 };
	unsigned int command, i;

	for (i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		assert(tb21j8_profile_intent(wanted[i].profile, &intent) == 0);
		assert(intent.sube == wanted[i].sube);
		assert(intent.has_command == wanted[i].has_command);
		assert(intent.restore_default == wanted[i].restore_default);
		assert(intent.function == wanted[i].function);
		assert(intent.mode == wanted[i].mode);
		assert(intent.enable == wanted[i].enable);
		command = 42;
		if (wanted[i].has_command) {
			assert(tb21j8_policy_command(intent.function,
				intent.mode, intent.enable, &command) == 0);
			assert(command == (1U | (intent.function << 12) |
				(intent.mode << 16) | (intent.enable << 20)));
		}
	}
	intent.function = 42;
	assert(tb21j8_profile_intent(TB21J8_PROFILE_CUSTOM, &intent) == -EINVAL);
	assert(intent.function == 42);
	assert(tb21j8_profile_intent((enum tb21j8_profile)-1, &intent) == -EINVAL);
	assert(intent.function == 42);
	assert(tb21j8_profile_intent((enum tb21j8_profile)999, &intent) == -EINVAL);
	assert(intent.function == 42);
	assert(tb21j8_profile_intent(TB21J8_PROFILE_BALANCED, 0) == -EINVAL);
}

int main(void)
{
	struct tb21j8_policy p = {
		.fcmo = 11, .sube = 1, .function = 11, .mode = 2,
		.flags = 0x801, .smmc = 2,
	};
	unsigned int command = 42, bit, function, mode, enable;
	test_collect();
	test_classify();
	test_intent();

	assert(tb21j8_policy_status(&p, 0x08012b01, 0xfb01) == 0);
	for (bit = 0; bit < 64; bit++)
		assert(tb21j8_policy_status(&p, 0x08012b01,
			0xfb01ULL ^ (1ULL << bit)) == -EUCLEAN);
	p.gaming = 1;
	assert(tb21j8_policy_status(&p, 0x08012b01, 0x1fb01) == 0);
	p.gaming = 0;
	assert(tb21j8_policy_validate(0) == -EINVAL);
	p.flags |= 2;
	assert(tb21j8_policy_validate(&p) == -EINVAL);
	p.flags &= ~2U;
	for (bit = 0; bit < 64; bit++)
		assert(tb21j8_policy_status(&p, 0x08012b01ULL ^ (1ULL << bit),
			0xfb01) == -EUCLEAN);
	p.saim = 2; /* Hidden mode must survive even while MMC wins. */
	assert(tb21j8_policy_status(&p, 0x08012b01, 0xfb01) == 0);
	p.function = 13;
	p.mode = 1;
	p.saim = 1;
	p.flags = 0x2001;
	p.fcmo = 9;
	assert(tb21j8_policy_status(&p, 0x20011d01, 0xfd01) == 0);
	p.saim = 2;
	assert(tb21j8_policy_status(&p, 0x20011d01, 0xfd01) == -EUCLEAN);
	assert(tb21j8_policy_command(11, 2, 1, &command) == 0);
	assert(command == 0x0012b001);
	assert(tb21j8_policy_command(6, 15, 1, &command) == 0);
	assert(command == 0x001f6001);
	command = 42;
	assert(tb21j8_policy_command(2, 15, 1, &command) == -EOPNOTSUPP);
	assert(tb21j8_policy_command(11, 16, 1, &command) == -EINVAL);
	assert(command == 42);
	/* Every nibble and both legal enable values, plus one overflow each. */
	for (function = 0; function <= 16; function++) {
		for (mode = 0; mode <= 16; mode++) {
			for (enable = 0; enable <= 2; enable++) {
				int valid = enable <= 1 &&
					((function >= 4 && function <= 8 && mode == 15) ||
					 (function == 11 && (mode == 2 || mode == 3 || mode == 15)) ||
					 (function == 13 && ((enable == 1 && (mode == 1 || mode == 2)) ||
						(enable == 0 && mode == 15))));
				command = 42;
				if (valid) {
					assert(tb21j8_policy_command(function, mode, enable, &command) == 0);
					assert(command == (1U | (function << 12) | (mode << 16) | (enable << 20)));
				} else {
					assert(tb21j8_policy_command(function, mode, enable, &command) < 0);
					assert(command == 42);
				}
			}
		}
	}
	assert(tb21j8_gaming_command(0, &command) == 0 && command == 0x000f100b);
	assert(tb21j8_gaming_command(1, &command) == 0 && command == 0x001f100b);
	command = 42;
	assert(tb21j8_gaming_command(2, &command) == -EINVAL && command == 42);
	assert(tb21j8_gaming_command(0, 0) == -EINVAL);
	assert(tb21j8_policy_command(6, 15, 1, 0) == -EINVAL);
	for (bit = 4; bit <= 8; bit++) {
		assert(tb21j8_policy_command(bit, 15, 0, &command) == 0);
		assert(command == (1U | (bit << 12) | (15U << 16)));
	}
	assert(tb21j8_policy_command(13, 1, 1, &command) == 0);
	assert(command == 0x0011d001);
	assert(tb21j8_policy_command(13, 2, 1, &command) == 0);
	assert(tb21j8_policy_command(13, 15, 0, &command) == 0);
	command = 42;
	assert(tb21j8_policy_command(13, 1, 0, &command) == -EINVAL);
	assert(tb21j8_policy_command(13, 15, 1, &command) == -EINVAL);
	assert(command == 42);
	return 0;
}
