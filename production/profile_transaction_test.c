/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <errno.h>
#include <string.h>
#include "profile_transaction.h"

#define RESET_COMMAND 0x1ff
#define CMD_VAQM_DISABLE 0x000f6001U
#define CMD_MMC_DISABLE 0x000fb001U
#define CMD_QUIET_ENABLE 0x001f6001U
#define CMD_MMC_LP_ENABLE 0x0013b001U
#define CMD_MMC_PERF_ENABLE 0x0012b001U
#define CMD_VSTP_DISABLE 0x000f4001U
#define CMD_VAPM_DISABLE 0x000f5001U
#define CMD_VIEP_DISABLE 0x000f7001U
#define CMD_VIBS_DISABLE 0x000f8001U
#define CMD_VAIM_DISABLE 0x000fd001U
#define CMD_VAIM_ON_1 0x0011d001U
#define CMD_VAIM_ON_2 0x0012d001U
#define CMD_VSTP_ENABLE 0x001f4001U
#define CMD_VAPM_ENABLE 0x001f5001U
#define CMD_VIEP_ENABLE 0x001f7001U
#define CMD_VIBS_ENABLE 0x001f8001U
#define CMD_GAMING_ENABLE 0x001f100bU
#define CMD_GAMING_DISABLE 0x000f100bU
#define CMD_TAIL_RECOMPUTE 0x000f0001U
#define MAX_COMMANDS 16
#define NO_CALL ~0U
#define INJECT_GAMING 1
#define INJECT_VAIM 2
#define INJECT_VAIM_FLAG 3

/* Documented canonical clean states; every seed carries VSTD as captured. */
static const struct tb21j8_policy seeds[TB21J8_PROFILE_CUSTOM] = {
	[TB21J8_PROFILE_LOW_POWER] = { .fcmo = 2, .sube = 1, .function = 0x0b,
		.mode = 3, .flags = 0x801, .smmc = 3 },
	[TB21J8_PROFILE_QUIET] = { .fcmo = 4, .sube = 1, .function = 6,
		.mode = 0x0f, .flags = 0x041, .smmc = 0x0f },
	[TB21J8_PROFILE_BALANCED] = { .fcmo = 0, .sube = 1, .function = 0,
		.mode = 0x0f, .flags = 0x001, .smmc = 0x0f },
	[TB21J8_PROFILE_BALANCED_PERFORMANCE] = { .fcmo = 1, .sube = 0,
		.function = 0x0b, .mode = 2, .flags = 0x801, .smmc = 2 },
	[TB21J8_PROFILE_PERFORMANCE] = { .fcmo = 0x0b, .sube = 1,
		.function = 0x0b, .mode = 2, .flags = 0x801, .smmc = 2 },
};

/* Failure masks are bitmaps indexed by call number, as in transaction_test.
 * Plain masks fire before the mocked effect; the _after masks model an
 * uncertain completion: the effect applies, then the mutator returns errno.
 * Autonomous injections model firmware-side mutation: gaming enable, the
 * full DC-event intelligent mode (VAIM/SAIM 1, FCMO 9, function 0x0d,
 * mode 1) and a VAIM flag-only overlay used to demonstrate the tail race.
 * Command injection can happen before or after the mocked command effect.
 */
struct fake {
	struct tb21j8_policy state;
	unsigned int reads, commands, subes;
	unsigned int read_fails, cmd_fails, sube_fails;
	unsigned int cmd_fails_after, sube_fails_after;
	unsigned int corrupt, corrupt_reads;
	unsigned int mutate_at_cmd, mutate_after_cmd, mutate_at_read, inject;
	unsigned int unstable, unstable_at;
	unsigned int cmd_log[MAX_COMMANDS];
	unsigned int sube_log[4];
	/* When bound, mutators assert dirty ownership before dispatch. */
	const struct tb21j8_profile_transaction *owner;
};

static struct fake make_fake(enum tb21j8_profile profile)
{
	return (struct fake){ .state = seeds[profile],
		.mutate_at_cmd = NO_CALL, .mutate_after_cmd = NO_CALL,
		.mutate_at_read = NO_CALL };
}

static void apply_injection(struct fake *fake)
{
	if (fake->inject == INJECT_GAMING) {
		fake->state.gaming = 1;
		return;
	}
	if (fake->inject == INJECT_VAIM_FLAG) {
		fake->state.flags |= TB21J8_POLICY_FLAG_VAIM;
		return;
	}
	if (fake->inject != INJECT_VAIM)
		return;
	fake->state.flags |= TB21J8_POLICY_FLAG_VAIM;
	fake->state.saim = 1;
	fake->state.fcmo = 9;
	fake->state.function = 0x0d;
	fake->state.mode = 1;
}

/* dsdt.dsl normal SET tail: effective CICF/FCMO/CICM resolution with the
 * documented precedence quiet -> VAPM -> VAIM -> VIBS -> VIEP -> MMC ->
 * VSTP (VSTP changes CICF only). The VAQM and VAPM branches clear the
 * VAIM flag; SAIM is retained. SUBE only feeds the SMMC=2 FCMO choice.
 * SMYH, SAIM, gaming, SUBE and unrelated latent flags pass through. */
static void fw_tail(struct tb21j8_policy *s)
{
	s->fcmo = 0;
	s->function = 0;
	if (s->flags & TB21J8_POLICY_FLAG_VAQM) {
		s->function = 6;
		s->flags &= ~TB21J8_POLICY_FLAG_VAIM;
		s->fcmo = 4;
	}
	if (s->flags & TB21J8_POLICY_FLAG_VAPM) {
		s->function = 5;
		s->flags &= ~TB21J8_POLICY_FLAG_VAIM;
		s->fcmo = 3;
	}
	if ((s->flags & TB21J8_POLICY_FLAG_VAIM) && s->saim == 1) {
		s->function = 0x0d;
		s->fcmo = 9;
	}
	if ((s->flags & TB21J8_POLICY_FLAG_VAIM) && s->saim == 2) {
		s->function = 0x0d;
		s->fcmo = 0x0a;
	}
	if (s->flags & TB21J8_POLICY_FLAG_VIBS) {
		s->function = 8;
		s->fcmo = 7;
	}
	if (s->flags & TB21J8_POLICY_FLAG_VIEP) {
		s->function = 7;
		s->fcmo = 6;
	}
	if (s->flags & TB21J8_POLICY_FLAG_VMMC) {
		s->function = 0x0b;
		if (s->smmc == 2)
			s->fcmo = s->sube ? 0x0b : 1;
		else if (s->smmc == 3)
			s->fcmo = 2;
		else
			s->fcmo = 0;
	}
	if (s->flags & TB21J8_POLICY_FLAG_VSTP)
		s->function = 4;
	s->mode = s->function == 3 ? s->smyh :
		  s->function == 0x0b ? s->smmc :
		  s->function == 0x0d ? s->saim : 0x0f;
}

static unsigned int flag_bit(unsigned int function)
{
	switch (function) {
	case 4: return TB21J8_POLICY_FLAG_VSTP;
	case 5: return TB21J8_POLICY_FLAG_VAPM;
	case 6: return TB21J8_POLICY_FLAG_VAQM;
	case 7: return TB21J8_POLICY_FLAG_VIEP;
	case 8: return TB21J8_POLICY_FLAG_VIBS;
	}
	return 0;
}

static int fake_read(void *context, struct tb21j8_policy *policy)
{
	struct fake *fake = context;
	unsigned int call = fake->reads++;

	if (fake->read_fails & (1U << call))
		return -EIO;
	if (call == fake->mutate_at_read)
		apply_injection(fake);
	*policy = fake->state;
	if (fake->unstable && call >= fake->unstable_at)
		policy->fcmo = call & 1 ? fake->state.fcmo : 5;
	else if (fake->corrupt_reads && fake->commands) {
		fake->corrupt_reads--;
		if (fake->corrupt == 1)
			policy->fcmo = 5;
		else if (fake->corrupt == 2)
			policy->sube ^= 1;
		else
			policy->flags ^= TB21J8_POLICY_FLAG_VSTD;
	}
	return 0;
}

static int fake_command(void *context, unsigned int command)
{
	struct fake *fake = context;
	unsigned int call = fake->commands++;
	unsigned int function, mode, enable, vstd;

	assert(!fake->owner || fake->owner->dirty);
	assert(call < MAX_COMMANDS);
	fake->cmd_log[call] = command;
	if (fake->cmd_fails & (1U << call))
		return -EIO;
	if (call == fake->mutate_at_cmd)
		apply_injection(fake);
	vstd = fake->state.flags & TB21J8_POLICY_FLAG_VSTD;
	if (command == RESET_COMMAND) {
		/* dsdt.dsl Case 0x1ff default-policy restore: overlays, SMYH
		 * and SAIM cleared; SUBE, gaming and VSTD preserved. The
		 * targeted executor never issues this command; the firmware
		 * model keeps the path for completeness. */
		fake->state = (struct tb21j8_policy){
			.sube = fake->state.sube,
			.gaming = fake->state.gaming,
			.flags = vstd,
			.mode = 0x0f, .smmc = 0x0f,
		};
	} else if ((command & 0x1ffU) == 0x00bU) {
		function = (command >> 12) & 0xf;
		mode = (command >> 16) & 0xf;
		enable = (command >> 20) & 1;
		assert(function == 1 && mode == 15);
		/* dsdt.dsl gaming SET branch (Case 0x0b): only VGKM moves.
		 * Enable resolves CICF 1 / FCMO 8; disable clears CICF and
		 * leaves FCMO stale; CICM is always 0x0f and no normal
		 * tail reruns. */
		fake->state.gaming = enable;
		fake->state.function = enable ? 1 : 0;
		fake->state.mode = 0x0f;
		if (enable)
			fake->state.fcmo = 8;
	} else {
		function = (command >> 12) & 0xf;
		mode = (command >> 16) & 0xf;
		enable = (command >> 20) & 1;
		if (function == 0) {
			/* Case Zero: mode 0x0f, enable 0, no latent
			 * mutation - the tail rerun only. */
			assert(mode == 15 && !enable);
		} else if (function == 6) {
			assert(mode == 15);
			if (enable)
				fake->state.flags |= TB21J8_POLICY_FLAG_VAQM;
			else
				fake->state.flags &= ~TB21J8_POLICY_FLAG_VAQM;
		} else if (function == 11) {
			assert(mode == 2 || mode == 3 || mode == 15);
			if (mode == 15) {
				assert(!enable);
				fake->state.flags &=
					~TB21J8_POLICY_FLAG_VMMC;
				fake->state.smmc = 0x0f;
			} else if (enable) {
				fake->state.flags |= TB21J8_POLICY_FLAG_VMMC;
				fake->state.smmc = mode;
			} else {
				fake->state.flags &=
					~TB21J8_POLICY_FLAG_VMMC;
				fake->state.smmc = 0;
			}
		} else if (function == 13) {
			if (enable) {
				assert(mode == 1 || mode == 2);
				fake->state.flags |=
					TB21J8_POLICY_FLAG_VAIM;
				fake->state.saim = mode;
			} else {
				assert(mode == 15);
				fake->state.flags &=
					~TB21J8_POLICY_FLAG_VAIM;
				fake->state.saim = 0;
			}
		} else {
			assert(function >= 4 && function <= 8 && mode == 15);
			if (enable)
				fake->state.flags |= flag_bit(function);
			else
				fake->state.flags &= ~flag_bit(function);
		}
		fw_tail(&fake->state);
	}
	if (call == fake->mutate_after_cmd)
		apply_injection(fake);
	if (fake->cmd_fails_after & (1U << call))
		return -EIO;
	return 0;
}

