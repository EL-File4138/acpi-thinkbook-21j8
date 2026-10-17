// SPDX-License-Identifier: GPL-2.0-only
#include <linux/string.h>
#include <linux/slab.h>
#include <crypto/hash.h>
#include <crypto/sha2.h>
#include "policy_kernel.h"
#include "../integration/ideapad/thinkbook-bridge.h"

static int field(const char *path, unsigned int *value)
{
	acpi_handle handle;
	acpi_object_type type;
	unsigned long long raw;

	if (ACPI_FAILURE(acpi_get_handle(NULL, (char *)path, &handle)) ||
	    ACPI_FAILURE(acpi_get_type(handle, &type)) ||
	    type != ACPI_TYPE_LOCAL_REGION_FIELD)
		return -ENODEV;
	if (ACPI_FAILURE(acpi_evaluate_integer(handle, NULL, NULL, &raw)))
		return -EIO;
	if (raw > 0xffffffffULL)
		return -ERANGE;
	*value = raw;
	return 0;
}

static int sample(void *context, struct tb21j8_policy *p)
{
	static const char * const flags[] = {
		"\\VSTD", NULL, "\\VFBC", "\\VMYH", "\\VSTP", "\\VAPM",
		"\\VAQM", "\\VIEP", "\\VIBS", NULL, "\\VAAA", "\\VMMC",
		NULL, "\\VAIM",
	};
	struct { const char *path; unsigned int *value; } fields[] = {
		{ "\\_SB.PC00.LPCB.EC0.FCMO", &p->fcmo },
		{ "\\SUBE", &p->sube }, { "\\CICF", &p->function },
		{ "\\CICM", &p->mode }, { "\\VGKM", &p->gaming },
		{ "\\SMYH", &p->smyh }, { "\\SMMC", &p->smmc },
		{ "\\SAIM", &p->saim },
	};
	unsigned int i, value;
	int ret;

	memset(p, 0, sizeof(*p));
	for (i = 0; i < ARRAY_SIZE(fields); i++) {
		ret = field(fields[i].path, fields[i].value);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(flags); i++) {
		if (!flags[i])
			continue;
		ret = field(flags[i], &value);
		if (ret)
			return ret;
		if (value > 1)
			return -ERANGE;
		p->flags |= value << i;
	}
	return tb21j8_policy_validate(p);
}

struct policy_snapshot_context {
	struct tb21j8_policy_control *control;
	struct tb21j8_policy *snapshot;
};

static enum platform_profile_option effective_profile(const struct tb21j8_policy *p);

static int snapshot_locked(acpi_handle handle, void *context,
			   enum platform_profile_option *profile)
{
	struct policy_snapshot_context *ctx = context;
	struct tb21j8_policy_control *control = ctx->control;
	struct tb21j8_policy result;
	int ret;

	if (control->io_lock)
		mutex_lock(control->io_lock);
	mutex_lock(&control->lock);
	ret = control->blocked ? -EBUSY : tb21j8_policy_collect(sample, NULL, &result);
	mutex_unlock(&control->lock);
	if (control->io_lock)
		mutex_unlock(control->io_lock);
	if (!ret) {
		if (ctx->snapshot)
			*ctx->snapshot = result;
		*profile = effective_profile(&result);
	}
	return ret;
}

int tb21j8_policy_snapshot(acpi_handle vpc, struct tb21j8_policy_control *control,
			   struct tb21j8_policy *snapshot)
{
	struct tb21j8_policy result;
	struct policy_snapshot_context ctx = {
		.control = control,
		.snapshot = &result,
	};
	int ret;

	if (!control || !snapshot)
		return -EINVAL;
	ret = ideapad_tb21j8_transaction(vpc, snapshot_locked, &ctx, false);
	if (!ret)
		*snapshot = result;
	return ret;
}

int tb21j8_policy_refresh(acpi_handle vpc, struct tb21j8_policy_control *control)
{
	struct policy_snapshot_context ctx = {
		.control = control,
	};

	if (!control)
		return -EINVAL;
	return ideapad_tb21j8_transaction(vpc, snapshot_locked, &ctx, true);
}

struct policy_execution {
	struct tb21j8_policy_control *control;
	const struct tb21j8_profile_request *request;
	bool reconcile;
};