static int fake_sube(void *context, unsigned int value)
{
	struct fake *fake = context;
	unsigned int call = fake->subes++;

	assert(!fake->owner || fake->owner->dirty);
	assert(call < 4);
	fake->sube_log[call] = value;
	if (fake->sube_fails & (1U << call))
		return -EIO;
	fake->state.sube = value;
	if (fake->sube_fails_after & (1U << call))
		return -EIO;
	return 0;
}

static struct tb21j8_profile_transaction make_transaction(struct fake *fake)
{
	return (struct tb21j8_profile_transaction){
		.read = fake_read, .command = fake_command, .sube = fake_sube,
		.context = fake,
	};
}

/* Consistent non-canonical initial state: a canonical seed with extra
 * latent fields, resolved through the duplicated AML tail exactly as the
 * firmware would have left the machine. Callers must not combine VAQM or
 * VAPM with VAIM, because the tail itself clears that pair. */
static struct tb21j8_policy overlay_seed(enum tb21j8_profile base,
					 unsigned int extra_flags,
					 unsigned int smmc, unsigned int saim,
					 unsigned int gaming,
					 unsigned int smyh)
{
	struct tb21j8_policy s = seeds[base];

	s.flags |= extra_flags;
	s.smmc = smmc;
	s.saim = saim;
	s.gaming = gaming;
	s.smyh = smyh;
	fw_tail(&s);
	return s;
}

/* Gaming-effective machine: CICF 1, FCMO 8, CICM 0x0f over the seed's
 * latent normal state, as the gaming SET branch resolves it. */
static struct tb21j8_policy gaming_effective(enum tb21j8_profile base)
{
	struct tb21j8_policy s = seeds[base];

	s.gaming = 1;
	s.function = 1;
	s.fcmo = 8;
	s.mode = 0x0f;
	return s;
}

static struct tb21j8_profile_request keep_request(void)
{
	return (struct tb21j8_profile_request){
		.base = TB21J8_REQUEST_BASE_KEEP,
		.vstp = TB21J8_REQUEST_KEEP, .vapm = TB21J8_REQUEST_KEEP,
		.vaqm = TB21J8_REQUEST_KEEP, .viep = TB21J8_REQUEST_KEEP,
		.vibs = TB21J8_REQUEST_KEEP, .gaming = TB21J8_REQUEST_KEEP,
		.intelligent = TB21J8_REQUEST_INTELLIGENT_KEEP,
		.sube = -1,
	};
}

/* Targeted step plan derived from the architect sequence, using only the
 * initial snapshot: VAQM disable when unwanted, MMC disable when the
 * target does not re-enable it, a SUBE write only for an explicit
 * difference, then the target enable (balanced needs no enable because
 * the disable steps already restore the default resolution). */
struct plan {
	unsigned int cmds[3];
	unsigned int n_cmds;
	int sube;
};

static struct plan make_plan(enum tb21j8_profile from,
			     enum tb21j8_profile to)
{
	struct plan p = { .sube = -1 };
	unsigned int flags = seeds[from].flags;
	unsigned int sube = seeds[from].sube;

	if ((flags & TB21J8_POLICY_FLAG_VAQM) && to != TB21J8_PROFILE_QUIET)
		p.cmds[p.n_cmds++] = CMD_VAQM_DISABLE;
	if ((flags & TB21J8_POLICY_FLAG_VMMC) &&
	    to != TB21J8_PROFILE_LOW_POWER &&
	    to != TB21J8_PROFILE_BALANCED_PERFORMANCE &&
	    to != TB21J8_PROFILE_PERFORMANCE)
		p.cmds[p.n_cmds++] = CMD_MMC_DISABLE;
	if (to == TB21J8_PROFILE_BALANCED_PERFORMANCE)
		p.sube = sube == 0 ? -1 : 0;
	else if (to == TB21J8_PROFILE_PERFORMANCE)
		p.sube = sube == 1 ? -1 : 1;
	switch (to) {
	case TB21J8_PROFILE_QUIET:
		p.cmds[p.n_cmds++] = CMD_QUIET_ENABLE;
		break;
	case TB21J8_PROFILE_LOW_POWER:
		p.cmds[p.n_cmds++] = CMD_MMC_LP_ENABLE;
		break;
	case TB21J8_PROFILE_BALANCED_PERFORMANCE:
	case TB21J8_PROFILE_PERFORMANCE:
		p.cmds[p.n_cmds++] = CMD_MMC_PERF_ENABLE;
		break;
	default:
		break;
	}
	return p;
}

static unsigned int plan_mutations(const struct plan *p)
{
	return p->n_cmds + (p->sube >= 0 ? 1u : 0u);
}

/* Expected canonical end state; sube targets keep the preserved value. */
static struct tb21j8_policy expected_final(enum tb21j8_profile from,
					   enum tb21j8_profile to)
{
	struct tb21j8_policy e = seeds[to];

	if (to != TB21J8_PROFILE_BALANCED_PERFORMANCE &&
	    to != TB21J8_PROFILE_PERFORMANCE)
		e.sube = seeds[from].sube;
	return e;
}

static void test_invalid_input(void)
{
	struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
	struct tb21j8_profile_transaction transaction = make_transaction(&fake);
	struct tb21j8_profile_transaction partial;

	assert(tb21j8_profile_apply(NULL, TB21J8_PROFILE_BALANCED) == -EINVAL);
	partial = transaction;
	partial.read = NULL;
	assert(tb21j8_profile_apply(&partial, TB21J8_PROFILE_BALANCED) == -EINVAL);
	partial = transaction;
	partial.command = NULL;
	assert(tb21j8_profile_apply(&partial, TB21J8_PROFILE_BALANCED) == -EINVAL);
	partial = transaction;
	partial.sube = NULL;
	assert(tb21j8_profile_apply(&partial, TB21J8_PROFILE_BALANCED) == -EINVAL);
	/* The engine is canonical-only; CUSTOM and unknown names never do I/O. */
	assert(tb21j8_profile_apply(&transaction, TB21J8_PROFILE_CUSTOM) == -EINVAL);
	assert(tb21j8_profile_apply(&transaction,
		(enum tb21j8_profile)999) == -EINVAL);
	assert(!fake.reads && !fake.commands && !fake.subes);
	transaction.dirty = 1;
	assert(tb21j8_profile_apply(&transaction, TB21J8_PROFILE_QUIET) == -EBUSY);
	assert(!fake.reads && !fake.commands && !fake.subes);
}

static void test_canonical_transitions(void)
{
	unsigned int from, to, bound = 0;

	/* Derive the mutation bound across every canonical transition. */
	for (from = 0; from < TB21J8_PROFILE_CUSTOM; from++) {
		for (to = 0; to < TB21J8_PROFILE_CUSTOM; to++) {
			struct plan p = make_plan((enum tb21j8_profile)from,
				(enum tb21j8_profile)to);

			if (plan_mutations(&p) > bound)
				bound = plan_mutations(&p);
		}
	}
	/* The derived bound: quiet -> balanced-performance is the worst
	 * plan (VAQM disable, SUBE write, target enable). */
	assert(bound == 3);

	for (from = 0; from < TB21J8_PROFILE_CUSTOM; from++) {
		for (to = 0; to < TB21J8_PROFILE_CUSTOM; to++) {
			enum tb21j8_profile target = (enum tb21j8_profile)to;
			struct fake fake = make_fake((enum tb21j8_profile)from);
			struct tb21j8_profile_transaction t =
				make_transaction(&fake);
			struct tb21j8_policy expected = expected_final(
				(enum tb21j8_profile)from, target);
			struct plan plan = make_plan(
				(enum tb21j8_profile)from, target);
			unsigned int mutations = plan_mutations(&plan);
			unsigned int i;

			assert(tb21j8_profile_apply(&t, target) == 0);
			assert(t.requested == target);
			assert(!t.dirty && t.observed_valid);
			assert(!t.operation_error && !t.recovery_error);
			assert(tb21j8_profile_classify(&t.before) ==
				(enum tb21j8_profile)from);
			assert(!memcmp(&t.before, &seeds[from], sizeof(t.before)));
			assert(tb21j8_profile_classify(&t.observed) == target);
			assert(!memcmp(&t.observed, &fake.state,
				sizeof(t.observed)));
			assert(!memcmp(&t.observed, &expected,
				sizeof(t.observed)));
			if (from == to) {
				assert(fake.reads == 2);
				assert(!fake.commands && !fake.subes);
				assert(!memcmp(&fake.state, &seeds[from],
					sizeof(fake.state)));
				continue;
			}
			/* Targeted steps only: no reset command anywhere. */
			assert(mutations <= bound);
			assert(fake.commands == plan.n_cmds);
			for (i = 0; i < plan.n_cmds; i++)
				assert(fake.cmd_log[i] == plan.cmds[i] &&
					fake.cmd_log[i] != RESET_COMMAND);
			assert(fake.subes == (plan.sube >= 0 ? 1u : 0u));
			if (plan.sube >= 0)
				assert(fake.sube_log[0] ==
					(unsigned int)plan.sube);
			/* Two stable reads per collect: the initial snapshot
			 * plus one verification snapshot per step. */
			assert(fake.reads == 2 + 2 * mutations);
		}
	}
}

static void test_same_profile(void)
{
	unsigned int i;

	for (i = 0; i < TB21J8_PROFILE_CUSTOM; i++) {
		enum tb21j8_profile profile = (enum tb21j8_profile)i;
		struct fake fake = make_fake(profile);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		assert(tb21j8_profile_apply(&t, profile) == 0);
		assert(t.requested == profile);
		assert(!t.dirty && t.observed_valid);
		assert(!t.operation_error && !t.recovery_error);
		assert(fake.reads == 2 && !fake.commands && !fake.subes);
		assert(!memcmp(&t.observed, &seeds[i], sizeof(t.observed)));
	}
}

static void test_sube_writes(void)
{
	static const enum tb21j8_profile preserved_cases[] = {
		TB21J8_PROFILE_PERFORMANCE, TB21J8_PROFILE_BALANCED_PERFORMANCE,
	};
	static const struct {
		enum tb21j8_profile from, to;
		unsigned int value;
	} difference_cases[] = {
		{ TB21J8_PROFILE_BALANCED_PERFORMANCE,
			TB21J8_PROFILE_PERFORMANCE, 1 },
		{ TB21J8_PROFILE_PERFORMANCE,
			TB21J8_PROFILE_BALANCED_PERFORMANCE, 0 },
		{ TB21J8_PROFILE_LOW_POWER,
			TB21J8_PROFILE_BALANCED_PERFORMANCE, 0 },
	};
	unsigned int i;
	unsigned int j;

	/* Preserved SUBE: the executor writes nothing, preserving the
	 * observed value even when it differs from the target's seed. */
	for (i = 0; i < sizeof(preserved_cases) / sizeof(preserved_cases[0]);
	     i++) {
		static const enum tb21j8_profile targets[] = {
			TB21J8_PROFILE_QUIET, TB21J8_PROFILE_BALANCED,
			TB21J8_PROFILE_LOW_POWER,
		};
		unsigned int preserved = seeds[preserved_cases[i]].sube;

		for (j = 0; j < sizeof(targets) / sizeof(targets[0]); j++) {
			struct fake fake = make_fake(preserved_cases[i]);
			struct tb21j8_profile_transaction t =
				make_transaction(&fake);

			assert(tb21j8_profile_apply(&t, targets[j]) == 0);
			assert(!t.dirty && t.observed_valid);
			assert(!fake.subes);
			assert(fake.state.sube == preserved);
			assert(t.observed.sube == preserved);
			assert(tb21j8_profile_classify(&t.observed) ==
				targets[j]);
		}
	}
	/* Explicit difference: exactly one SUBE write, always followed by
	 * the MMC recompute of the target enable. */
	for (i = 0; i < sizeof(difference_cases) / sizeof(difference_cases[0]);
	     i++) {
		struct fake fake = make_fake(difference_cases[i].from);
		struct tb21j8_profile_transaction t = make_transaction(&fake);
		struct tb21j8_policy expected =
			expected_final(difference_cases[i].from,
				difference_cases[i].to);

		assert(tb21j8_profile_apply(&t, difference_cases[i].to) == 0);
		assert(!t.dirty && t.observed_valid);
		assert(fake.subes == 1 && fake.sube_log[0] ==
			difference_cases[i].value);
		assert(fake.state.sube == difference_cases[i].value);
		assert(!memcmp(&t.observed, &expected, sizeof(t.observed)));
		assert(tb21j8_profile_classify(&t.observed) ==
			difference_cases[i].to);
	}
}

static void test_step_mutation_failures(void)
{
	/* Before-effect failure at each plan step position. The engine
	 * writes no rollback and no further steps: it re-observes the real
	 * state and retains dirty=1. */
	{
		/* Step 1 VAQM disable fails: quiet state untouched. */
		struct fake fake = make_fake(TB21J8_PROFILE_QUIET);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails = 1;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EIO);
		assert(t.requested == TB21J8_PROFILE_BALANCED);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_QUIET);
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_QUIET],
			sizeof(t.observed)));
		assert(!memcmp(&fake.state, &seeds[TB21J8_PROFILE_QUIET],
			sizeof(fake.state)));
		assert(fake.reads == 4 && fake.commands == 1 && !fake.subes);
	}
	{
		/* Step 2 MMC disable fails: low-power state untouched. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails = 1;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_LOW_POWER);
		assert(!memcmp(&fake.state, &seeds[TB21J8_PROFILE_LOW_POWER],
			sizeof(fake.state)));
		assert(fake.reads == 4 && fake.commands == 1 && !fake.subes);
	}
	{
		/* Step 3 SUBE fails: low-power state untouched, no target
		 * enable is issued. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.sube_fails = 1;
		assert(tb21j8_profile_apply(&t,
			TB21J8_PROFILE_BALANCED_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_LOW_POWER);
		assert(fake.state.sube == seeds[TB21J8_PROFILE_LOW_POWER].sube);
		assert(fake.reads == 4 && !fake.commands && fake.subes == 1);
	}
	{
		/* Final enable fails after a verified SUBE step: the SUBE
		 * change is kept, no rollback. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails = 1;
		assert(tb21j8_profile_apply(&t,
			TB21J8_PROFILE_BALANCED_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(fake.state.sube == 0);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_LOW_POWER);
		assert(fake.reads == 6 && fake.commands == 1 && fake.subes == 1);
	}
	{
		/* Worst-plan final enable fails after verified earlier
		 * steps: partial effects kept, later steps skipped. */
		struct fake fake = make_fake(TB21J8_PROFILE_QUIET);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails = 2;
		assert(tb21j8_profile_apply(&t,
			TB21J8_PROFILE_BALANCED_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(fake.cmd_log[0] == CMD_VAQM_DISABLE);
		assert(fake.state.sube == 0);
		assert(fake.state.gaming == 0);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED);
		assert(fake.reads == 8 && fake.commands == 2 && fake.subes == 1);
	}
}

/* Uncertain completion: the mocked mutator applies its effect and only then
 * returns errno. The engine must retain dirty=1 and issue no further
 * mutators, regardless of what the observation shows. */
static void test_uncertain_completions(void)
{
	{
		/* MMC disable applies its restore, then fails. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails_after = 1;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED);
		assert(fake.cmd_log[0] == CMD_MMC_DISABLE);
		assert(fake.reads == 4 && fake.commands == 1 && !fake.subes);
	}
	{
		/* SUBE writes the requested value, then fails: the changed
		 * value stays and no target enable is issued. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.sube_fails_after = 1;
		assert(tb21j8_profile_apply(&t,
			TB21J8_PROFILE_BALANCED_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(fake.sube_log[0] == 0);
		assert(fake.state.sube == 0 && t.observed.sube == 0);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_LOW_POWER);
		assert(!fake.commands && fake.subes == 1 && fake.reads == 4);
	}
	{
		/* Final SET applies the target state, then fails: dirty=1 is
		 * retained even though the observation reaches the target. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails_after = 1;
		assert(tb21j8_profile_apply(&t,
			TB21J8_PROFILE_BALANCED_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED_PERFORMANCE);
		assert(!memcmp(&t.observed,
			&seeds[TB21J8_PROFILE_BALANCED_PERFORMANCE],
			sizeof(t.observed)));
		assert(fake.reads == 6 && fake.commands == 1 && fake.subes == 1);
	}
	{
		/* Uncertain quiet enable after a verified disable step. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails_after = 2;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_QUIET) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_QUIET);
		assert(fake.cmd_log[0] == CMD_MMC_DISABLE);
		assert(fake.cmd_log[1] == CMD_QUIET_ENABLE);
		assert(fake.reads == 6 && fake.commands == 2 && !fake.subes);
	}
	{
		/* Uncertain first step with the full plan pending: no later
		 * step runs. */
		struct fake fake = make_fake(TB21J8_PROFILE_QUIET);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails_after = 1;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED);
		assert(fake.commands == 1 && !fake.subes && fake.reads == 4);
	}
	{
		/* Uncertain first step plus autonomous gaming: the overlay
		 * is kept and no further mutator runs. */
		struct fake fake = make_fake(TB21J8_PROFILE_QUIET);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails_after = 1;
		fake.mutate_after_cmd = 0;
		fake.inject = INJECT_GAMING;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
		assert(t.observed.gaming == 1 && fake.state.gaming == 1);
		assert(!memcmp(&t.observed, &fake.state, sizeof(t.observed)));
		assert(fake.reads == 4 && fake.commands == 1 && !fake.subes);
	}
}

static void test_observation_outcomes(void)
{
	/* Verification read failure after a successful step: dirty, the
	 * recovery observation succeeds, no further writes. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.read_fails = 4;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_PERFORMANCE);
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_PERFORMANCE],
			sizeof(t.observed)));
		assert(fake.reads == 5 && fake.commands == 1 && !fake.subes);
	}
	{
		/* Recovery observation read failure too: dirty, unobserved. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.read_fails = 4 | 8;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_PERFORMANCE) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EIO);
		assert(t.dirty && !t.observed_valid);
		assert(fake.reads == 4 && fake.commands == 1 && !fake.subes);
	}
	/* Unstable recovery observation after a command failure: dirty,
	 * unobserved, no writes. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails = 1;
		fake.unstable = 1;
		fake.unstable_at = 2;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EAGAIN);
		assert(t.dirty && !t.observed_valid);
		assert(fake.reads == 6 && fake.commands == 1 && !fake.subes);
	}
	/* Unstable verification snapshot after a successful step: the step
	 * reports -EAGAIN, all writes stop, the recovery observation is
	 * equally unstable. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.unstable = 1;
		fake.unstable_at = 2;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_PERFORMANCE) == -EAGAIN);
		assert(t.operation_error == -EAGAIN);
		assert(t.recovery_error == -EAGAIN);
		assert(t.dirty && !t.observed_valid);
		assert(fake.reads == 10 && fake.commands == 1 && !fake.subes);
	}
}

static void test_readback_mismatch(void)
{
	/* Verification mismatch at a step: the engine never rolls the
	 * applied state back and never continues; it re-observes and
	 * retains dirty=1. */
	{
		/* FCMO drift during the step verification only. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.corrupt = 1;
		fake.corrupt_reads = 2;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_BALANCED],
			sizeof(t.observed)));
		assert(!memcmp(&fake.state, &seeds[TB21J8_PROFILE_BALANCED],
			sizeof(fake.state)));
		assert(fake.reads == 6 && fake.commands == 1 && !fake.subes);
	}
	{
		/* VSTD drift during the step verification only. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.corrupt = 3;
		fake.corrupt_reads = 2;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_BALANCED],
			sizeof(t.observed)));
		assert(fake.reads == 6 && fake.commands == 1 && !fake.subes);
	}
	{
		/* SUBE drift at the first step stops the whole plan: the
		 * quiet enable is never issued. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.corrupt = 2;
		fake.corrupt_reads = 2;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_QUIET) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED);
		assert(fake.cmd_log[0] == CMD_MMC_DISABLE);
		assert(fake.commands == 1 && !fake.subes && fake.reads == 6);
	}
	{
		/* Persistent drift: the recovery observation also reports
		 * the divergent state and keeps dirty. */
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.corrupt = 1;
		fake.corrupt_reads = 99;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
		assert(t.observed.fcmo == 5);
		assert(!memcmp(&fake.state, &seeds[TB21J8_PROFILE_BALANCED],
			sizeof(fake.state)));
		assert(fake.reads == 6 && fake.commands == 1 && !fake.subes);
	}
	{
		/* Mid-plan divergence stops the remaining steps: no SUBE
		 * write and no target enable after a mismatched disable. */
		struct fake fake = make_fake(TB21J8_PROFILE_QUIET);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.corrupt = 1;
		fake.corrupt_reads = 2;
		assert(tb21j8_profile_apply(&t,
			TB21J8_PROFILE_BALANCED_PERFORMANCE) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(fake.cmd_log[0] == CMD_VAQM_DISABLE);
		assert(!fake.subes && fake.commands == 1);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED);
		assert(fake.reads == 6);
	}
}