static int command(void *context, unsigned int value)
{
	union acpi_object argument = { .type = ACPI_TYPE_INTEGER };
	struct acpi_object_list arguments = { .count = 1, .pointer = &argument };
	unsigned long long result;

	argument.integer.value = value;
	if (ACPI_FAILURE(acpi_evaluate_integer(context, "DYTC", &arguments, &result)))
		return -EIO;
	return (result & 0xff) == 1 ? 0 : -EIO;
}

/* The fixed NVS address is authorized only by the exact audited DSDT bytes. */
static int sube_provenance(void)
{
	static const u8 expected[SHA256_DIGEST_SIZE] =
		"\x60\xbc\x0e\xdf\xdd\xa0\xec\xc2\x57\x22\x58\xac\xa0\x1a\xba\xc2"
		"\x4c\xc4\x3c\xc0\xda\xdc\x78\xde\x50\x1a\x74\xdf\x71\x2f\xa9\x08";
	struct acpi_table_header *table;
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	u8 digest[SHA256_DIGEST_SIZE];
	int ret = -ENODEV;

	if (ACPI_FAILURE(acpi_get_table(ACPI_SIG_DSDT, 0, &table)))
		return ret;
	if (table->length != 638783)
		goto put;
	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm)) {
		ret = PTR_ERR(tfm);
		goto put;
	}
	desc = kmalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc) {
		ret = -ENOMEM;
		goto free_tfm;
	}
	desc->tfm = tfm;
	ret = crypto_shash_digest(desc, (const u8 *)table, table->length, digest);
	if (!ret && memcmp(digest, expected, sizeof(digest)))
		ret = -ENODEV;
	kfree(desc);
free_tfm:
	crypto_free_shash(tfm);
put:
	acpi_put_table(table);
	return ret;
}

static int write_sube(void *context, unsigned int value)
{
	struct acpi_generic_address gas = {
		.space_id = ACPI_ADR_SPACE_SYSTEM_MEMORY,
		.bit_width = 8, .access_width = 1, .address = 0x4190D2A7ULL,
	};
	unsigned int before, after;
	u64 raw;
	u32 lock;
	int ret;

	if (value > 1)
		return -EINVAL;
	ret = sube_provenance();
	if (ret)
		return ret;
	ret = field("\\SUBE", &before);
	if (ret)
		return ret;
	if (before > 1)
		return -ERANGE;
	if (ACPI_FAILURE(acpi_acquire_global_lock(5000, &lock)))
		return -ETIMEDOUT;
	/* Never evaluate a Lock RegionField while holding the ACPI global lock. */
	ret = -EIO;
	if (ACPI_FAILURE(acpi_read(&raw, &gas)))
		goto unlock;
	if (raw != before) {
		ret = -EUCLEAN;
		goto unlock;
	}
	if (raw != value && ACPI_FAILURE(acpi_write(value, &gas)))
		goto unlock;
	if (ACPI_FAILURE(acpi_read(&raw, &gas)) || raw != value)
		goto unlock;
	ret = 0;
unlock:
	acpi_release_global_lock(lock);
	if (ret)
		return ret;
	ret = field("\\SUBE", &after);
	if (ret)
		return ret;
	/* Uncertain completion stays dirty in the executor; never replay old NVS. */
	return after == value ? 0 : -EUCLEAN;
}

static enum platform_profile_option effective_profile(const struct tb21j8_policy *p)
{
	switch (tb21j8_profile_classify(p)) {
	case TB21J8_PROFILE_LOW_POWER: return PLATFORM_PROFILE_LOW_POWER;
	case TB21J8_PROFILE_QUIET: return PLATFORM_PROFILE_QUIET;
	case TB21J8_PROFILE_BALANCED: return PLATFORM_PROFILE_BALANCED;
	case TB21J8_PROFILE_BALANCED_PERFORMANCE: return PLATFORM_PROFILE_BALANCED_PERFORMANCE;
	case TB21J8_PROFILE_PERFORMANCE: return PLATFORM_PROFILE_PERFORMANCE;
	default: return PLATFORM_PROFILE_CUSTOM;
	}
}

int tb21j8_policy_passive(struct tb21j8_policy *snapshot)
{
	return tb21j8_policy_collect(sample, NULL, snapshot);
}

int tb21j8_ac_passive(unsigned int *online)
{
	unsigned int value;
	int ret = field("\\_SB.PC00.LPCB.EC0.ADPT", &value);

	if (ret)
		return ret;
	if (value > 1)
		return -ERANGE;
	*online = value;
	return 0;
}