static void test_autonomous_mutations(void)
{
	/* Gaming enabled autonomously after the final SET: no rollback, the
	 * gaming overlay is retained and dirty stays set. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.mutate_after_cmd = 0;
		fake.inject = INJECT_GAMING;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_PERFORMANCE) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
		assert(t.observed.gaming == 1 && fake.state.gaming == 1);
		assert(!memcmp(&t.observed, &fake.state, sizeof(t.observed)));
		assert(fake.reads == 6 && fake.commands == 1 && !fake.subes);
	}
	/* DC-event intelligent mode appears after the final SET: VAIM/SAIM
	 * overlays retained, FCMO 9, no reset. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.mutate_after_cmd = 0;
		fake.inject = INJECT_VAIM;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_PERFORMANCE) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
		assert(t.observed.fcmo == 9 && t.observed.saim == 1);
		assert(t.observed.flags & TB21J8_POLICY_FLAG_VAIM);
		assert(!memcmp(&t.observed, &fake.state, sizeof(t.observed)));
		assert(fake.reads == 6 && fake.commands == 1 && !fake.subes);
	}
	/* Full VAIM overlay before the quiet enable: the VAQM tail erases
	 * the VAIM flag, so the erase itself is undetectable, but the SAIM
	 * residue diverges and stops all writes. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.mutate_at_cmd = 1;
		fake.inject = INJECT_VAIM;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_QUIET) == -EUCLEAN);
		assert(t.operation_error == -EUCLEAN);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
		/* The flag was erased by the firmware tail and cannot be
		 * detected as erased history; only SAIM residue remains. */
		assert(!(t.observed.flags & TB21J8_POLICY_FLAG_VAIM));
		assert(t.observed.saim == 1);
		assert(t.observed.fcmo == 4);
		assert(!memcmp(&t.observed, &fake.state, sizeof(t.observed)));
		assert(fake.commands == 2 && !fake.subes && fake.reads == 8);
	}
	/* Unresolved tail race with a flag-only VAIM overlay: the VAQM tail
	 * erases it and every remaining field matches the prediction, so
	 * the transaction reports success and cannot detect the erased
	 * history. No firmware mechanism excludes this. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.mutate_at_cmd = 1;
		fake.inject = INJECT_VAIM_FLAG;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_QUIET) == 0);
		assert(!t.dirty && t.observed_valid);
		assert(!t.operation_error && !t.recovery_error);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_QUIET);
		assert(!(t.observed.flags & TB21J8_POLICY_FLAG_VAIM));
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_QUIET],
			sizeof(t.observed)));
		assert(fake.commands == 2 && !fake.subes && fake.reads == 6);
	}
	/* Command failure while gaming appears during the recovery
	 * observation: the engine keeps the overlay, observes once, and
	 * mutates nothing. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.cmd_fails = 1;
		fake.mutate_at_read = 2;
		fake.inject = INJECT_GAMING;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
		assert(t.observed.gaming == 1 && fake.state.gaming == 1);
		assert(!memcmp(&t.observed, &fake.state, sizeof(t.observed)));
		assert(fake.reads == 4 && fake.commands == 1 && !fake.subes);
	}
}

static void test_initial_read_failures(void)
{
	unsigned int i;

	for (i = 0; i < 2; i++) {
		struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.read_fails = 1U << i;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_QUIET) == -EIO);
		assert(t.operation_error == -EIO && !t.recovery_error);
		assert(!t.dirty && !t.observed_valid);
		assert(!fake.commands && !fake.subes);
		assert(fake.reads == i + 1);
	}
	{
		struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
		struct tb21j8_profile_transaction t = make_transaction(&fake);

		fake.unstable = 1;
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_QUIET) == -EAGAIN);
		assert(t.operation_error == -EAGAIN && !t.recovery_error);
		assert(!t.dirty && !t.observed_valid);
		assert(!fake.commands && !fake.subes);
		assert(fake.reads == 4);
	}
}

static void test_custom_reject(void)
{
	unsigned int i;

	/* Latent SMYH, gaming and VAIM overlays all report CUSTOM and are
	 * never mutated by the canonical executor. */
	for (i = 0; i < 3; i++) {
		struct tb21j8_policy latent = seeds[TB21J8_PROFILE_BALANCED];
		struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
		struct tb21j8_profile_transaction t;

		if (i == 0)
			latent.smyh = 1;
		else if (i == 1)
			latent.gaming = 1;
		else
			latent.flags |= TB21J8_POLICY_FLAG_VAIM;
		assert(tb21j8_profile_classify(&latent) ==
			TB21J8_PROFILE_CUSTOM);
		fake.state = latent;
		t = make_transaction(&fake);
		assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_QUIET) == -EBUSY);
		assert(t.operation_error == -EBUSY && !t.recovery_error);
		assert(!t.dirty && t.observed_valid);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
		assert(fake.reads == 2 && !fake.commands && !fake.subes);
		assert(!memcmp(&fake.state, &latent, sizeof(fake.state)));
	}
}

static void set_choice(struct tb21j8_profile_request *req, unsigned int i,
		       enum tb21j8_request_choice value)
{
	switch (i) {
	case 0: req->vstp = value; break;
	case 1: req->vapm = value; break;
	case 2: req->vaqm = value; break;
	case 3: req->viep = value; break;
	case 4: req->vibs = value; break;
	}
}

static void test_request_contradictions(void)
{
	struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
	struct tb21j8_profile_transaction t = make_transaction(&fake);
	struct tb21j8_profile_transaction partial;
	struct tb21j8_profile_request req;

	assert(tb21j8_profile_request_check(NULL) == -EINVAL);
	req = keep_request();
	req.base = TB21J8_PROFILE_CUSTOM;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req.base = 999;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.vaqm = (enum tb21j8_request_choice)3;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.gaming = (enum tb21j8_request_choice)7;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.intelligent = 3;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.intelligent = -2;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.sube = 2;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.sube = -2;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	/* Ownership overlap: the base owns quiet, so an explicit VAQM
	 * choice contradicts it either way. */
	req = keep_request();
	req.base = TB21J8_PROFILE_BALANCED;
	req.vaqm = TB21J8_REQUEST_ON;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	req.vaqm = TB21J8_REQUEST_OFF;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	/* VAIM required or potentially kept active with quiet/VAPM can
	 * never be honored: their shared-tail branches erase VAIM. */
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	req.intelligent = 1;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.intelligent = 1;
	req.vaqm = TB21J8_REQUEST_ON;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.intelligent = 2;
	req.vapm = TB21J8_REQUEST_ON;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	req.intelligent = TB21J8_REQUEST_INTELLIGENT_KEEP;
	/* State-blind check: a KEEP'd intelligent mode is judged only
	 * against the observed state, with -EBUSY after the snapshot. */
	assert(tb21j8_profile_request_check(&req) == 0);
	req = keep_request();
	req.intelligent = TB21J8_REQUEST_INTELLIGENT_KEEP;
	req.vapm = TB21J8_REQUEST_ON;
	assert(tb21j8_profile_request_check(&req) == 0);
	/* SUBE against a base that implies the other value. */
	req = keep_request();
	req.base = TB21J8_PROFILE_BALANCED_PERFORMANCE;
	req.sube = 1;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	req = keep_request();
	req.base = TB21J8_PROFILE_PERFORMANCE;
	req.sube = 0;
	assert(tb21j8_profile_request_check(&req) == -EINVAL);
	/* Contradictions are rejected before any I/O, including the
	 * argument and dirty gates of the composed entry point. */
	assert(tb21j8_profile_request_apply(NULL, &req) == -EINVAL);
	assert(tb21j8_profile_request_apply(&t, NULL) == -EINVAL);
	partial = t;
	partial.read = NULL;
	req = keep_request();
	assert(tb21j8_profile_request_apply(&partial, &req) == -EINVAL);
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	req.intelligent = 1;
	assert(tb21j8_profile_request_apply(&t, &req) == -EINVAL);
	assert(!fake.reads && !fake.commands && !fake.subes);
	/* A valid all-KEEP request passes the check. */
	req = keep_request();
	assert(tb21j8_profile_request_check(&req) == 0);
}

static void test_request_initial_rejects(void)
{
	struct tb21j8_profile_request req = keep_request();
	struct fake fake;
	struct tb21j8_profile_transaction t;

	req.vaqm = TB21J8_REQUEST_OFF;
	assert(tb21j8_profile_request_check(&req) == 0);
	/* FCMO the model cannot produce: rejected before any dispatch. */
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state.fcmo = 5;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EUCLEAN);
	assert(t.operation_error == -EUCLEAN && !t.recovery_error);
	assert(!t.dirty && t.observed_valid);
	assert(!fake.commands && !fake.subes && fake.reads == 2);
	/* Gaming-disable residue without the recompute: FCMO stale. */
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state.function = 0;
	fake.state.fcmo = 8;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EUCLEAN);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
	/* SMYH-visible CICF 3 state is unmodelable after any owned SET. */
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state.function = 3;
	fake.state.mode = 3;
	fake.state.smyh = 3;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EUCLEAN);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
	/* Neither gaming-effective nor a normal resolution. */
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state.gaming = 1;
	fake.state.function = 1;
	fake.state.fcmo = 8;
	fake.state.mode = 3;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EUCLEAN);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
	/* Gaming-effective machines are the accepted alternative. */
	fake.state.mode = 0x0f;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && t.observed_valid);
}

static void test_interrupted_recovery(void)
{
	struct tb21j8_profile_request req = keep_request(), recover = keep_request();
	struct fake fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
	struct tb21j8_profile_transaction t = make_transaction(&fake);
	unsigned int writes;

	recover.recover = 1;
	req.base = TB21J8_PROFILE_BALANCED_PERFORMANCE;
	fake.sube_fails_after = 1;
	assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
	assert(t.dirty && fake.state.sube == 0 && fake.state.fcmo == 11);
	assert(!fake.commands && fake.subes == 1);
	assert(tb21j8_profile_request_apply(&t, &recover) == -EBUSY);
	assert(tb21j8_profile_reconcile(&t) == 0);
	assert(tb21j8_profile_request_apply(&t, &req) == -EUCLEAN);
	assert(tb21j8_profile_request_apply(&t, &recover) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_TAIL_RECOMPUTE);
	assert(fake.subes == 1 && !t.dirty && t.observed.fcmo == 1);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);

	/* Gaming disable commits, but its required tail command fails. */
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state.flags |= TB21J8_POLICY_FLAG_VIBS;
	fake.state.gaming = 1;
	fake.state.function = 1;
	fake.state.fcmo = 8;
	t = make_transaction(&fake);
	req = keep_request();
	req.gaming = TB21J8_REQUEST_OFF;
	fake.cmd_fails = 2;
	assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
	assert(t.dirty && !fake.state.gaming && fake.state.fcmo == 8);
	writes = fake.commands;
	assert(tb21j8_profile_request_apply(&t, &recover) == -EBUSY);
	assert(fake.commands == writes);
	assert(tb21j8_profile_reconcile(&t) == 0);
	fake.cmd_fails = 0;
	assert(tb21j8_profile_request_apply(&t, &recover) == 0);
	assert(fake.commands == writes + 1 && !fake.subes && !t.dirty);
	assert(t.observed.fcmo == 7 && (t.observed.flags & TB21J8_POLICY_FLAG_VIBS));
	assert(tb21j8_profile_request_apply(&t, &req) == 0);

	/* No general-purpose reset or escape from unknown states. */
	fake.state.fcmo = 12;
	writes = fake.commands;
	assert(tb21j8_profile_request_apply(&t, &recover) == -EUCLEAN);
	assert(fake.commands == writes && !t.dirty);
	recover.base = TB21J8_PROFILE_BALANCED;
	assert(tb21j8_profile_request_check(&recover) == -EINVAL);
	recover = keep_request();
	recover.recover = 1;
	fake = make_fake(TB21J8_PROFILE_BALANCED_PERFORMANCE);
	fake.state.sube = 1; /* Reverse SUBE transition, before its tail. */
	t = make_transaction(&fake);
	fake.cmd_fails_after = 1;
	assert(tb21j8_profile_request_apply(&t, &recover) == -EIO);
	assert(t.dirty && fake.commands == 1 && !fake.subes);
	assert(t.observed_valid && t.observed.fcmo == 11);
	assert(tb21j8_profile_request_apply(&t, &recover) == -EBUSY);
	assert(fake.commands == 1);
	assert(tb21j8_profile_reconcile(&t) == 0);
	/* Recovery is not a replay after the uncertain command already settled. */
	assert(tb21j8_profile_request_apply(&t, &recover) == -EUCLEAN);
	assert(fake.commands == 1 && !t.dirty);
	req = keep_request();
	assert(tb21j8_profile_request_apply(&t, &req) == 0);

	/* Do not silently clear a latent VAIM flag in the shared tail. */
	fake = make_fake(TB21J8_PROFILE_QUIET);
	fake.state.fcmo = 8;
	fake.state.function = 0;
	fake.state.flags |= TB21J8_POLICY_FLAG_VAIM;
	fake.state.saim = 1;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &recover) == -EUCLEAN);
	assert(!fake.commands && !fake.subes && !t.dirty);
	/* Failed verification after a successful recovery is still uncertain. */
	fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
	fake.state.sube = 0;
	fake.read_fails = 1U << 2;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &recover) == -EIO);
	assert(t.dirty && fake.commands == 1 && !fake.subes);
	assert(tb21j8_profile_request_apply(&t, &recover) == -EBUSY);
	assert(fake.commands == 1);
	/* A latent gaming flag survives a normal MMC resolution as well. */
	fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
	fake.state.gaming = 1;
	t = make_transaction(&fake);
	req = keep_request();
	req.sube = 0;
	fake.sube_fails_after = 1;
	assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
	assert(t.dirty && !fake.commands && fake.subes == 1);
	assert(tb21j8_profile_request_apply(&t, &recover) == -EBUSY);
	assert(tb21j8_profile_reconcile(&t) == 0);
	assert(tb21j8_profile_request_apply(&t, &recover) == 0);
	assert(t.observed.gaming == 1 && t.observed.fcmo == 1 && !t.dirty);
	assert(fake.commands == 1 && fake.subes == 1);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.subes == 1);

	/* A preceding normal SET can replace gaming's FCMO before disable. */
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state.gaming = 1;
	fake.state.function = 1;
	fake.state.fcmo = 8;
	t = make_transaction(&fake);
	req = keep_request();
	req.base = TB21J8_PROFILE_LOW_POWER;
	req.gaming = TB21J8_REQUEST_OFF;
	fake.cmd_fails = 4; /* MMC commits, gaming clears, final tail fails. */
	assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
	assert(t.dirty && fake.state.fcmo == 2 && !fake.state.gaming);
	assert(fake.state.function == 0 && fake.state.mode == 15);
	writes = fake.commands;
	assert(tb21j8_profile_request_apply(&t, &recover) == -EBUSY);
	assert(fake.commands == writes);
	assert(tb21j8_profile_reconcile(&t) == 0);
	fake.cmd_fails = 0;
	assert(tb21j8_profile_request_apply(&t, &recover) == 0);
	assert(fake.commands == writes + 1 && !fake.subes && !t.dirty);
	assert(t.observed.function == 11 && t.observed.fcmo == 2);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	/* Both interruptions can compose: SUBE changes, gaming clears, tail fails. */
	fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
	fake.state.gaming = 1;
	t = make_transaction(&fake);
	req = keep_request();
	req.sube = 0;
	req.gaming = TB21J8_REQUEST_OFF;
	fake.cmd_fails = 2;
	assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
	assert(t.dirty && !fake.state.sube && !fake.state.gaming);
	assert(fake.state.fcmo == 11 && fake.state.function == 0);
	writes = fake.commands;
	assert(tb21j8_profile_request_apply(&t, &recover) == -EBUSY);
	assert(fake.commands == writes && fake.subes == 1);
	assert(tb21j8_profile_reconcile(&t) == 0);
	fake.cmd_fails = 0;
	assert(tb21j8_profile_request_apply(&t, &recover) == 0);
	assert(fake.commands == writes + 1 && fake.subes == 1 && !t.dirty);
	assert(t.observed.fcmo == 1 && t.observed.function == 11);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
}

static void test_request_overlays(void)
{
	/* MMC has no explicit choice (the base owns it); its disable and
	 * enable modes are covered by the canonical suite. */
	static const struct {
		unsigned int flag;
		unsigned int disable_cmd;
		unsigned int enable_cmd;
	} toggles[] = {
		{ TB21J8_POLICY_FLAG_VSTP, CMD_VSTP_DISABLE, CMD_VSTP_ENABLE },
		{ TB21J8_POLICY_FLAG_VAPM, CMD_VAPM_DISABLE, CMD_VAPM_ENABLE },
		{ TB21J8_POLICY_FLAG_VAQM, CMD_VAQM_DISABLE, CMD_QUIET_ENABLE },
		{ TB21J8_POLICY_FLAG_VIEP, CMD_VIEP_DISABLE, CMD_VIEP_ENABLE },
		{ TB21J8_POLICY_FLAG_VIBS, CMD_VIBS_DISABLE, CMD_VIBS_ENABLE },
	};
	unsigned int i;

	for (i = 0; i < sizeof(toggles) / sizeof(toggles[0]); i++) {
		/* Disable from an overlayed initial state. */
		{
			struct tb21j8_policy seed = overlay_seed(
				TB21J8_PROFILE_BALANCED, toggles[i].flag,
				0x0f, 0, 0, 0);
			struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
			struct tb21j8_profile_transaction t =
				make_transaction(&fake);
			struct tb21j8_profile_request req = keep_request();

			fake.state = seed;
			set_choice(&req, i, TB21J8_REQUEST_OFF);
			assert(tb21j8_profile_request_apply(&t, &req) == 0);
			assert(!t.dirty && t.observed_valid);
			assert(fake.commands == 1);
			assert(fake.cmd_log[0] == toggles[i].disable_cmd);
			assert(!fake.subes && fake.reads == 4);
			assert(!memcmp(&t.observed, &seeds[
				TB21J8_PROFILE_BALANCED], sizeof(t.observed)));
			assert(tb21j8_profile_classify(&t.observed) ==
				TB21J8_PROFILE_BALANCED);
		}
		/* KEEP emits nothing and preserves the overlay. */
		{
			struct tb21j8_policy seed = overlay_seed(
				TB21J8_PROFILE_BALANCED, toggles[i].flag,
				0x0f, 0, 0, 0);
			struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
			struct tb21j8_profile_transaction t =
				make_transaction(&fake);
			struct tb21j8_profile_request req = keep_request();

			fake.state = seed;
			assert(tb21j8_profile_request_apply(&t, &req) == 0);
			assert(!t.dirty && t.observed_valid);
			assert(!fake.commands && !fake.subes &&
				fake.reads == 2);
			assert(!memcmp(&t.observed, &seed, sizeof(t.observed)));
			/* VAQM-only state is exactly the canonical quiet
			 * seed; every other overlay classifies CUSTOM. */
			assert(tb21j8_profile_classify(&t.observed) ==
				(i == 2 ? TB21J8_PROFILE_QUIET :
					  TB21J8_PROFILE_CUSTOM));
		}
		/* Enable from a clean initial state. */
		{
			struct tb21j8_policy expected = overlay_seed(
				TB21J8_PROFILE_BALANCED, toggles[i].flag,
				0x0f, 0, 0, 0);
			struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
			struct tb21j8_profile_transaction t =
				make_transaction(&fake);
			struct tb21j8_profile_request req = keep_request();

			/* The initial VAIM is clear here; an explicit
			 * OFF also satisfies the VAQM/VAIM conflict
			 * rule that KEEP would trip. */
			req.intelligent = 0;
			set_choice(&req, i, TB21J8_REQUEST_ON);
			assert(tb21j8_profile_request_apply(&t, &req) == 0);
			assert(!t.dirty && t.observed_valid);
			assert(fake.commands == 1);
			assert(fake.cmd_log[0] == toggles[i].enable_cmd);
			assert(!fake.subes && fake.reads == 4);
			assert(!memcmp(&t.observed, &expected,
				sizeof(t.observed)));
			assert(tb21j8_profile_classify(&t.observed) ==
				(i == 2 ? TB21J8_PROFILE_QUIET :
					  TB21J8_PROFILE_CUSTOM));
		}
	}
}

static void test_request_intelligent(void)
{
	struct tb21j8_policy seed = overlay_seed(TB21J8_PROFILE_BALANCED,
						 TB21J8_POLICY_FLAG_VAIM,
						 0x0f, 1, 0, 0);
	struct fake fake;
	struct tb21j8_profile_transaction t;
	struct tb21j8_profile_request req;

	/* Mode 1 and mode 2 sets from a clean state. */
	req = keep_request();
	req.intelligent = 1;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && fake.commands == 1);
	assert(fake.cmd_log[0] == CMD_VAIM_ON_1);
	assert(t.observed.saim == 1 && t.observed.fcmo == 9);
	assert(t.observed.function == 0x0d && t.observed.mode == 1);
	assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
				    TB21J8_POLICY_FLAG_VAIM));
	assert(tb21j8_profile_classify(&t.observed) == TB21J8_PROFILE_CUSTOM);
	req = keep_request();
	req.intelligent = 2;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.cmd_log[0] == CMD_VAIM_ON_2);
	assert(t.observed.saim == 2 && t.observed.fcmo == 0x0a &&
		t.observed.mode == 2);
	/* SAIM rewrite without a redundant flag clear. */
	req = keep_request();
	req.intelligent = 2;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_VAIM_ON_2);
	assert(t.observed.saim == 2 && t.observed.fcmo == 0x0a);
	/* Explicit clear restores the balanced resolution and zeroes SAIM. */
	req = keep_request();
	req.intelligent = 0;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_VAIM_DISABLE);
	assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_BALANCED],
		sizeof(t.observed)));
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_BALANCED);
	/* KEEP of an active VAIM through an unrelated overlay change: the
	 * flag is retained and the tail precedence is modelled exactly. */
	req = keep_request();
	req.vstp = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_VSTP_ENABLE);
	assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
				    TB21J8_POLICY_FLAG_VAIM |
				    TB21J8_POLICY_FLAG_VSTP));
	assert(t.observed.saim == 1 && t.observed.fcmo == 9);
	assert(t.observed.function == 4 && t.observed.mode == 0x0f);
	/* Switching to VAIM must clear quiet first: the quiet disable
	 * strictly precedes the VAIM set in the emitted plan. */
	req = keep_request();
	req.vaqm = TB21J8_REQUEST_OFF;
	req.intelligent = 1;
	fake = make_fake(TB21J8_PROFILE_QUIET);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 2);
	assert(fake.cmd_log[0] == CMD_VAQM_DISABLE);
	assert(fake.cmd_log[1] == CMD_VAIM_ON_1);
	assert(t.observed.saim == 1 && t.observed.fcmo == 9);
	assert(t.observed.function == 0x0d && t.observed.mode == 1);
}