static int execute_locked(acpi_handle handle, void *context,
			  enum platform_profile_option *profile)
{
	struct policy_execution *execution = context;
	struct tb21j8_policy_control *control = execution->control;
	struct tb21j8_profile_transaction *t = &control->transaction;
	struct tb21j8_profile_intent intent;
	struct tb21j8_policy before;
	int ret, required;

	if (control->io_lock)
		mutex_lock(control->io_lock);
	mutex_lock(&control->lock);
	if (control->blocked) {
		mutex_unlock(&control->lock);
		if (control->io_lock)
			mutex_unlock(control->io_lock);
		return -EBUSY;
	}
	t->context = handle;
	if (execution->reconcile) {
		ret = tb21j8_profile_reconcile(t);
		goto out;
	}
	ret = tb21j8_profile_request_check(execution->request);
	if (ret)
		goto out;
	if (t->dirty) {
		ret = -EBUSY;
		goto out;
	}
	ret = tb21j8_policy_collect(sample, NULL, &before);
	if (ret)
		goto out;
	required = execution->request->sube;
	if (execution->request->base != TB21J8_REQUEST_BASE_KEEP) {
		ret = tb21j8_profile_intent(execution->request->base, &intent);
		if (ret)
			goto out;
		if (intent.sube >= 0)
			required = intent.sube;
	}
	if (required >= 0 && required != before.sube) {
		ret = sube_provenance();
		if (ret)
			goto out;
	}
	ret = tb21j8_profile_request_apply(t, execution->request);
out:
	*profile = !ret && t->observed_valid ? effective_profile(&t->observed) :
		PLATFORM_PROFILE_CUSTOM;
	t->context = NULL;
	mutex_unlock(&control->lock);
	if (control->io_lock)
		mutex_unlock(control->io_lock);
	return ret;
}

int tb21j8_policy_provider_get(acpi_handle vpc, struct tb21j8_policy_control *control,
			     enum platform_profile_option *effective)
{
	struct tb21j8_policy p;
	int ret;

	if (control->io_lock)
		mutex_lock(control->io_lock);
	mutex_lock(&control->lock);
	ret = control->blocked ? -EBUSY : tb21j8_policy_collect(sample, NULL, &p);
	*effective = ret ? PLATFORM_PROFILE_CUSTOM : effective_profile(&p);
	mutex_unlock(&control->lock);
	if (control->io_lock)
		mutex_unlock(control->io_lock);
	return ret;
}

int tb21j8_policy_provider_set(acpi_handle vpc, struct tb21j8_policy_control *control,
			     enum platform_profile_option requested,
			     enum platform_profile_option *effective)
{
	struct tb21j8_profile_request request = {
		.base = TB21J8_REQUEST_BASE_KEEP, .intelligent = -1, .sube = -1,
	};
	struct policy_execution execution = { .control = control, .request = &request };

	switch (requested) {
	case PLATFORM_PROFILE_LOW_POWER: request.base = TB21J8_PROFILE_LOW_POWER; break;
	case PLATFORM_PROFILE_QUIET: request.base = TB21J8_PROFILE_QUIET; break;
	case PLATFORM_PROFILE_BALANCED: request.base = TB21J8_PROFILE_BALANCED; break;
	case PLATFORM_PROFILE_BALANCED_PERFORMANCE:
		request.base = TB21J8_PROFILE_BALANCED_PERFORMANCE; break;
	case PLATFORM_PROFILE_PERFORMANCE: request.base = TB21J8_PROFILE_PERFORMANCE; break;
	default: return -EINVAL;
	}
	/* Provider already holds DYTC; never recursively enter the bridge. */
	return execute_locked(vpc, &execution, effective);
}

void tb21j8_policy_control_init(struct tb21j8_policy_control *control)
{
	mutex_init(&control->lock);
	control->transaction.read = sample;
	control->transaction.command = command;
	control->transaction.sube = write_sube;
}

int tb21j8_policy_execute(acpi_handle vpc, struct tb21j8_policy_control *control,
			 const struct tb21j8_profile_request *request, bool reconcile)
{
	struct policy_execution execution = {
		.control = control, .request = request, .reconcile = reconcile,
	};

	if (!control || (!request && !reconcile))
		return -EINVAL;
	return ideapad_tb21j8_transaction(vpc, execute_locked, &execution, true);
}