static void test_request_gaming(void)
{
	struct tb21j8_policy seed = gaming_effective(TB21J8_PROFILE_BALANCED);
	struct fake fake;
	struct tb21j8_profile_transaction t;
	struct tb21j8_profile_request req;

	/* Enable from a clean state. */
	req = keep_request();
	req.gaming = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && fake.commands == 1);
	assert(fake.cmd_log[0] == CMD_GAMING_ENABLE);
	assert(t.observed.gaming == 1 && t.observed.function == 1 &&
		t.observed.fcmo == 8 && t.observed.mode == 0x0f);
	assert(tb21j8_profile_classify(&t.observed) == TB21J8_PROFILE_CUSTOM);
	/* Disable is always followed by the tail recompute that repairs
	 * the stale FCMO the gaming branch leaves behind. */
	req = keep_request();
	req.gaming = TB21J8_REQUEST_OFF;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && fake.commands == 2 && !fake.subes);
	assert(fake.cmd_log[0] == CMD_GAMING_DISABLE);
	assert(fake.cmd_log[1] == CMD_TAIL_RECOMPUTE);
	assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_BALANCED],
		sizeof(t.observed)));
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_BALANCED);
	/* KEEP of an effective gaming mode with no normal change is a
	 * no-op. */
	req = keep_request();
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
	assert(!memcmp(&t.observed, &seed, sizeof(t.observed)));
	/* KEEP after a normal change re-asserts gaming last, because the
	 * normal tail altered the effective resolution despite the
	 * retained VGKM flag. */
	req = keep_request();
	req.vstp = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 2);
	assert(fake.cmd_log[0] == CMD_VSTP_ENABLE);
	assert(fake.cmd_log[1] == CMD_GAMING_ENABLE);
	assert(t.observed.gaming == 1 && t.observed.function == 1 &&
		t.observed.fcmo == 8 && t.observed.mode == 0x0f);
	assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
				    TB21J8_POLICY_FLAG_VSTP));
	/* An explicit enable also comes after the normal change. */
	req = keep_request();
	req.vaqm = TB21J8_REQUEST_OFF;
	req.gaming = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_QUIET);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 2);
	assert(fake.cmd_log[0] == CMD_VAQM_DISABLE);
	assert(fake.cmd_log[1] == CMD_GAMING_ENABLE);
	assert(t.observed.gaming == 1 && t.observed.fcmo == 8);
	/* Disabling an already disabled gaming mode writes nothing. */
	req = keep_request();
	req.gaming = TB21J8_REQUEST_OFF;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!fake.commands && !fake.subes && fake.reads == 2);
	/* Base enable then gaming enable: normal commands strictly first. */
	req = keep_request();
	req.base = TB21J8_PROFILE_LOW_POWER;
	req.gaming = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 2 && !fake.subes);
	assert(fake.cmd_log[0] == CMD_MMC_LP_ENABLE);
	assert(fake.cmd_log[1] == CMD_GAMING_ENABLE);
	assert(t.observed.gaming == 1 && t.observed.function == 1 &&
		t.observed.fcmo == 8 && t.observed.mode == 0x0f);
	assert(t.observed.smmc == 3 && t.observed.sube == 1);
	assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
				    TB21J8_POLICY_FLAG_VMMC));
	/* Explicit ON over a VGKM flag retained over a normal-effective
	 * resolution re-asserts gaming effectiveness even with no other
	 * change; all-KEEP over the same machine may no-op. */
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seeds[TB21J8_PROFILE_BALANCED];
	fake.state.gaming = 1;
	req = keep_request();
	req.gaming = TB21J8_REQUEST_ON;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && fake.commands == 1 && !fake.subes);
	assert(fake.cmd_log[0] == CMD_GAMING_ENABLE);
	assert(t.observed.gaming == 1 && t.observed.function == 1 &&
		t.observed.fcmo == 8 && t.observed.mode == 0x0f);
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seeds[TB21J8_PROFILE_BALANCED];
	fake.state.gaming = 1;
	req = keep_request();
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
	/* Explicit ON already effective with no other change is a no-op. */
	req = keep_request();
	req.gaming = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = gaming_effective(TB21J8_PROFILE_BALANCED);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
}

static void test_request_sube(void)
{
	struct fake fake;
	struct tb21j8_profile_transaction t;
	struct tb21j8_profile_request req;

	/* SMMC 2 base-KEEP changes insert the MMC recompute, because no
	 * other planned command runs the tail afterwards. */
	req = keep_request();
	req.sube = 0;
	fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && fake.commands == 1 && fake.subes == 1);
	assert(fake.sube_log[0] == 0);
	assert(fake.cmd_log[0] == CMD_MMC_PERF_ENABLE);
	assert(fake.reads == 6);
	assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_BALANCED_PERFORMANCE],
		sizeof(t.observed)));
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_BALANCED_PERFORMANCE);
	req = keep_request();
	req.sube = 1;
	fake = make_fake(TB21J8_PROFILE_BALANCED_PERFORMANCE);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.subes == 1);
	assert(fake.sube_log[0] == 1);
	assert(fake.cmd_log[0] == CMD_MMC_PERF_ENABLE);
	assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_PERFORMANCE],
		sizeof(t.observed)));
	/* SMMC != 2 leaves SUBE dormant: the bare write takes effect later
	 * and the observed state honestly stays CUSTOM-free balanced. */
	req = keep_request();
	req.sube = 0;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!fake.commands && fake.subes == 1 && fake.reads == 4);
	assert(t.observed.sube == 0 && t.observed.fcmo == 0);
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_BALANCED);
	req = keep_request();
	req.sube = 0;
	fake = make_fake(TB21J8_PROFILE_LOW_POWER);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!fake.commands && fake.subes == 1 && fake.reads == 4);
	assert(t.observed.sube == 0);
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_LOW_POWER);
	/* Explicit SUBE with a base that runs its own tail: the disable
	 * and the quiet enable bracket the write, no extra recompute.
	 * Quiet ownership requires an explicit intelligent decision
	 * (KEEP would conflict); the initial VAIM is clear either way. */
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	req.sube = 0;
	req.intelligent = 0;
	fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 2 && fake.subes == 1 && fake.reads == 8);
	assert(fake.cmd_log[0] == CMD_MMC_DISABLE);
	assert(fake.cmd_log[1] == CMD_QUIET_ENABLE);
	assert(fake.sube_log[0] == 0);
	assert(t.observed.sube == 0 && t.observed.fcmo == 4);
	assert(tb21j8_profile_classify(&t.observed) == TB21J8_PROFILE_QUIET);
	/* An equal explicit SUBE writes nothing. */
	req = keep_request();
	req.sube = 0;
	fake = make_fake(TB21J8_PROFILE_BALANCED_PERFORMANCE);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
}

static void test_request_preserved_fields(void)
{
	struct tb21j8_policy seed;
	struct fake fake;
	struct tb21j8_profile_transaction t;
	struct tb21j8_profile_request req;

	/* Unowned status flags, SMYH and a stale SAIM pass through a base
	 * transition untouched; the effective state honestly reports
	 * CUSTOM because of them. */
	seed = overlay_seed(TB21J8_PROFILE_BALANCED,
			    TB21J8_POLICY_FLAG_VFBC |
			    TB21J8_POLICY_FLAG_VMYH |
			    TB21J8_POLICY_FLAG_VAAA,
			    0x0f, 5, 0, 3);
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	/* KEEP legitimately preserves the stale SAIM residue; explicit
	 * OFF would have to clear it instead (covered separately). */
	req.intelligent = TB21J8_REQUEST_INTELLIGENT_KEEP;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && fake.commands == 1);
	assert(fake.cmd_log[0] == CMD_QUIET_ENABLE);
	assert(t.observed.smyh == 3 && t.observed.saim == 5);
	assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
				    TB21J8_POLICY_FLAG_VFBC |
				    TB21J8_POLICY_FLAG_VMYH |
				    TB21J8_POLICY_FLAG_VAAA |
				    TB21J8_POLICY_FLAG_VAQM));
	assert(t.observed.fcmo == 4 && t.observed.function == 6 &&
		t.observed.mode == 0x0f);
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_CUSTOM);
	/* Dormant SMYH survives a quiet-to-balanced transition. */
	seed = seeds[TB21J8_PROFILE_QUIET];
	seed.smyh = 2;
	req = keep_request();
	req.vaqm = TB21J8_REQUEST_OFF;
	fake = make_fake(TB21J8_PROFILE_QUIET);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_VAQM_DISABLE);
	assert(t.observed.smyh == 2 && t.observed.fcmo == 0);
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_CUSTOM);
	/* SAIM is retained unless the request itself touches intelligent
	 * mode; the mode word stays 0x0f while VAIM is clear. */
	seed = seeds[TB21J8_PROFILE_BALANCED];
	seed.saim = 7;
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	req.intelligent = TB21J8_REQUEST_INTELLIGENT_KEEP;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_QUIET_ENABLE);
	assert(t.observed.saim == 7 && t.observed.mode == 0x0f);
	assert(t.observed.fcmo == 4);
}

static void test_request_step_failures(void)
{
	struct tb21j8_policy seed = gaming_effective(TB21J8_PROFILE_BALANCED);
	struct tb21j8_policy after_disable;
	struct tb21j8_policy mid;
	struct fake fake;
	struct tb21j8_profile_transaction t;
	struct tb21j8_profile_request req;
	unsigned int k;

	seed.flags |= TB21J8_POLICY_FLAG_VAQM;
	after_disable = seeds[TB21J8_PROFILE_BALANCED];
	mid = seeds[TB21J8_PROFILE_BALANCED];
	mid.gaming = 1;
	/* Plan: VAQM disable, gaming disable, tail recompute. Apply-then-
	 * error and before-effect failure at every step position, plus a
	 * verification read failure at every step position; every failure
	 * stops all further writes, keeps dirty, and never rolls back. */
	for (k = 0; k < 3; k++) {
		req = keep_request();
		req.base = TB21J8_PROFILE_BALANCED;
		req.gaming = TB21J8_REQUEST_OFF;
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seed;
		fake.cmd_fails = 1U << k;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(fake.commands == k + 1 && !fake.subes);
		assert(fake.reads == 4 + 2 * k);
		if (k == 0)
			assert(!memcmp(&t.observed, &seed, sizeof(t.observed)));
		else if (k == 1)
			assert(!memcmp(&t.observed, &mid, sizeof(t.observed)));
		else
			assert(!memcmp(&t.observed, &after_disable,
				sizeof(t.observed)));
	}
	for (k = 0; k < 3; k++) {
		req = keep_request();
		req.base = TB21J8_PROFILE_BALANCED;
		req.gaming = TB21J8_REQUEST_OFF;
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seed;
		fake.cmd_fails_after = 1U << k;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(fake.commands == k + 1 && !fake.subes);
		assert(fake.reads == 4 + 2 * k);
		/* The recovery observation reports the applied effect:
		 * step 0 leaves gaming effective over the cleared quiet
		 * flag, later steps leave the gaming-disabled state. */
		if (k == 0)
			assert(!memcmp(&t.observed, &mid, sizeof(t.observed)));
		else
			assert(!memcmp(&t.observed, &after_disable,
				sizeof(t.observed)));
	}
	for (k = 0; k < 3; k++) {
		req = keep_request();
		req.base = TB21J8_PROFILE_BALANCED;
		req.gaming = TB21J8_REQUEST_OFF;
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seed;
		fake.read_fails = 1U << (2 + 2 * k);
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(fake.commands == k + 1 && !fake.subes);
		assert(fake.reads == 5 + 2 * k);
		if (k == 0)
			assert(!memcmp(&t.observed, &mid, sizeof(t.observed)));
		else
			assert(!memcmp(&t.observed, &after_disable,
				sizeof(t.observed)));
	}
	/* SUBE-inclusive plan: [SUBE write, VSTP enable]; every mutator
	 * failure position keeps the applied prefix and stops the rest. */
	{
		req = keep_request();
		req.sube = 0;
		req.vstp = TB21J8_REQUEST_ON;
		fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
		fake.sube_fails = 1;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
		assert(t.operation_error == -EIO);
		assert(t.recovery_error == -EUCLEAN);
		assert(t.dirty && t.observed_valid);
		assert(!fake.commands && fake.subes == 1 && fake.reads == 4);
		assert(fake.state.sube == 1);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_PERFORMANCE);

		req = keep_request();
		req.sube = 0;
		req.vstp = TB21J8_REQUEST_ON;
		fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
		fake.sube_fails_after = 1;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
		assert(t.dirty && t.observed_valid);
		assert(!fake.commands && fake.subes == 1 && fake.reads == 4);
		assert(fake.state.sube == 0);
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);

		req = keep_request();
		req.sube = 0;
		req.vstp = TB21J8_REQUEST_ON;
		fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
		fake.cmd_fails = 1;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
		assert(t.dirty && t.observed_valid);
		assert(fake.commands == 1 && fake.subes == 1 &&
			fake.reads == 6);
		assert(fake.state.sube == 0);
		assert(!(fake.state.flags & TB21J8_POLICY_FLAG_VSTP));
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);

		req = keep_request();
		req.sube = 0;
		req.vstp = TB21J8_REQUEST_ON;
		fake = make_fake(TB21J8_PROFILE_PERFORMANCE);
		fake.cmd_fails_after = 1;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
		assert(t.dirty && t.observed_valid);
		assert(fake.commands == 1 && fake.subes == 1 &&
			fake.reads == 6);
		assert(fake.state.flags == (TB21J8_POLICY_FLAG_VSTD |
					    TB21J8_POLICY_FLAG_VMMC |
					    TB21J8_POLICY_FLAG_VSTP));
		assert(fake.state.sube == 0 && fake.state.fcmo == 1);
		/* The VSTP overlay keeps the effective state CUSTOM even
		 * though the SMMC 2 / SUBE 0 FCMO 1 resolution applied. */
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_CUSTOM);
	}
}

static void test_request_bounds_and_logs(void)
{
	/* Worst derived plan: base BALANCED owns the quiet and MMC clears,
	 * the explicit choices clear VAPM/VSTP/VIEP/VIBS, the intelligent
	 * mode is set, SUBE is written, and gaming is disabled with its
	 * tail recompute - ten bounded mutations, all exact-prediction
	 * verified. */
	struct tb21j8_policy seed = overlay_seed(TB21J8_PROFILE_BALANCED,
						 TB21J8_POLICY_FLAG_VSTP |
						 TB21J8_POLICY_FLAG_VAPM |
						 TB21J8_POLICY_FLAG_VAQM |
						 TB21J8_POLICY_FLAG_VIEP |
						 TB21J8_POLICY_FLAG_VIBS |
						 TB21J8_POLICY_FLAG_VMMC,
						 2, 0, 1, 0);
	static const unsigned int expected[9] = {
		CMD_VAQM_DISABLE, CMD_VAPM_DISABLE, CMD_VSTP_DISABLE,
		CMD_VIEP_DISABLE, CMD_VIBS_DISABLE, CMD_MMC_DISABLE,
		CMD_VAIM_ON_1, CMD_GAMING_DISABLE, CMD_TAIL_RECOMPUTE,
	};
	struct tb21j8_profile_request req = keep_request();
	struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
	struct tb21j8_profile_transaction t = make_transaction(&fake);
	unsigned int i;

	seed.sube = seeds[TB21J8_PROFILE_BALANCED].sube;
	req.base = TB21J8_PROFILE_BALANCED;
	req.vstp = TB21J8_REQUEST_OFF;
	req.vapm = TB21J8_REQUEST_OFF;
	req.viep = TB21J8_REQUEST_OFF;
	req.vibs = TB21J8_REQUEST_OFF;
	req.intelligent = 1;
	req.gaming = TB21J8_REQUEST_OFF;
	req.sube = 0;
	assert(tb21j8_profile_request_check(&req) == 0);
	fake.state = seed;
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && t.observed_valid);
	assert(!t.operation_error && !t.recovery_error);
	assert(t.requested == TB21J8_PROFILE_BALANCED);
	assert(fake.commands == 9 && fake.subes == 1);
	for (i = 0; i < 9; i++)
		assert(fake.cmd_log[i] == expected[i]);
	assert(fake.sube_log[0] == 0);
	assert(fake.reads == 2 + 2 * 10);
	assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
				    TB21J8_POLICY_FLAG_VAIM));
	assert(t.observed.saim == 1 && t.observed.smmc == 0x0f &&
		t.observed.sube == 0 && !t.observed.gaming);
	assert(t.observed.fcmo == 9 && t.observed.function == 0x0d &&
		t.observed.mode == 1);
	assert(tb21j8_profile_classify(&t.observed) == TB21J8_PROFILE_CUSTOM);
}

static void test_request_vaim_conflicts(void)
{
	struct tb21j8_policy seed = overlay_seed(TB21J8_PROFILE_BALANCED,
						 TB21J8_POLICY_FLAG_VAIM,
						 0x0f, 1, 0, 0);
	struct tb21j8_policy vapm_seed = overlay_seed(TB21J8_PROFILE_BALANCED,
						      TB21J8_POLICY_FLAG_VAPM,
						      0x0f, 0, 0, 0);
	struct fake fake;
	struct tb21j8_profile_transaction t;
	struct tb21j8_profile_request req;

	/* Explicit intelligent 1 with quiet KEEP resolving ON: the
	 * stateless check passes, the resolved conflict is rejected
	 * -EBUSY after the stable snapshot and before any write. */
	req = keep_request();
	req.intelligent = 1;
	assert(tb21j8_profile_request_check(&req) == 0);
	fake = make_fake(TB21J8_PROFILE_QUIET);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EBUSY);
	assert(t.operation_error == -EBUSY && !t.recovery_error);
	assert(!t.dirty && t.observed_valid);
	assert(!fake.commands && !fake.subes && fake.reads == 2);
	assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_QUIET],
		sizeof(t.observed)));
	/* Explicit intelligent 2 with an active VAPM overlay kept. */
	req = keep_request();
	req.intelligent = 2;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = vapm_seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EBUSY);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
	/* KEEP of an active VAIM with an explicit VAQM/VAPM on, or with a
	 * quiet base, is the same resolved conflict. */
	req = keep_request();
	req.vaqm = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EBUSY);
	assert(!t.dirty && !fake.commands && !fake.subes);
	req = keep_request();
	req.vapm = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EBUSY);
	assert(!t.dirty && !fake.commands && !fake.subes);
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == -EBUSY);
	assert(!t.dirty && !fake.commands && !fake.subes && fake.reads == 2);
	/* A clean, inactive KEEP with a quiet base is satisfiable and
	 * succeeds without any intelligent-mode command. */
	req = keep_request();
	req.base = TB21J8_PROFILE_QUIET;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(!t.dirty && fake.commands == 1);
	assert(fake.cmd_log[0] == CMD_QUIET_ENABLE);
	assert(tb21j8_profile_classify(&t.observed) ==
		TB21J8_PROFILE_QUIET);
	/* KEEP of an active VAIM with an unrelated overlay change keeps
	 * the flag (VSTP does not erase it) and satisfies the intent. */
	req = keep_request();
	req.vstp = TB21J8_REQUEST_ON;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = seed;
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_VSTP_ENABLE);
	assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
				    TB21J8_POLICY_FLAG_VAIM |
				    TB21J8_POLICY_FLAG_VSTP));
	/* Explicit OFF clears stale SAIM residue even with the VAIM flag
	 * already clear, for residue values 1, 2 and arbitrary. */
	for (unsigned int saim = 0; saim <= 2; saim++) {
		unsigned int probe = saim ? saim : 7;

		req = keep_request();
		req.intelligent = 0;
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seeds[TB21J8_PROFILE_BALANCED];
		fake.state.saim = probe;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == 0);
		assert(!t.dirty && fake.commands == 1 && !fake.subes);
		assert(fake.cmd_log[0] == CMD_VAIM_DISABLE);
		assert(t.observed.saim == 0);
		assert(!(t.observed.flags & TB21J8_POLICY_FLAG_VAIM));
		assert(!memcmp(&t.observed,
			&seeds[TB21J8_PROFILE_BALANCED],
			sizeof(t.observed)));
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED);
	}
	/* Explicit OFF over an active VAIM also emits exactly the one
	 * disable (covered for SAIM 1 above; SAIM 2 here). */
	req = keep_request();
	req.intelligent = 0;
	fake = make_fake(TB21J8_PROFILE_BALANCED);
	fake.state = overlay_seed(TB21J8_PROFILE_BALANCED,
				  TB21J8_POLICY_FLAG_VAIM, 0x0f, 2, 0, 0);
	t = make_transaction(&fake);
	assert(tb21j8_profile_request_apply(&t, &req) == 0);
	assert(fake.commands == 1 && fake.cmd_log[0] == CMD_VAIM_DISABLE);
	assert(t.observed.saim == 0);
}

static void test_request_failure_matrix(void)
{
	/* The ten-mutation worst plan: base BALANCED owns the quiet and
	 * MMC clears, VAPM/VSTP/VIEP/VIBS OFF, VAIM on, SUBE written,
	 * gaming disabled with its tail recompute. */
	struct tb21j8_policy seed = overlay_seed(TB21J8_PROFILE_BALANCED,
						 TB21J8_POLICY_FLAG_VSTP |
						 TB21J8_POLICY_FLAG_VAPM |
						 TB21J8_POLICY_FLAG_VAQM |
						 TB21J8_POLICY_FLAG_VIEP |
						 TB21J8_POLICY_FLAG_VIBS |
						 TB21J8_POLICY_FLAG_VMMC,
						 2, 0, 1, 0);
	struct tb21j8_policy final = { .fcmo = 9, .sube = 0,
		.function = 0x0d, .mode = 1, .flags = 0x2001,
		.saim = 1, .smmc = 0x0f };
	struct tb21j8_profile_request req = keep_request();
	unsigned int k, after;

	seed.sube = seeds[TB21J8_PROFILE_BALANCED].sube;
	req.base = TB21J8_PROFILE_BALANCED;
	req.vstp = TB21J8_REQUEST_OFF;
	req.vapm = TB21J8_REQUEST_OFF;
	req.viep = TB21J8_REQUEST_OFF;
	req.vibs = TB21J8_REQUEST_OFF;
	req.intelligent = 1;
	req.gaming = TB21J8_REQUEST_OFF;
	req.sube = 0;
	assert(tb21j8_profile_request_check(&req) == 0);
	/* Every mutation position fails before its effect and after
	 * applying it; each failure stops all further writes, keeps dirty
	 * ownership (asserted by the mutator callbacks themselves) and
	 * never rolls back. Mutation 7 is the SUBE write. */
	for (k = 0; k < 10; k++) {
		for (after = 0; after < 2; after++) {
			struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
			struct tb21j8_profile_transaction t =
				make_transaction(&fake);

			fake.state = seed;
			fake.owner = &t;
			if (k == 7) {
				if (after)
					fake.sube_fails_after = 1;
				else
					fake.sube_fails = 1;
			} else {
				unsigned int call = k < 7 ? k : k - 1;

				if (after)
					fake.cmd_fails_after = 1U << call;
				else
					fake.cmd_fails = 1U << call;
			}
			assert(tb21j8_profile_request_apply(&t, &req) == -EIO);
			assert(t.operation_error == -EIO);
			assert(t.recovery_error == -EUCLEAN);
			assert(t.dirty && t.observed_valid);
			assert(fake.commands == (k < 7 ? k + 1 : k));
			assert(fake.subes == (k >= 7 ? 1u : 0u));
			assert(fake.reads == 4 + 2 * k);
			assert(!memcmp(&t.observed, &fake.state,
				sizeof(t.observed)));
			if (k == 9 && after) {
				/* Only the last uncertain completion has
				 * the full plan applied. */
				assert(!memcmp(&t.observed, &final,
					sizeof(t.observed)));
				assert(tb21j8_profile_classify(&t.observed) ==
					TB21J8_PROFILE_CUSTOM);
			}
		}
	}
}

static void test_vapm_coexistence(void)
{
	unsigned int mode, action;

	for (mode = 1; mode <= 2; mode++) {
		for (action = 0; action < 3; action++) {
			struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
			struct tb21j8_profile_transaction t = make_transaction(&fake);
			struct tb21j8_profile_request req = keep_request();
			struct tb21j8_policy seed = gaming_effective(TB21J8_PROFILE_BALANCED);

			seed.flags |= TB21J8_POLICY_FLAG_VAPM | TB21J8_POLICY_FLAG_VAIM;
			seed.saim = mode;
			fake.state = seed;
			if (action)
				req.gaming = TB21J8_REQUEST_OFF;
			if (action == 2)
				req.intelligent = 0;
			assert(tb21j8_profile_request_apply(&t, &req) ==
				(action == 1 ? -EBUSY : 0));
			assert(!t.dirty && t.observed_valid && !fake.subes);
			if (action < 2) {
				/* KEEP is a no-op; gaming OFF cannot erase kept VAIM. */
				assert(!fake.commands && fake.reads == 2);
				assert(!memcmp(&t.observed, &seed, sizeof(seed)));
				continue;
			}
			assert(fake.commands == 3 && fake.reads == 8);
			assert(fake.cmd_log[0] == CMD_VAIM_DISABLE);
			assert(fake.cmd_log[1] == CMD_GAMING_DISABLE);
			assert(fake.cmd_log[2] == CMD_TAIL_RECOMPUTE);
			assert(t.observed.flags ==
				(TB21J8_POLICY_FLAG_VSTD | TB21J8_POLICY_FLAG_VAPM));
			assert(!t.observed.gaming && !t.observed.saim);
			assert(t.observed.fcmo == 3 && t.observed.function == 5 &&
				t.observed.mode == 15);
			assert(tb21j8_profile_classify(&t.observed) == TB21J8_PROFILE_CUSTOM);
		}
	}
}

static void test_request_ownership_and_coexistence(void)
{
	/* Base ownership covers the hidden SMMC mode even with VMMC
	 * already clear: SMMC 0 residue is driven back to 0x0f. */
	{
		struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
		struct tb21j8_profile_transaction t = make_transaction(&fake);
		struct tb21j8_profile_request req = keep_request();

		fake.state = seeds[TB21J8_PROFILE_BALANCED];
		fake.state.smmc = 0;
		assert(tb21j8_profile_classify(&fake.state) ==
			TB21J8_PROFILE_CUSTOM);
		req.base = TB21J8_PROFILE_BALANCED;
		assert(tb21j8_profile_request_apply(&t, &req) == 0);
		assert(!t.dirty && fake.commands == 1 && !fake.subes);
		assert(fake.cmd_log[0] == CMD_MMC_DISABLE);
		assert(t.observed.smmc == 0x0f);
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_BALANCED],
			sizeof(t.observed)));
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_BALANCED);
	}
	{
		/* Quiet base from the same seed: the owned SMMC clear
		 * precedes the quiet enable. */
		struct fake fake = make_fake(TB21J8_PROFILE_BALANCED);
		struct tb21j8_profile_transaction t = make_transaction(&fake);
		struct tb21j8_profile_request req = keep_request();

		fake.state = seeds[TB21J8_PROFILE_BALANCED];
		fake.state.smmc = 0;
		req.base = TB21J8_PROFILE_QUIET;
		assert(tb21j8_profile_request_apply(&t, &req) == 0);
		assert(!t.dirty && fake.commands == 2 && !fake.subes);
		assert(fake.cmd_log[0] == CMD_MMC_DISABLE);
		assert(fake.cmd_log[1] == CMD_QUIET_ENABLE);
		assert(t.observed.smmc == 0x0f && t.observed.fcmo == 4);
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_QUIET],
			sizeof(t.observed)));
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_QUIET);
	}
	/* Gaming-effective coexistence: VAQM and VAIM coexist in the
	 * latent flags only while gaming is effective, and the state is
	 * accepted. A blanket resolved-conflict rejection would wrongly
	 * refuse the no-op and gaming-only operations below. */
	{
		struct tb21j8_policy seed = seeds[TB21J8_PROFILE_QUIET];
		struct fake fake;
		struct tb21j8_profile_transaction t;
		struct tb21j8_profile_request req;

		seed.flags |= TB21J8_POLICY_FLAG_VAIM;
		seed.saim = 1;
		seed.gaming = 1;
		seed.function = 1;
		seed.fcmo = 8;
		seed.mode = 0x0f;
		/* All-KEEP is a legitimate no-op over the coexistence. */
		req = keep_request();
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seed;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == 0);
		assert(!t.dirty && !fake.commands && !fake.subes &&
			fake.reads == 2);
		assert(!memcmp(&t.observed, &seed, sizeof(t.observed)));
		/* Gaming-only disable loses the KEPT active VAIM to the
		 * recompute tail (VAQM branch erases it): rejected
		 * -EBUSY after the snapshot and before any write. */
		req = keep_request();
		req.gaming = TB21J8_REQUEST_OFF;
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seed;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == -EBUSY);
		assert(t.operation_error == -EBUSY && !t.recovery_error);
		assert(!t.dirty && t.observed_valid);
		assert(!fake.commands && !fake.subes && fake.reads == 2);
		assert(!memcmp(&t.observed, &seed, sizeof(t.observed)));
		/* Explicit OFF of the intelligent mode allows the same
		 * operation: VAIM is cleared before gaming goes down. */
		req = keep_request();
		req.gaming = TB21J8_REQUEST_OFF;
		req.intelligent = 0;
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seed;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == 0);
		assert(!t.dirty && fake.commands == 3 && !fake.subes);
		assert(fake.cmd_log[0] == CMD_VAIM_DISABLE);
		assert(fake.cmd_log[1] == CMD_GAMING_DISABLE);
		assert(fake.cmd_log[2] == CMD_TAIL_RECOMPUTE);
		assert(t.observed.gaming == 0 && t.observed.saim == 0);
		assert(!(t.observed.flags & TB21J8_POLICY_FLAG_VAIM));
		assert(t.observed.fcmo == 4 && t.observed.function == 6);
		assert(!memcmp(&t.observed, &seeds[TB21J8_PROFILE_QUIET],
			sizeof(t.observed)));
		assert(tb21j8_profile_classify(&t.observed) ==
			TB21J8_PROFILE_QUIET);
		/* Gaming-only disable without flag coexistence loses
		 * nothing: the retained VAIM survives the recompute tail
		 * and the operation is allowed. */
		seed = gaming_effective(TB21J8_PROFILE_BALANCED);
		seed.flags |= TB21J8_POLICY_FLAG_VAIM;
		seed.saim = 1;
		req = keep_request();
		req.gaming = TB21J8_REQUEST_OFF;
		fake = make_fake(TB21J8_PROFILE_BALANCED);
		fake.state = seed;
		t = make_transaction(&fake);
		assert(tb21j8_profile_request_apply(&t, &req) == 0);
		assert(!t.dirty && fake.commands == 2 && !fake.subes);
		assert(fake.cmd_log[0] == CMD_GAMING_DISABLE);
		assert(fake.cmd_log[1] == CMD_TAIL_RECOMPUTE);
		assert(t.observed.flags == (TB21J8_POLICY_FLAG_VSTD |
					    TB21J8_POLICY_FLAG_VAIM));
		assert(t.observed.saim == 1 && t.observed.fcmo == 9 &&
			t.observed.function == 0x0d && t.observed.mode == 1);
	}
}

static void test_explicit_reconciliation(void)
{
	struct fake fake = make_fake(TB21J8_PROFILE_LOW_POWER);
	struct tb21j8_profile_transaction t = make_transaction(&fake);
	struct tb21j8_policy before;
	unsigned int commands, reads;

	assert(tb21j8_profile_reconcile(NULL) == -EINVAL);
	fake.cmd_fails_after = 1;
	assert(tb21j8_profile_apply(&t, TB21J8_PROFILE_BALANCED) == -EIO);
	assert(t.dirty && t.operation_error == -EIO);
	before = t.before;
	commands = fake.commands;
	reads = fake.reads;
	/* A later autonomous state is adopted, not overwritten by the request. */
	fake.state = gaming_effective(TB21J8_PROFILE_BALANCED);
	t.command = NULL;
	t.sube = NULL;
	assert(tb21j8_profile_reconcile(&t) == 0);
	assert(!t.dirty && t.observed_valid && !t.recovery_error);
	assert(t.operation_error == -EIO && t.requested == TB21J8_PROFILE_BALANCED);
	assert(!memcmp(&t.before, &before, sizeof(before)));
	assert(!memcmp(&t.observed, &fake.state, sizeof(t.observed)));
	assert(fake.commands == commands && !fake.subes && fake.reads == reads + 2);
	/* A failed explicit observation must not release dirty ownership. */
	t.dirty = 1;
	fake.reads = 0;
	fake.read_fails = 1;
	assert(tb21j8_profile_reconcile(&t) == -EIO);
	assert(t.dirty && !t.observed_valid && t.recovery_error == -EIO);
	fake.reads = 0;
	fake.read_fails = 0;
	fake.unstable = 1;
	fake.unstable_at = 0;
	assert(tb21j8_profile_reconcile(&t) == -EAGAIN);
	assert(t.dirty && !t.observed_valid && t.recovery_error == -EAGAIN);
	assert(fake.reads == 4 && fake.commands == commands && !fake.subes);
	fake.unstable = 0;
	fake.state.fcmo = 256;
	assert(tb21j8_profile_reconcile(&t) == -EINVAL);
	assert(t.dirty && !t.observed_valid && t.recovery_error == -EINVAL);
	/* Adoption does not certify that a subsequent request can be executed. */
	fake.state = seeds[TB21J8_PROFILE_BALANCED];
	fake.state.fcmo = 255;
	assert(tb21j8_profile_reconcile(&t) == 0);
	assert(!t.dirty && t.observed_valid && !t.recovery_error);
	assert(t.observed.fcmo == 255 && t.operation_error == -EIO);
	assert(!memcmp(&t.before, &before, sizeof(before)));
	{
		struct tb21j8_profile_request req = keep_request();

		t.command = fake_command;
		t.sube = fake_sube;
		assert(tb21j8_profile_request_apply(&t, &req) == -EUCLEAN);
		assert(!t.dirty && fake.commands == commands && !fake.subes);
	}
	t.dirty = 1;
	t.read = NULL;
	assert(tb21j8_profile_reconcile(&t) == -EINVAL);
	assert(t.dirty);
}

int main(void)
{
	test_invalid_input();
	test_canonical_transitions();
	test_same_profile();
	test_sube_writes();
	test_step_mutation_failures();
	test_uncertain_completions();
	test_observation_outcomes();
	test_readback_mismatch();
	test_autonomous_mutations();
	test_initial_read_failures();
	test_custom_reject();
	test_request_contradictions();
	test_request_initial_rejects();
	test_request_overlays();
	test_interrupted_recovery();
	test_request_intelligent();
	test_request_gaming();
	test_request_sube();
	test_request_preserved_fields();
	test_request_step_failures();
	test_request_bounds_and_logs();
	test_request_vaim_conflicts();
	test_request_failure_matrix();
	test_request_ownership_and_coexistence();
	test_vapm_coexistence();
	test_explicit_reconciliation();
	return 0;
}
