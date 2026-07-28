// SPDX-License-Identifier: GPL-2.0-only

#include <linux/acpi.h>
#include <linux/completion.h>
#include <linux/crypto.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/hrtimer.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/uaccess.h>
#include <linux/wmi.h>
#include <linux/workqueue.h>
#include <crypto/hash.h>
#include <crypto/sha2.h>

#define THINKBOOK_FAN_WMI_GUID	"777B54E3-DDDC-4B2C-8B88-68A26A8835D0"
#define THINKBOOK_MBV_WMI_GUID	"033D22A2-8254-46B8-BB7B-59C488C96A3F"

#define THINKBOOK_DYTC_PATH	"\\_SB.PC00.LPCB.EC0.VPC0.DYTC"
#define QUIET_ENABLE		0x001f6001
#define QUIET_DISABLE		0x000f6001

#define SUBE_PHYS		0x4190D2A7ULL
#define DSDT_LEN		638783
#define DSDT_SHA							\
	"\x60\xbc\x0e\xdf\xdd\xa0\xec\xc2\x57\x22\x58\xac\xa0\x1a\xba\xc2" \
	"\x4c\xc4\x3c\xc0\xda\xdc\x78\xde\x50\x1a\x74\xdf\x71\x2f\xa9\x08"

#define LEASE_SEC	60
#define MON_MS		100
#define CPU_OT_C	95
#define GPU_OT_C	85
#define L_CPU_C		85
#define L_GPU_C		75
#define PCOND_CPU_C	85
#define PCOND_GPU_C	75
#define TACH_MIN_PR	2000
#define TACH_MAX_PR	4000
#define TACH_MIN	2000
#define FAN_MAX		6000
#define SETTLE_RPM	4200
#define SETTLE_SEC	10
#define WARMUP_SEC	20
#define WARMUP_RPM	4200
#define LOW_SEC		3
#define RETRY_MAX	5
#define RETRY_MS	200
#define SUBE_TO		5000
#define ACK_DEC		172

#define MBV_MID		6
#define ACK_MAGIC	0xac
#define RESET_PLD	0x0064
#define F1_4600		0x2e61
#define F2_4600		0x2e62
#define F1_3000		0x1e61
#define F2_3000		0x1e62

enum field { F_FCMO, F_SUBE, F_CICF, F_CICM, F_VMMC, F_SMMC, F_FCAP, F_COUNT };

enum mode { M_IDLE, M_MUTATING, M_MANUAL, M_RECOVERING, M_UNRECOVERED };

enum reason {
	RR_NONE, RR_ACTION_RESET, RR_LEASE_EXPIRE, RR_TELEMETRY_FAULT,
	RR_THERMAL_LIMIT, RR_MONITOR_ERROR, RR_PM_SUSPEND,
	RR_USERSPACE_EXIT, RR_DRIVER_REMOVE, RR_LOW_DEADLINE,
	RR_INJECTED_TELEMETRY,
};

enum fan_ch { FAN1, FAN2 };

static const char * const mode_names[] = {
	"idle", "mutating", "manual", "recovering", "unrecovered",
};
static const char * const rec_names[] = {
	"none", "action_reset", "lease_expire", "telemetry_fault",
	"thermal_limit", "monitor_error", "pm_suspend",
	"userspace_exit", "driver_remove", "low_deadline",
	"injected_telemetry",
};
static const char * const temp_labels[] = {
	"CPU DTS", "GPU DTS", "CPU thermistor", "GPU thermistor",
	"Charge thermistor", "Ambient", "USB 5V",
};
static const char * const pol_paths[F_COUNT] = {
	"\\_SB.PC00.LPCB.EC0.FCMO", "\\SUBE", "\\CICF", "\\CICM",
	"\\VMMC", "\\SMMC", "\\FCAP",
};
static const char * const pol_names[F_COUNT] = {
	"fcmo", "sube", "cicf", "cicm", "vmmc", "smmc", "fcap",
};
static const char caps_str[] =
	"quiet_enable\nquiet_disable\n"
	"sube_disable\nsube_restore\n"
	"fan1_4600\nfan2_4600\nboth_4600_12\nboth_4600_21\nauto_reset\n"
	"lease_expire_test\nuserspace_exit_test\n"
	"telemetry_fault_test\ndriver_remove_test\n"
	"fan1_3000_fan2_4600_3s\nfan2_3000_fan1_4600_3s\n";

static bool action_ok(const char *a)
{
	static const char * const list[] = {
		"quiet_enable", "quiet_disable",
		"sube_disable", "sube_restore",
		"fan1_4600", "fan2_4600",
		"both_4600_12", "both_4600_21",
		"auto_reset",
		"lease_expire_test", "userspace_exit_test",
		"telemetry_fault_test", "driver_remove_test",
		"fan1_3000_fan2_4600_3s", "fan2_3000_fan1_4600_3s",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(list); i++) {
		if (!strcmp(a, list[i]))
			return true;
	}
	return false;
}

/* --- data structures --- */

struct telemetry {
	bool valid;
	long fans[2];
	long temps[7];
	u64 policy[F_COUNT];
};

struct action_result {
	u64 generation;
	u64 sequence;
	u64 action_epoch;
	char action[64];
	int errno_val;
	int ack;
	int recovery_errno;
	int recovery_ack;
	char recovery_state[32];
	bool simulated;
	char deadline_kind[32];
	u64 deadline_armed_ns;
	u64 reset_queued_ns;
	u64 reset_call_start_ns;
	u64 reset_complete_ns;
	char final_mode[16];
	bool final_manual_active;
	bool final_possibly_manual;
	bool lease_armed;
	bool low_lease_armed;
	bool telemetry_valid;
	struct telemetry pre;
	struct telemetry post;
};

struct validation {
	struct mutex action_lock;
	struct mutex fw_lock;
	spinlock_t state_lock;
	spinlock_t result_lock;

	struct wmi_device *fan_wdev;
	struct wmi_device *mbv_wdev;
	struct device *hwmon_dev;
	acpi_handle dytc_handle;
	acpi_handle pl_handles[F_COUNT];

	struct dentry *debugfs_dir;
	bool ready;

	enum mode mode;
	bool manual_active;
	bool possibly_manual;
	bool quiet_active;
	bool quiet_maybe_dirty;
	bool sube_dirty;
	bool sube_disabled;
	u64 sube_baseline;

	bool module_dirty;
	u64 generation;
	u64 action_sequence;
	u64 action_epoch;
	bool action_pending;
	char action_name[64];
	int action_ack;
	bool action_simulated;
	bool action_lease_pending;
	enum reason action_recovery_reason;
	bool recovery_pending;
	u64 recovery_epoch;
	enum reason recovery_reason;
	bool lease_armed;
	bool low_lease_armed;
	ktime_t lease_deadline;
	bool monitor_armed;
	bool monitor_running;

	u16 man_f1_tgt;
	u16 man_f2_tgt;
	unsigned long settle_j;
	unsigned long cpu_ot_j;
	bool cpu_ot_active;

	u64 deadline_armed_ns;
	u64 reset_queued_ns;
	u64 reset_call_start_ns;
	u64 reset_complete_ns;

	char status_json[2048];
	struct action_result last_result;
	bool has_result;

	struct mutex timer_lock;
	struct hrtimer lease_timer;
	struct delayed_work monitor_work;
	struct workqueue_struct *recovery_wq;
	struct work_struct recovery_work;
	struct completion recovery_done;

	struct notifier_block pm_nb;
	struct notifier_block reboot_nb;
	bool exiting;
	bool dsdt_verified;
};

static struct validation g = {
	.action_lock = __MUTEX_INITIALIZER(g.action_lock),
	.fw_lock = __MUTEX_INITIALIZER(g.fw_lock),
	.state_lock = __SPIN_LOCK_UNLOCKED(g.state_lock),
	.result_lock = __SPIN_LOCK_UNLOCKED(g.result_lock),
	.timer_lock = __MUTEX_INITIALIZER(g.timer_lock),
	.mode = M_IDLE,
};

/* --- module pin helpers --- */

static void module_pin_ensure(struct validation *d)
{
	unsigned long f;

	spin_lock_irqsave(&d->state_lock, f);
	if (!d->module_dirty) {
		d->module_dirty = true;
		spin_unlock_irqrestore(&d->state_lock, f);
		__module_get(THIS_MODULE);
		return;
	}
	spin_unlock_irqrestore(&d->state_lock, f);
}

static void module_pin_release(struct validation *d)
{
	unsigned long f;
	bool any_dirty;

	spin_lock_irqsave(&d->state_lock, f);
	any_dirty = d->possibly_manual || d->quiet_active ||
		    d->quiet_maybe_dirty || d->sube_dirty ||
		    d->manual_active;
	if (!any_dirty && d->module_dirty) {
		d->module_dirty = false;
		spin_unlock_irqrestore(&d->state_lock, f);
		module_put(THIS_MODULE);
		return;
	}
	spin_unlock_irqrestore(&d->state_lock, f);
}

/* --- DSDT --- */

static int verify_dsdt(void)
{
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	struct acpi_table_header *tbl;
	u8 hash[SHA256_DIGEST_SIZE];
	static const u8 exp[SHA256_DIGEST_SIZE] = DSDT_SHA;
	acpi_status st;
	int r;

	st = acpi_get_table(ACPI_SIG_DSDT, 0, &tbl);
	if (ACPI_FAILURE(st))
		return -ENODEV;

	if (tbl->length != DSDT_LEN) {
		acpi_put_table(tbl);
		return -ENODEV;
	}

	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm)) {
		acpi_put_table(tbl);
		return PTR_ERR(tfm);
	}

	desc = kmalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc) {
		crypto_free_shash(tfm);
		acpi_put_table(tbl);
		return -ENOMEM;
	}

	desc->tfm = tfm;
	r = crypto_shash_digest(desc, (const u8 *)tbl, tbl->length, hash);
	acpi_put_table(tbl);
	kfree(desc);
	crypto_free_shash(tfm);
	if (r)
		return r;
	if (memcmp(hash, exp, SHA256_DIGEST_SIZE))
		return -ENODEV;
	return 0;
}

static int init_handles(struct validation *d)
{
	acpi_object_type ty;
	acpi_status st;
	int i;

	st = acpi_get_handle(NULL, THINKBOOK_DYTC_PATH, &d->dytc_handle);
	if (ACPI_FAILURE(st))
		return -ENODEV;
	st = acpi_get_type(d->dytc_handle, &ty);
	if (ACPI_FAILURE(st) || ty != ACPI_TYPE_METHOD)
		return -ENODEV;

	for (i = 0; i < F_COUNT; i++) {
		st = acpi_get_handle(NULL, (acpi_string)pol_paths[i],
				     &d->pl_handles[i]);
		if (ACPI_FAILURE(st))
			return -ENODEV;
		st = acpi_get_type(d->pl_handles[i], &ty);
		if (ACPI_FAILURE(st) || ty != ACPI_TYPE_LOCAL_REGION_FIELD)
			return -ENODEV;
	}
	return 0;
}

/* --- WMI / ACPI helpers (call under fw_lock) --- */

static int wmi_call(struct wmi_device *w, u32 mid, const __le32 *in, u32 *out)
{
	const struct wmi_buffer ib = {
		.length = in ? sizeof(*in) : 0,
		.data = (void *)in,
	};
	struct wmi_buffer ob = { };
	u32 v;
	int r;

	r = wmidev_invoke_method(w, 0, mid, &ib, &ob, sizeof(v));
	if (r)
		return r;
	v = le32_to_cpup(ob.data);
	kfree(ob.data);
	if (out)
		*out = v;
	return 0;
}

static int read_policy(struct validation *d, u64 *out)
{
	acpi_status st;
	int i;

	for (i = 0; i < F_COUNT; i++) {
		st = acpi_evaluate_integer(d->pl_handles[i],
					   NULL, NULL, &out[i]);
		if (ACPI_FAILURE(st))
			return -EIO;
	}
	return 0;
}

static int read_fan(struct validation *d, int ch, long *val)
{
	u32 v;
	long x;
	int r;

	if (!d->fan_wdev)
		return -ENODEV;

	r = wmi_call(d->fan_wdev, ch == 0 ? 3 : 5, NULL, &v);
	if (r)
		return r;

	x = v;
	if (x < 0 || x > FAN_MAX)
		return -EIO;
	if (x && (x % 100))
		return -EIO;
	*val = x;
	return 0;
}

static int read_temp(struct validation *d, int ch, long *val)
{
	__le32 in = cpu_to_le32(((ch + 1) << 8) | 0x60);
	u32 v;
	int r;

	if (!d->mbv_wdev)
		return -ENODEV;

	r = wmi_call(d->mbv_wdev, 5, &in, &v);
	if (r)
		return r;

	if (v > 0xff || v == 1 || v == 0xfa)
		return -EIO;
	if (!v)
		return -ENODATA;
	*val = v * 1000;
	return 0;
}

static int read_telem(struct validation *d, struct telemetry *t)
{
	int r;
	int i;

	memset(t, 0, sizeof(*t));
	for (i = 0; i < 2; i++) {
		r = read_fan(d, i, &t->fans[i]);
		if (r)
			return r;
	}
	for (i = 0; i < 7; i++) {
		r = read_temp(d, i, &t->temps[i]);
		if (r)
			return r;
	}
	r = read_policy(d, t->policy);
	if (r)
		return r;
	t->valid = true;
	return 0;
}

static int mbv_write(struct validation *d, u16 payload, u32 *ack)
{
	__le32 in = cpu_to_le32((u32)payload);
	u32 v;
	int r;

	if (!d->mbv_wdev)
		return -ENODEV;

	r = wmi_call(d->mbv_wdev, MBV_MID, &in, &v);
	if (r)
		return r;

	if (ack)
		*ack = v;

	if (v != ACK_MAGIC)
		return -EREMOTEIO;

	return 0;
}

static int call_dytc(struct validation *d, u32 cmd, u64 *res)
{
	union acpi_object arg = {
		.type = ACPI_TYPE_INTEGER,
		.integer.value = cmd,
	};
	struct acpi_object_list args = { .count = 1, .pointer = &arg };
	acpi_status st;

	st = acpi_evaluate_integer(d->dytc_handle, NULL, &args, res);
	if (ACPI_FAILURE(st))
		return -EIO;
	if (!(*res & 1))
		return -EREMOTEIO;
	return 0;
}

static bool pol_quiet(const u64 *p)
{
	return p[F_FCMO] == 4 && p[F_CICF] == 6 && p[F_FCAP] == 0x29f1;
}

static bool pol_bal(const u64 *p)
{
	return p[F_FCMO] == 0 && p[F_CICF] == 0 && p[F_FCAP] == 0x29f1;
}

static __maybe_unused bool pol_enhanced(const u64 *p)
{
	return p[F_FCMO] == 0x0b && p[F_SUBE] == 1 && p[F_FCAP] == 0x29f1;
}

/* --- SUBE (with checked AML-capable rollback) --- */

/*
 * sube_rollback_write restores the original byte independently:
 * acquire global lock, write, read-verify, release, AML-verify.
 * Never evaluates AML while the global lock is held.
 */
static int sube_rollback_write(struct validation *d, u64 expected_aml,
			       bool was_enable)
{
	struct acpi_generic_address gas = {
		.space_id = ACPI_ADR_SPACE_SYSTEM_MEMORY,
		.bit_width = 8,
		.bit_offset = 0,
		.access_width = 1,
		.address = SUBE_PHYS,
	};
	acpi_status ast;
	u32 glk;
	u64 raw;
	u64 field;
	u64 rbval = was_enable ? 0 : 1;

	ast = acpi_acquire_global_lock(SUBE_TO, &glk);
	if (ACPI_FAILURE(ast)) {
		d->sube_dirty = true;
		return -EIO;
	}

	ast = acpi_write(rbval, &gas);
	if (ACPI_FAILURE(ast)) {
		acpi_release_global_lock(glk);
		d->sube_dirty = true;
		return -EIO;
	}
	ast = acpi_read(&raw, &gas);
	acpi_release_global_lock(glk);

	if (ACPI_FAILURE(ast) || raw != rbval) {
		d->sube_dirty = true;
		return -EIO;
	}

	ast = acpi_evaluate_integer(d->pl_handles[F_SUBE],
				    NULL, NULL, &field);
	if (ACPI_FAILURE(ast) || field != expected_aml) {
		d->sube_dirty = true;
		return -EIO;
	}
	return 0;
}

/*
 * sube_write: evaluate AML BEFORE acquiring the global lock;
 * raw read/write/read under the (finite) global lock; release;
 * then AML verify.  Rollback independently re-acquires the lock.
 * Preserves sube_dirty on any unverified rollback.
 */
static int sube_write(struct validation *d, bool enable)
{
	struct acpi_generic_address gas = {
		.space_id = ACPI_ADR_SPACE_SYSTEM_MEMORY,
		.bit_width = 8,
		.bit_offset = 0,
		.access_width = 1,
		.address = SUBE_PHYS,
	};
	acpi_status ast;
	u32 glk;
	u64 raw;
	u64 field;
	u64 wval;
	u64 saved_aml;
	int ret = 0;

	ast = acpi_evaluate_integer(d->pl_handles[F_SUBE],
				    NULL, NULL, &saved_aml);
	if (ACPI_FAILURE(ast))
		return -EIO;

	ast = acpi_acquire_global_lock(SUBE_TO, &glk);
	if (ACPI_FAILURE(ast))
		return -EIO;

	ast = acpi_read(&raw, &gas);
	if (ACPI_FAILURE(ast)) {
		acpi_release_global_lock(glk);
		return -EIO;
	}

	if (raw != 0 && raw != 1) {
		acpi_release_global_lock(glk);
		return -EINVAL;
	}
	if (enable && raw != 0) {
		ret = -EINVAL;
		goto out_rel;
	}
	if (!enable && raw != 1) {
		ret = -EINVAL;
		goto out_rel;
	}

	wval = enable ? 1 : 0;
	ast = acpi_write(wval, &gas);
	if (ACPI_FAILURE(ast)) {
		ret = -EIO;
		goto out_rel;
	}

	ast = acpi_read(&raw, &gas);
	acpi_release_global_lock(glk);

	if (ACPI_FAILURE(ast)) {
		ret = -EIO;
		goto do_rollback;
	}
	if ((enable && raw != 1) || (!enable && raw != 0)) {
		ret = -EIO;
		goto do_rollback;
	}

	ast = acpi_evaluate_integer(d->pl_handles[F_SUBE],
				    NULL, NULL, &field);
	if (ACPI_FAILURE(ast)) {
		ret = -EIO;
		goto do_rollback;
	}
	if ((enable && field != 1) || (!enable && field != 0)) {
		ret = -EUCLEAN;
		goto do_rollback;
	}

	return 0;

out_rel:
	acpi_release_global_lock(glk);
	return ret;

do_rollback:
	{
		int rbret = sube_rollback_write(d, saved_aml, enable);

		if (rbret)
			return rbret;
	}
	return ret;
}

static int sube_restore(struct validation *d)
{
	struct acpi_generic_address gas = {
		.space_id = ACPI_ADR_SPACE_SYSTEM_MEMORY,
		.bit_width = 8,
		.bit_offset = 0,
		.access_width = 1,
		.address = SUBE_PHYS,
	};
	acpi_status ast;
	u32 glk;
	u64 raw;
	u64 field;
	int ret = -EIO;

	if (!d->sube_dirty)
		return 0;

	ast = acpi_acquire_global_lock(SUBE_TO, &glk);
	if (ACPI_FAILURE(ast))
		return -EIO;

	ast = acpi_write(d->sube_baseline, &gas);
	if (ACPI_FAILURE(ast)) {
		acpi_release_global_lock(glk);
		goto retain_dirty;
	}
	ast = acpi_read(&raw, &gas);
	acpi_release_global_lock(glk);

	if (ACPI_FAILURE(ast) || raw != d->sube_baseline)
		goto retain_dirty;

	ast = acpi_evaluate_integer(d->pl_handles[F_SUBE],
				    NULL, NULL, &field);
	if (ACPI_FAILURE(ast) || field != d->sube_baseline)
		goto retain_dirty;

	spin_lock_irq(&d->state_lock);
	d->sube_dirty = false;
	d->sube_disabled = (d->sube_baseline == 0);
	spin_unlock_irq(&d->state_lock);
	return 0;

retain_dirty:
	spin_lock_irq(&d->state_lock);
	d->sube_dirty = true;
	spin_unlock_irq(&d->state_lock);
	return ret;
}

static int restore_quiet(struct validation *d)
{
	u64 pol[F_COUNT];
	u64 fw = 0;
	unsigned long f;
	int r;

	r = read_policy(d, pol);
	if (r)
		return r;
	if (!pol_quiet(pol)) {
		if (!pol_bal(pol))
			return -EUCLEAN;
		goto restored;
	}

	r = call_dytc(d, QUIET_DISABLE, &fw);
	if (r)
		return r;
	r = read_policy(d, pol);
	if (r || !pol_bal(pol))
		return r ? r : -EUCLEAN;

restored:
	spin_lock_irqsave(&d->state_lock, f);
	d->quiet_active = false;
	d->quiet_maybe_dirty = false;
	spin_unlock_irqrestore(&d->state_lock, f);
	return 0;
}

/*
 * Expected enhanced-policy values for full seven-field precondition
 * check.  Must be declared before check_precond().
 */
static const u64 pol_expected[F_COUNT] = {
	[F_FCMO] = 0x0b,
	[F_SUBE] = 1,
	[F_CICF] = 0x0b,
	[F_CICM] = 2,
	[F_VMMC] = 1,
	[F_SMMC] = 2,
	[F_FCAP] = 0x29f1,
};

/* --- preconditions --- */

static int check_precond(struct validation *d)
{
	struct telemetry tm = { };
	u64 pol[F_COUNT];
	int r;
	int i;

	r = read_telem(d, &tm);
	if (r || !tm.valid)
		return -EIO;

	r = read_policy(d, pol);
	if (r)
		return r;

	for (i = 0; i < F_COUNT; i++) {
		if (pol[i] != pol_expected[i])
			return -EINVAL;
	}

	for (i = 0; i < 2; i++) {
		if (tm.fans[i] < TACH_MIN_PR || tm.fans[i] > TACH_MAX_PR)
			return -EINVAL;
	}
	if (tm.temps[0] >= PCOND_CPU_C * 1000)
		return -EINVAL;
	if (tm.temps[1] >= PCOND_GPU_C * 1000)
		return -EINVAL;
	return 0;
}

/* --- JSON output --- */

struct jout {
	char *p;
	size_t n;
};

static void jinit(struct jout *j, char *b, size_t s)
{
	j->p = b;
	j->n = s;
}

static void jpf(struct jout *j, const char *f, ...)
{
	va_list a;
	int w;

	if (!j->n)
		return;

	va_start(a, f);
	w = vsnprintf(j->p, j->n, f, a);
	va_end(a);

	if (w >= j->n) {
		j->p += j->n - 1;
		j->n = 0;
	} else {
		j->p += w;
		j->n -= w;
	}
}

static void jpol(struct jout *j, const u64 *p)
{
	int i;

	for (i = 0; i < F_COUNT; i++) {
		jpf(j, "\"%s\":%llu%s",
		    pol_names[i], p[i],
		    i < F_COUNT - 1 ? "," : "");
	}
}

static void jtm(struct jout *j, const struct telemetry *t)
{
	jpf(j, "\"valid\":%s,\"fans\":[%ld,%ld],\"temps\":[%ld,%ld,%ld,%ld,%ld,%ld,%ld],\"policy\":{",
	    t->valid ? "true" : "false",
	    t->fans[0], t->fans[1],
	    t->temps[0], t->temps[1], t->temps[2], t->temps[3],
	    t->temps[4], t->temps[5], t->temps[6]);
	jpol(j, t->policy);
	jpf(j, "}");
}

/* --- Recovery --- */

static void recovery_work_fn(struct work_struct *w);
static void monitor_work_fn(struct work_struct *work);

static void sched_rec(struct validation *d, enum reason rr)
{
	unsigned long f;

	spin_lock_irqsave(&d->state_lock, f);
	if (d->exiting) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}

	d->recovery_reason = rr;
	d->recovery_pending = true;
	d->recovery_epoch = d->action_epoch;
	d->mode = M_RECOVERING;
	d->reset_queued_ns = ktime_get_ns();
	spin_unlock_irqrestore(&d->state_lock, f);

	queue_work(d->recovery_wq, &d->recovery_work);
}

static void stop_mon_locked(struct validation *d)
{
	d->monitor_armed = false;
	d->monitor_running = false;
	d->cpu_ot_active = false;
}

static void disarm_lease_locked(struct validation *d)
{
	d->lease_armed = false;
	d->low_lease_armed = false;
}

static int reset_fw_locked(struct validation *d)
{
	int i;

	if (!d->mbv_wdev)
		return -ENODEV;

	for (i = 0; i < RETRY_MAX; i++) {
		if (!mbv_write(d, RESET_PLD, NULL))
			return 0;
		if (i + 1 < RETRY_MAX)
			msleep(RETRY_MS);
	}
	return -EIO;
}

static void recovery_work_fn(struct work_struct *w)
{
	struct validation *d =
		container_of(w, struct validation, recovery_work);
	struct action_result res = { };
	unsigned long f;
	u64 rec_epoch;
	int reset_ret;

	spin_lock_irqsave(&d->state_lock, f);
	if (!d->recovery_pending || d->exiting) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}
	rec_epoch = d->recovery_epoch;
	if (rec_epoch != d->action_epoch) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}

	res.action_epoch = rec_epoch;
	res.generation = d->generation;
	res.sequence = d->action_sequence;
	strscpy(res.action, d->action_name, sizeof(res.action));
	strscpy(res.recovery_state, rec_names[d->recovery_reason],
		sizeof(res.recovery_state));
	res.simulated = d->action_simulated;
	res.deadline_armed_ns = d->deadline_armed_ns;
	res.lease_armed = d->lease_armed;
	res.low_lease_armed = d->low_lease_armed;

	if (d->lease_armed && d->low_lease_armed)
		strscpy(res.deadline_kind, "low_target",
			sizeof(res.deadline_kind));
	else if (d->lease_armed)
		strscpy(res.deadline_kind, "manual_lease",
			sizeof(res.deadline_kind));
	else
		strscpy(res.deadline_kind, "none",
			sizeof(res.deadline_kind));
	spin_unlock_irqrestore(&d->state_lock, f);

	cancel_delayed_work_sync(&d->monitor_work);
	mutex_lock(&d->timer_lock);
	hrtimer_cancel(&d->lease_timer);
	mutex_unlock(&d->timer_lock);

	spin_lock_irqsave(&d->state_lock, f);
	if (!d->recovery_pending || d->exiting ||
	    d->recovery_epoch != rec_epoch) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}
	spin_unlock_irqrestore(&d->state_lock, f);

	mutex_lock(&d->fw_lock);
	spin_lock_irqsave(&d->state_lock, f);
	if (!d->recovery_pending || d->exiting ||
	    d->recovery_epoch != rec_epoch) {
		spin_unlock_irqrestore(&d->state_lock, f);
		mutex_unlock(&d->fw_lock);
		return;
	}
	res.ack = d->action_ack;
	d->reset_call_start_ns = ktime_get_ns();
	spin_unlock_irqrestore(&d->state_lock, f);
	reset_ret = reset_fw_locked(d);
	if (reset_ret) {
		mutex_unlock(&d->fw_lock);
		goto latch;
	}

	d->reset_complete_ns = ktime_get_ns();

	read_telem(d, &res.post);
	res.telemetry_valid = res.post.valid;

	mutex_unlock(&d->fw_lock);

	res.recovery_errno = 0;
	res.recovery_ack = ACK_DEC;
	res.errno_val = 0;
	res.reset_queued_ns = d->reset_queued_ns;
	res.reset_call_start_ns = d->reset_call_start_ns;
	res.reset_complete_ns = d->reset_complete_ns;
	strscpy(res.final_mode, mode_names[M_IDLE], sizeof(res.final_mode));

	spin_lock_irqsave(&d->state_lock, f);
	if (d->recovery_epoch != rec_epoch) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}

	stop_mon_locked(d);
	disarm_lease_locked(d);
	d->man_f1_tgt = 0;
	d->man_f2_tgt = 0;
	d->recovery_reason = RR_NONE;
	d->manual_active = false;
	d->possibly_manual = false;
	res.final_manual_active = false;
	res.final_possibly_manual = false;
	res.lease_armed = false;
	res.low_lease_armed = false;
	d->settle_j = 0;
	spin_unlock_irqrestore(&d->state_lock, f);

	spin_lock_irqsave(&d->result_lock, f);
	d->last_result = res;
	d->has_result = true;
	spin_unlock_irqrestore(&d->result_lock, f);

	complete(&d->recovery_done);

	spin_lock_irqsave(&d->state_lock, f);
	if (d->recovery_epoch != rec_epoch) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}
	d->mode = M_IDLE;
	d->recovery_pending = false;
	d->action_pending = false;
	spin_unlock_irqrestore(&d->state_lock, f);

	/* Final callback operation: no module code follows a possible put. */
	module_pin_release(d);
	return;

latch:
	res.recovery_errno = reset_ret;
	res.recovery_ack = 0;
	res.errno_val = reset_ret;
	res.reset_queued_ns = d->reset_queued_ns;
	res.reset_call_start_ns = d->reset_call_start_ns;
	res.reset_complete_ns = 0;

	spin_lock_irqsave(&d->state_lock, f);
	if (d->recovery_epoch != rec_epoch) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}

	d->mode = M_UNRECOVERED;
	d->recovery_pending = false;
	d->action_pending = false;

	res.final_manual_active = d->manual_active;
	res.final_possibly_manual = d->possibly_manual;
	strscpy(res.final_mode, mode_names[d->mode],
		sizeof(res.final_mode));

	/* bounded retry: re-arm monitor to trigger periodic
	 * recovery attempts while unrecovered, but avoid tight loop.
	 */
	if (d->man_f1_tgt || d->man_f2_tgt) {
		d->monitor_armed = true;
		queue_delayed_work(d->recovery_wq, &d->monitor_work,
				   msecs_to_jiffies(MON_MS));
	}
	spin_unlock_irqrestore(&d->state_lock, f);

	spin_lock_irqsave(&d->result_lock, f);
	d->last_result = res;
	d->has_result = true;
	spin_unlock_irqrestore(&d->result_lock, f);
	complete(&d->recovery_done);
}

/* --- hrtimer --- */

static enum hrtimer_restart lease_exp_fn(struct hrtimer *t)
{
	struct validation *d =
		container_of(t, struct validation, lease_timer);
	unsigned long f;
	bool low;

	spin_lock_irqsave(&d->state_lock, f);
	low = d->low_lease_armed;
	spin_unlock_irqrestore(&d->state_lock, f);

	sched_rec(d, low ? RR_LOW_DEADLINE : RR_LEASE_EXPIRE);
	return HRTIMER_NORESTART;
}

/* --- Monitor --- */

static void monitor_work_fn(struct work_struct *work)
{
	struct delayed_work *dw = to_delayed_work(work);
	struct validation *d =
		container_of(dw, struct validation, monitor_work);
	struct telemetry tm = { };
	unsigned long f;
	bool fault = false;
	bool do_rearm = false;
	long cpu_lim;
	long gpu_lim;
	u64 epoch;

	spin_lock_irqsave(&d->state_lock, f);
	if (!d->monitor_armed || d->exiting) {
		d->monitor_running = false;
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}
	epoch = d->action_epoch;
	d->monitor_running = true;

	if (d->mode == M_UNRECOVERED) {
		if (d->man_f1_tgt || d->man_f2_tgt)
			fault = true;
		spin_unlock_irqrestore(&d->state_lock, f);
		if (fault)
			sched_rec(d, RR_MONITOR_ERROR);
		return;
	}
	spin_unlock_irqrestore(&d->state_lock, f);

	mutex_lock(&d->fw_lock);
	if (read_telem(d, &tm)) {
		mutex_unlock(&d->fw_lock);
		goto fault_out;
	}
	mutex_unlock(&d->fw_lock);

	if (tm.fans[0] < TACH_MIN || tm.fans[1] < TACH_MIN)
		goto fault_out;

	spin_lock_irqsave(&d->state_lock, f);
	if (d->action_epoch != epoch) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return;
	}

	if (d->mode == M_MANUAL) {
		if (d->man_f1_tgt >= 4600 &&
		    tm.fans[0] < SETTLE_RPM &&
		    time_after(jiffies, d->settle_j))
			fault = true;
		if (d->man_f2_tgt >= 4600 &&
		    tm.fans[1] < SETTLE_RPM &&
		    time_after(jiffies, d->settle_j))
			fault = true;
	}

	if (!fault) {
		if (d->low_lease_armed) {
			cpu_lim = L_CPU_C * 1000;
			gpu_lim = L_GPU_C * 1000;
		} else {
			cpu_lim = CPU_OT_C * 1000;
			gpu_lim = GPU_OT_C * 1000;
		}

		if (tm.temps[1] >= gpu_lim) {
			fault = true;
		} else if (tm.temps[0] > cpu_lim) {
			if (!d->cpu_ot_active) {
				d->cpu_ot_active = true;
				d->cpu_ot_j = jiffies;
			} else if (time_after(jiffies,
					      d->cpu_ot_j +
					      msecs_to_jiffies(10000))) {
				fault = true;
			}
		} else {
			d->cpu_ot_active = false;
		}
	}

	if (!fault && d->monitor_armed)
		do_rearm = true;

	spin_unlock_irqrestore(&d->state_lock, f);

	if (fault) {
		sched_rec(d, RR_MONITOR_ERROR);
		return;
	}

	if (do_rearm) {
		queue_delayed_work(d->recovery_wq, &d->monitor_work,
				   msecs_to_jiffies(MON_MS));
	} else {
		spin_lock_irqsave(&d->state_lock, f);
		d->monitor_running = false;
		spin_unlock_irqrestore(&d->state_lock, f);
	}
	return;

fault_out:
	sched_rec(d, RR_MONITOR_ERROR);
}

/* --- Lease arm helpers (use state_lock + timer_lock) --- */

static void arm_high_lease(struct validation *d)
{
	unsigned long f;

	spin_lock_irqsave(&d->state_lock, f);
	d->lease_armed = true;
	spin_unlock_irqrestore(&d->state_lock, f);

	mutex_lock(&d->timer_lock);
	hrtimer_start(&d->lease_timer,
		ktime_add_ms(ktime_get(), LEASE_SEC * 1000),
		HRTIMER_MODE_ABS);
	mutex_unlock(&d->timer_lock);
}

static void arm_monitor(struct validation *d)
{
	unsigned long f;

	spin_lock_irqsave(&d->state_lock, f);
	d->monitor_armed = true;
	spin_unlock_irqrestore(&d->state_lock, f);
	queue_delayed_work(d->recovery_wq, &d->monitor_work,
			   msecs_to_jiffies(MON_MS));
}

/* --- Action implementations --- */

static int act_quiet_on(struct validation *d)
{
	u64 pol[F_COUNT];
	u64 fw = 0;
	unsigned long f;
	int r;

	r = read_policy(d, pol);
	if (r)
		return r;
	if (!pol_bal(pol))
		return -EINVAL;

	spin_lock_irqsave(&d->state_lock, f);
	d->quiet_maybe_dirty = true;
	spin_unlock_irqrestore(&d->state_lock, f);
	module_pin_ensure(d);

	r = call_dytc(d, QUIET_ENABLE, &fw);
	if (r)
		return r;

	r = read_policy(d, pol);
	if (r || !pol_quiet(pol)) {
		call_dytc(d, QUIET_DISABLE, &fw);
		return -EUCLEAN;
	}

	spin_lock_irqsave(&d->state_lock, f);
	d->quiet_active = true;
	d->quiet_maybe_dirty = false;
	spin_unlock_irqrestore(&d->state_lock, f);
	return 0;
}

static int act_quiet_off(struct validation *d)
{
	u64 pol[F_COUNT];
	u64 fw = 0;
	unsigned long f;
	int r;

	r = read_policy(d, pol);
	if (r)
		return r;
	if (!pol_quiet(pol)) {
		if (!pol_bal(pol))
			return -EINVAL;
		spin_lock_irqsave(&d->state_lock, f);
		d->quiet_active = false;
		d->quiet_maybe_dirty = false;
		spin_unlock_irqrestore(&d->state_lock, f);
		return 0;
	}

	r = call_dytc(d, QUIET_DISABLE, &fw);
	if (r)
		return r;
	r = read_policy(d, pol);
	if (r || !pol_bal(pol))
		return r ? r : -EUCLEAN;
	spin_lock_irqsave(&d->state_lock, f);
	d->quiet_active = false;
	d->quiet_maybe_dirty = false;
	spin_unlock_irqrestore(&d->state_lock, f);
	return 0;
}

static int act_sube_off(struct validation *d)
{
	unsigned long f;
	bool dirty;
	int r;

	spin_lock_irqsave(&d->state_lock, f);
	dirty = d->sube_dirty;
	spin_unlock_irqrestore(&d->state_lock, f);

	if (!dirty) {
		acpi_status ast;

		ast = acpi_evaluate_integer(d->pl_handles[F_SUBE],
					    NULL, NULL, &d->sube_baseline);
		if (ACPI_FAILURE(ast))
			return -EIO;
		spin_lock_irqsave(&d->state_lock, f);
		d->sube_dirty = true;
		spin_unlock_irqrestore(&d->state_lock, f);
		module_pin_ensure(d);
	}

	r = sube_write(d, false);
	if (r)
		return r;

	spin_lock_irqsave(&d->state_lock, f);
	d->sube_disabled = true;
	spin_unlock_irqrestore(&d->state_lock, f);
	return 0;
}

static int act_sube_on(struct validation *d)
{
	unsigned long f;
	int r;

	r = sube_write(d, true);
	if (r)
		return r;

	spin_lock_irqsave(&d->state_lock, f);
	d->sube_disabled = false;
	if (d->sube_dirty && d->sube_baseline == 1)
		d->sube_dirty = false;
	spin_unlock_irqrestore(&d->state_lock, f);
	return 0;
}

static int act_fan_set(struct validation *d, u16 p1, u16 t1, int c1,
		       u16 p2, u16 t2, int c2)
{
	unsigned long f;
	u32 ack;
	int r;

	if (p1) {
		r = mbv_write(d, p1, &ack);
		if (r)
			return r;
		spin_lock_irqsave(&d->state_lock, f);
		if (c1 == 0)
			d->man_f1_tgt = t1;
		else
			d->man_f2_tgt = t1;
		spin_unlock_irqrestore(&d->state_lock, f);
	}
	if (p2) {
		r = mbv_write(d, p2, &ack);
		if (r)
			return r;
		spin_lock_irqsave(&d->state_lock, f);
		if (c2 == 0)
			d->man_f1_tgt = t2;
		else
			d->man_f2_tgt = t2;
		spin_unlock_irqrestore(&d->state_lock, f);
	}
	return 0;
}

static int act_auto_reset(struct validation *d)
{
	return reset_fw_locked(d);
}

static int act_sim(struct validation *d, enum reason rr)
{
	unsigned long f;
	int r;

	r = act_fan_set(d, F1_4600, 4600, FAN1, F2_4600, 4600, FAN2);
	if (r)
		return r;
	spin_lock_irqsave(&d->state_lock, f);
	d->manual_active = true;
	d->possibly_manual = true;
	d->mode = M_MANUAL;
	d->action_ack = ACK_DEC;
	spin_unlock_irqrestore(&d->state_lock, f);
	sched_rec(d, rr);
	return 0;
}

/*
 * Low-target composite.  High lease and monitor are armed BEFORE
 * the companion setter.  The companion is issued under fw_lock;
 * fw_lock is then released during warmup/polling so that timer
 * and recovery work can execute.  Before each telemetry read the
 * lock is reacquired and epoch/mode revalidated.  The low setter
 * is issued only after companion RPM is confirmed and the absolute
 * 3s low deadline replaces the high lease immediately before the
 * setter.  Always returns with fw_lock held (success and every
 * error); centralized recovery handles errors.
 */
static int act_low(struct validation *d, bool f2_comp)
{
	u16 cpay = f2_comp ? F2_4600 : F1_4600;
	u16 tpay = f2_comp ? F1_3000 : F2_3000;
	int cch = f2_comp ? 1 : 0;
	unsigned long wdl;
	long rpm;
	u32 ack;
	u64 epoch;
	u64 cur_epoch;
	unsigned long f;
	int r;
	int i;

	/* arm high lease BEFORE companion setter */
	spin_lock_irqsave(&d->state_lock, f);
	d->lease_armed = true;
	d->deadline_armed_ns = ktime_get_ns();
	spin_unlock_irqrestore(&d->state_lock, f);
	mutex_lock(&d->timer_lock);
	hrtimer_start(&d->lease_timer,
		ktime_add_ms(ktime_get(), LEASE_SEC * 1000),
		HRTIMER_MODE_ABS);
	mutex_unlock(&d->timer_lock);

	/* arm monitor BEFORE companion setter */
	spin_lock_irqsave(&d->state_lock, f);
	d->monitor_armed = true;
	epoch = d->action_epoch;
	spin_unlock_irqrestore(&d->state_lock, f);
	queue_delayed_work(d->recovery_wq, &d->monitor_work,
			   msecs_to_jiffies(MON_MS));

	/* companion setter under fw_lock */
	r = mbv_write(d, cpay, &ack);
	if (r)
		return r;

	spin_lock_irqsave(&d->state_lock, f);
	if (f2_comp)
		d->man_f2_tgt = 4600;
	else
		d->man_f1_tgt = 4600;
	d->manual_active = true;
	d->possibly_manual = true;
	d->mode = M_MANUAL;
	d->settle_j = jiffies +
		msecs_to_jiffies((SETTLE_SEC + WARMUP_SEC) * 1000);
	spin_unlock_irqrestore(&d->state_lock, f);
	module_pin_ensure(d);

	mutex_unlock(&d->fw_lock);

	wdl = jiffies + msecs_to_jiffies(WARMUP_SEC * 1000);
	for (i = 0; i < 200; i++) {
		if (time_after(jiffies, wdl))
			break;

		spin_lock_irqsave(&d->state_lock, f);
		cur_epoch = d->action_epoch;
		if (cur_epoch != epoch || d->mode != M_MANUAL ||
		    d->exiting) {
			spin_unlock_irqrestore(&d->state_lock, f);
			mutex_lock(&d->fw_lock);
			return -EINTR;
		}
		spin_unlock_irqrestore(&d->state_lock, f);

		mutex_lock(&d->fw_lock);
		r = read_fan(d, cch, &rpm);
		mutex_unlock(&d->fw_lock);

		if (r)
			goto abort_no_lock;

		if (rpm >= WARMUP_RPM)
			goto do_low;
		msleep(100);
	}

abort_no_lock:
	mutex_lock(&d->fw_lock);
	return -ETIMEDOUT;

do_low:
	mutex_lock(&d->fw_lock);

	spin_lock_irqsave(&d->state_lock, f);
	cur_epoch = d->action_epoch;
	if (cur_epoch != epoch || d->mode != M_MANUAL || d->exiting) {
		spin_unlock_irqrestore(&d->state_lock, f);
		return -EINTR;
	}

	d->low_lease_armed = true;
	d->deadline_armed_ns = ktime_get_ns();
	spin_unlock_irqrestore(&d->state_lock, f);

	mutex_lock(&d->timer_lock);
	hrtimer_cancel(&d->lease_timer);
	hrtimer_start(&d->lease_timer,
		ktime_add_ms(ktime_get(), LOW_SEC * 1000),
		HRTIMER_MODE_ABS);
	mutex_unlock(&d->timer_lock);

	r = mbv_write(d, tpay, &ack);
	if (r)
		return r;

	spin_lock_irqsave(&d->state_lock, f);
	if (f2_comp)
		d->man_f1_tgt = 3000;
	else
		d->man_f2_tgt = 3000;
	d->action_ack = ACK_DEC;
	spin_unlock_irqrestore(&d->state_lock, f);

	return 0;
}

/* --- Build result --- */

static void build_res(struct validation *d, struct action_result *res)
{
	struct telemetry post = { };
	unsigned long f;

	read_telem(d, &post);
	res->post = post;
	res->telemetry_valid = post.valid;

	spin_lock_irqsave(&d->state_lock, f);
	res->final_manual_active = d->manual_active;
	res->final_possibly_manual = d->possibly_manual;
	res->lease_armed = d->lease_armed;
	res->low_lease_armed = d->low_lease_armed;
	strscpy(res->final_mode, mode_names[d->mode],
		sizeof(res->final_mode));
	spin_unlock_irqrestore(&d->state_lock, f);
}

static void unwind_action(struct validation *d)
{
	unsigned long f;

	spin_lock_irqsave(&d->state_lock, f);
	d->mode = M_IDLE;
	d->action_pending = false;
	d->possibly_manual = false;
	d->action_name[0] = '\0';
	d->action_ack = 0;
	d->action_simulated = false;
	d->action_lease_pending = false;
	d->action_recovery_reason = RR_NONE;
	spin_unlock_irqrestore(&d->state_lock, f);

	module_pin_release(d);
}

/*
 * Drain all pending async work associated with the current or prior
 * epoch: monitor, lease timer, and recovery work.  Safe to call when
 * the caller holds action_lock and has verified the new epoch is
 * stable (no concurrent dispatcher).
 */
static void drain_epoch(struct validation *d)
{
	cancel_delayed_work_sync(&d->monitor_work);
	mutex_lock(&d->timer_lock);
	hrtimer_cancel(&d->lease_timer);
	mutex_unlock(&d->timer_lock);
	cancel_work_sync(&d->recovery_work);
	reinit_completion(&d->recovery_done);
}

/* --- Action dispatch --- */

static int execute_action(struct validation *d, const char *action)
{
	struct action_result res = { };
	unsigned long f;
	bool is_reset = !strcmp(action, "auto_reset");
	bool is_manual_fan;
	bool is_low;
	bool is_sim;
	bool is_quiet;
	bool is_sube;
	int act_err = 0;
	enum reason sim_rr = RR_NONE;
	u64 gen;
	u64 seq;
	u64 epoch;
	int r;

	is_manual_fan = !strcmp(action, "fan1_4600") ||
			!strcmp(action, "fan2_4600") ||
			!strcmp(action, "both_4600_12") ||
			!strcmp(action, "both_4600_21");
	is_low = !strcmp(action, "fan1_3000_fan2_4600_3s") ||
		 !strcmp(action, "fan2_3000_fan1_4600_3s");
	is_sim = !strcmp(action, "lease_expire_test") ||
		 !strcmp(action, "userspace_exit_test") ||
		 !strcmp(action, "telemetry_fault_test") ||
		 !strcmp(action, "driver_remove_test");
	is_quiet = !strcmp(action, "quiet_enable") ||
		   !strcmp(action, "quiet_disable");
	is_sube = !strcmp(action, "sube_disable") ||
		  !strcmp(action, "sube_restore");

	if (is_sim) {
		if (!strcmp(action, "lease_expire_test"))
			sim_rr = RR_LEASE_EXPIRE;
		else if (!strcmp(action, "userspace_exit_test"))
			sim_rr = RR_USERSPACE_EXIT;
		else if (!strcmp(action, "telemetry_fault_test"))
			sim_rr = RR_INJECTED_TELEMETRY;
		else
			sim_rr = RR_DRIVER_REMOVE;
	}

	mutex_lock(&d->action_lock);

	spin_lock_irqsave(&d->state_lock, f);
	if (d->exiting) {
		spin_unlock_irqrestore(&d->state_lock, f);
		mutex_unlock(&d->action_lock);
		return -ESHUTDOWN;
	}
	if (!d->ready) {
		spin_unlock_irqrestore(&d->state_lock, f);
		mutex_unlock(&d->action_lock);
		return -ENODEV;
	}
	if (!is_reset && d->mode != M_IDLE) {
		spin_unlock_irqrestore(&d->state_lock, f);
		mutex_unlock(&d->action_lock);
		return -EBUSY;
	}
	if (!is_reset && d->action_pending) {
		spin_unlock_irqrestore(&d->state_lock, f);
		mutex_unlock(&d->action_lock);
		return -EBUSY;
	}

	d->action_pending = true;
	d->action_sequence++;
	d->action_epoch++;
	epoch = d->action_epoch;
	gen = d->generation;
	seq = d->action_sequence;
	strscpy(d->action_name, action, sizeof(d->action_name));
	d->action_ack = 0;
	d->action_simulated = is_sim;
	d->action_lease_pending = false;
	d->action_recovery_reason = RR_NONE;

	if (!is_reset) {
		d->mode = M_MUTATING;
		if (is_manual_fan || is_sim || is_low)
			d->possibly_manual = true;
	}

	if (is_manual_fan)
		d->deadline_armed_ns = ktime_get_ns();
	spin_unlock_irqrestore(&d->state_lock, f);

	if (!is_reset)
		module_pin_ensure(d);

	if (is_reset) {
		/*
		 * Drain all stale async work BEFORE changing state.
		 * This ensures the prior epoch's monitor/timer/recovery
		 * cannot race with the reset.
		 */
		drain_epoch(d);
	}

	if (is_low || is_sim)
		reinit_completion(&d->recovery_done);

	mutex_lock(&d->fw_lock);

	/* Full seven-field precondition for manual/sim/low actions. */
	if (is_manual_fan || is_sim || is_low) {
		r = check_precond(d);
		if (r) {
			mutex_unlock(&d->fw_lock);
			unwind_action(d);
			mutex_unlock(&d->action_lock);
			return r;
		}
	}

	/* Pre-snapshot for every action except auto_reset. */
	if (!is_reset) {
		r = read_telem(d, &res.pre);
		if (r) {
			mutex_unlock(&d->fw_lock);
			unwind_action(d);
			mutex_unlock(&d->action_lock);
			return r;
		}
	}

	/* ---- Dispatch ---- */
	if (is_quiet) {
		if (!strcmp(action, "quiet_enable"))
			r = act_quiet_on(d);
		else
			r = act_quiet_off(d);
	} else if (is_sube) {
		if (!strcmp(action, "sube_disable"))
			r = act_sube_off(d);
		else
			r = act_sube_on(d);
	} else if (is_reset) {
		d->action_recovery_reason = RR_ACTION_RESET;
		d->reset_call_start_ns = ktime_get_ns();
		r = act_auto_reset(d);
		if (!r)
			d->reset_complete_ns = ktime_get_ns();
	} else if (!strcmp(action, "fan1_4600")) {
		d->action_recovery_reason = RR_ACTION_RESET;
		arm_high_lease(d);
		arm_monitor(d);
		r = act_fan_set(d, F1_4600, 4600, FAN1, 0, 0, 0);
		if (!r) {
			spin_lock_irqsave(&d->state_lock, f);
			d->action_ack = ACK_DEC;
			spin_unlock_irqrestore(&d->state_lock, f);
		}
	} else if (!strcmp(action, "fan2_4600")) {
		d->action_recovery_reason = RR_ACTION_RESET;
		arm_high_lease(d);
		arm_monitor(d);
		r = act_fan_set(d, 0, 0, 0, F2_4600, 4600, FAN2);
		if (!r) {
			spin_lock_irqsave(&d->state_lock, f);
			d->action_ack = ACK_DEC;
			spin_unlock_irqrestore(&d->state_lock, f);
		}
	} else if (!strcmp(action, "both_4600_12")) {
		d->action_recovery_reason = RR_ACTION_RESET;
		arm_high_lease(d);
		arm_monitor(d);
		r = act_fan_set(d, F1_4600, 4600, FAN1,
				F2_4600, 4600, FAN2);
		if (!r) {
			spin_lock_irqsave(&d->state_lock, f);
			d->action_ack = ACK_DEC;
			spin_unlock_irqrestore(&d->state_lock, f);
		}
	} else if (!strcmp(action, "both_4600_21")) {
		d->action_recovery_reason = RR_ACTION_RESET;
		arm_high_lease(d);
		arm_monitor(d);
		r = act_fan_set(d, F2_4600, 4600, FAN2,
				F1_4600, 4600, FAN1);
		if (!r) {
			spin_lock_irqsave(&d->state_lock, f);
			d->action_ack = ACK_DEC;
			spin_unlock_irqrestore(&d->state_lock, f);
		}
	} else if (is_sim) {
		d->action_recovery_reason = sim_rr;
		arm_high_lease(d);
		arm_monitor(d);
		r = act_sim(d, sim_rr);
	} else if (is_low) {
		d->action_recovery_reason = RR_LOW_DEADLINE;
		r = act_low(d, !strcmp(action, "fan1_3000_fan2_4600_3s"));
	} else {
		mutex_unlock(&d->fw_lock);
		unwind_action(d);
		mutex_unlock(&d->action_lock);
		return -EINVAL;
	}

	act_err = r;

	if (r && !is_reset) {
		if (is_quiet) {
			int qr = restore_quiet(d);

			mutex_unlock(&d->fw_lock);

			spin_lock_irqsave(&d->state_lock, f);
			if (qr)
				d->quiet_maybe_dirty = true;
			d->action_pending = false;
			if (d->mode == M_MUTATING)
				d->mode = M_IDLE;
			spin_unlock_irqrestore(&d->state_lock, f);
			if (!qr)
				module_pin_release(d);
			mutex_unlock(&d->action_lock);
			return qr ? qr : r;
		}

		if (is_sube) {
			int sr = sube_restore(d);

			mutex_unlock(&d->fw_lock);
			spin_lock_irqsave(&d->state_lock, f);
			d->action_pending = false;
			if (d->mode == M_MUTATING)
				d->mode = M_IDLE;
			spin_unlock_irqrestore(&d->state_lock, f);
			if (!sr)
				module_pin_release(d);
			mutex_unlock(&d->action_lock);
			return sr ? sr : r;
		}

		mutex_unlock(&d->fw_lock);
		sched_rec(d, RR_MONITOR_ERROR);
		spin_lock_irqsave(&d->state_lock, f);
		d->action_pending = false;
		spin_unlock_irqrestore(&d->state_lock, f);
		mutex_unlock(&d->action_lock);
		return r;
	}

	/* auto_reset: handle success AND failure. */
	if (is_reset) {
		if (act_err) {
			mutex_unlock(&d->fw_lock);

			d->reset_complete_ns = 0;

			strscpy(res.action, action, sizeof(res.action));
			res.generation = gen;
			res.sequence = seq;
			res.action_epoch = epoch;
			res.errno_val = act_err;
			res.ack = 0;
			res.simulated = false;
			res.recovery_errno = act_err;
			res.recovery_ack = 0;
			res.deadline_armed_ns = d->deadline_armed_ns;
			res.reset_queued_ns = 0;
			res.reset_call_start_ns = d->reset_call_start_ns;
			res.reset_complete_ns = 0;
			strscpy(res.recovery_state,
				rec_names[RR_ACTION_RESET],
				sizeof(res.recovery_state));
			strscpy(res.deadline_kind, "none",
				sizeof(res.deadline_kind));

			spin_lock_irqsave(&d->state_lock, f);
			d->mode = M_UNRECOVERED;
			d->action_pending = false;
			res.final_manual_active = d->manual_active;
			res.final_possibly_manual = d->possibly_manual;
			res.lease_armed = d->lease_armed;
			res.low_lease_armed = d->low_lease_armed;
			strscpy(res.final_mode, mode_names[d->mode],
				sizeof(res.final_mode));
			spin_unlock_irqrestore(&d->state_lock, f);

			spin_lock_irqsave(&d->result_lock, f);
			d->last_result = res;
			d->has_result = true;
			spin_unlock_irqrestore(&d->result_lock, f);
			mutex_unlock(&d->action_lock);
			return act_err;
		}

		build_res(d, &res);
		res.generation = gen;
		res.sequence = seq;
		res.action_epoch = epoch;
		strscpy(res.action, action, sizeof(res.action));
		res.errno_val = 0;
		res.ack = ACK_DEC;
		res.recovery_errno = 0;
		res.recovery_ack = ACK_DEC;
		res.simulated = false;
		strscpy(res.recovery_state, rec_names[RR_ACTION_RESET],
			sizeof(res.recovery_state));
		res.deadline_armed_ns = d->deadline_armed_ns;
		res.reset_queued_ns = d->reset_queued_ns;
		res.reset_call_start_ns = d->reset_call_start_ns;
		res.reset_complete_ns = d->reset_complete_ns;
		strscpy(res.deadline_kind, "none",
			sizeof(res.deadline_kind));
		mutex_unlock(&d->fw_lock);

		/*
		 * Drain at exit too: the reset happened successfully
		 * but stale work may be queued. drain_epoch was called
		 * on entry; finalize cleanly.
		 */
		cancel_delayed_work_sync(&d->monitor_work);
		mutex_lock(&d->timer_lock);
		hrtimer_cancel(&d->lease_timer);
		mutex_unlock(&d->timer_lock);

		spin_lock_irqsave(&d->state_lock, f);
		d->mode = M_IDLE;
		d->manual_active = false;
		d->possibly_manual = false;
		d->man_f1_tgt = 0;
		d->man_f2_tgt = 0;
		d->lease_armed = false;
		d->low_lease_armed = false;
		d->recovery_pending = false;
		d->recovery_reason = RR_NONE;
		d->action_pending = false;
		d->settle_j = 0;
		res.final_manual_active = false;
		res.final_possibly_manual = false;
		res.lease_armed = false;
		res.low_lease_armed = false;
		strscpy(res.final_mode, mode_names[M_IDLE],
			sizeof(res.final_mode));
		spin_unlock_irqrestore(&d->state_lock, f);

		module_pin_release(d);

		spin_lock_irqsave(&d->result_lock, f);
		d->last_result = res;
		d->has_result = true;
		spin_unlock_irqrestore(&d->result_lock, f);
		mutex_unlock(&d->action_lock);
		return 0;
	}

	/* Post-firmware-mutation state for fan actions. */
	if (is_manual_fan) {
		spin_lock_irqsave(&d->state_lock, f);
		d->manual_active = true;
		d->mode = M_MANUAL;
		d->settle_j = jiffies +
			msecs_to_jiffies(SETTLE_SEC * 1000);
		spin_unlock_irqrestore(&d->state_lock, f);
	}

	/* Quiet/SUBE: return to idle. */
	if (is_quiet || is_sube) {
		spin_lock_irqsave(&d->state_lock, f);
		d->mode = M_IDLE;
		spin_unlock_irqrestore(&d->state_lock, f);
		module_pin_release(d);
	}

	/* Low composite: fw_lock released by act_low, re-release here.
	 * reinit completion before waiting.
	 */
	if (is_low) {
		mutex_unlock(&d->fw_lock);

		wait_for_completion(&d->recovery_done);

		spin_lock_irqsave(&d->result_lock, f);
		res = d->last_result;
		spin_unlock_irqrestore(&d->result_lock, f);

		spin_lock_irqsave(&d->state_lock, f);
		d->action_pending = false;
		spin_unlock_irqrestore(&d->state_lock, f);
		mutex_unlock(&d->action_lock);
		return res.recovery_errno ? res.recovery_errno : 0;
	}

	/* Simulated actions: wait for recovery. */
	if (is_sim) {
		mutex_unlock(&d->fw_lock);

		spin_lock_irqsave(&d->state_lock, f);
		d->action_pending = false;
		spin_unlock_irqrestore(&d->state_lock, f);

		wait_for_completion(&d->recovery_done);

		spin_lock_irqsave(&d->result_lock, f);
		res = d->last_result;
		spin_unlock_irqrestore(&d->result_lock, f);
		mutex_unlock(&d->action_lock);
		return res.recovery_errno ? res.recovery_errno : 0;
	}

	/* Non-reset non-sim non-low: build and publish result. */
	build_res(d, &res);
	res.generation = gen;
	res.sequence = seq;
	res.action_epoch = epoch;
	strscpy(res.action, action, sizeof(res.action));
	res.errno_val = act_err;
	res.ack = d->action_ack;
	res.simulated = false;
	res.recovery_errno = 0;
	res.recovery_ack = 0;
	strscpy(res.recovery_state, rec_names[0], sizeof(res.recovery_state));
	if (d->lease_armed && d->low_lease_armed)
		strscpy(res.deadline_kind, "low_target",
			sizeof(res.deadline_kind));
	else if (d->lease_armed)
		strscpy(res.deadline_kind, "manual_lease",
			sizeof(res.deadline_kind));
	else
		strscpy(res.deadline_kind, "none",
			sizeof(res.deadline_kind));
	res.deadline_armed_ns = d->deadline_armed_ns;
	res.reset_queued_ns = 0;
	res.reset_call_start_ns = 0;
	res.reset_complete_ns = 0;
	mutex_unlock(&d->fw_lock);

	spin_lock_irqsave(&d->result_lock, f);
	d->last_result = res;
	d->has_result = true;
	spin_unlock_irqrestore(&d->result_lock, f);

	spin_lock_irqsave(&d->state_lock, f);
	d->action_pending = false;
	if (d->mode == M_MUTATING)
		d->mode = M_IDLE;
	spin_unlock_irqrestore(&d->state_lock, f);

	mutex_unlock(&d->action_lock);
	return 0;
}

/*
 * cleanup attempts to restore firmware to a safe idle state.
 * Returns 0 only when all required restoration succeeds and
 * all dirty flags are cleared.  On any partial failure the
 * caller must set UNRECOVERED and retain the pin.
 */
static int cleanup(struct validation *d)
{
	unsigned long f;
	bool nr;
	bool nq;
	bool nq_maybe;
	bool ns;
	int reset_err = 0;
	int quiet_err = 0;
	int sube_err = 0;

	spin_lock_irqsave(&d->state_lock, f);
	nr = (d->mode != M_IDLE) || d->possibly_manual;
	nq = d->quiet_active;
	nq_maybe = d->quiet_maybe_dirty;
	ns = d->sube_dirty;
	spin_unlock_irqrestore(&d->state_lock, f);

	cancel_delayed_work_sync(&d->monitor_work);
	mutex_lock(&d->timer_lock);
	hrtimer_cancel(&d->lease_timer);
	mutex_unlock(&d->timer_lock);
	cancel_work_sync(&d->recovery_work);

	mutex_lock(&d->fw_lock);
	if (nr)
		reset_err = reset_fw_locked(d);

	if (nq || nq_maybe)
		quiet_err = restore_quiet(d);

	if (ns)
		sube_err = sube_restore(d);
	mutex_unlock(&d->fw_lock);

	if (reset_err || quiet_err || sube_err)
		return reset_err ? reset_err :
			(quiet_err ? quiet_err : sube_err);

	/* All restoration succeeded.  Atomically finalize. */
	spin_lock_irqsave(&d->state_lock, f);
	if (nr) {
		d->man_f1_tgt = 0;
		d->man_f2_tgt = 0;
	}
	d->mode = M_IDLE;
	d->manual_active = false;
	d->possibly_manual = false;
	d->quiet_active = false;
	d->quiet_maybe_dirty = false;
	d->sube_dirty = false;
	d->sube_disabled = false;
	d->lease_armed = false;
	d->low_lease_armed = false;
	d->recovery_pending = false;
	d->recovery_reason = RR_NONE;
	d->action_pending = false;
	d->settle_j = 0;
	d->monitor_armed = false;
	d->monitor_running = false;
	d->action_name[0] = '\0';
	spin_unlock_irqrestore(&d->state_lock, f);

	module_pin_release(d);

	return 0;
}

/* --- hwmon --- */

static umode_t hwmon_vis(const void *drv, enum hwmon_sensor_types t,
			 u32 a, int ch)
{
	if (t == hwmon_fan && a == hwmon_fan_input && ch < 2)
		return 0444;
	if (t == hwmon_temp && ch < (int)ARRAY_SIZE(temp_labels) &&
	    (a == hwmon_temp_input || a == hwmon_temp_label))
		return 0444;
	return 0;
}

static int hwmon_read(struct device *dev, enum hwmon_sensor_types t,
		      u32 a, int ch, long *val)
{
	struct validation *d = dev_get_drvdata(dev);
	int r;

	mutex_lock(&d->fw_lock);
	if (t == hwmon_fan && a == hwmon_fan_input && ch < 2)
		r = read_fan(d, ch, val);
	else if (t == hwmon_temp && a == hwmon_temp_input &&
		 ch < (int)ARRAY_SIZE(temp_labels))
		r = read_temp(d, ch, val);
	else
		r = -EOPNOTSUPP;
	mutex_unlock(&d->fw_lock);
	return r;
}

static int hwmon_read_str(struct device *dev, enum hwmon_sensor_types t,
			  u32 a, int ch, const char **s)
{
	if (t != hwmon_temp || a != hwmon_temp_label ||
	    ch >= (int)ARRAY_SIZE(temp_labels))
		return -EOPNOTSUPP;
	*s = temp_labels[ch];
	return 0;
}

static ssize_t policy_show(struct device *dev, struct device_attribute *aa,
			   char *b)
{
	struct validation *d = dev_get_drvdata(dev);
	struct sensor_device_attribute *sa = to_sensor_dev_attr(aa);
	unsigned long long v;
	acpi_status st;

	if (sa->index < 0 || sa->index >= F_COUNT)
		return -EINVAL;

	mutex_lock(&d->fw_lock);
	st = acpi_evaluate_integer(d->pl_handles[sa->index],
				   NULL, NULL, &v);
	mutex_unlock(&d->fw_lock);

	if (ACPI_FAILURE(st))
		return -EIO;
	return sysfs_emit(b, "%llu\n", v);
}

static SENSOR_DEVICE_ATTR_RO(firmware_profile_mode, policy, F_FCMO);
static SENSOR_DEVICE_ATTR_RO(bios_enhanced_performance, policy, F_SUBE);
static SENSOR_DEVICE_ATTR_RO(dytc_function, policy, F_CICF);
static SENSOR_DEVICE_ATTR_RO(dytc_mode, policy, F_CICM);
static SENSOR_DEVICE_ATTR_RO(dytc_mmc_enabled, policy, F_VMMC);
static SENSOR_DEVICE_ATTR_RO(dytc_mmc_mode, policy, F_SMMC);
static SENSOR_DEVICE_ATTR_RO(dytc_capabilities, policy, F_FCAP);

static struct attribute *extra_attrs[] = {
	&sensor_dev_attr_firmware_profile_mode.dev_attr.attr,
	&sensor_dev_attr_bios_enhanced_performance.dev_attr.attr,
	&sensor_dev_attr_dytc_function.dev_attr.attr,
	&sensor_dev_attr_dytc_mode.dev_attr.attr,
	&sensor_dev_attr_dytc_mmc_enabled.dev_attr.attr,
	&sensor_dev_attr_dytc_mmc_mode.dev_attr.attr,
	&sensor_dev_attr_dytc_capabilities.dev_attr.attr,
	NULL,
};
static const struct attribute_group extra_grp = { .attrs = extra_attrs };
static const struct attribute_group *extra_grps[] = { &extra_grp, NULL };

static const struct hwmon_ops hwmon_ops = {
	.is_visible = hwmon_vis,
	.read = hwmon_read,
	.read_string = hwmon_read_str,
};

static const u32 fan_cfg[] = { HWMON_F_INPUT, HWMON_F_INPUT, 0 };
static const struct hwmon_channel_info fan_info = {
	.type = hwmon_fan, .config = fan_cfg,
};
static const u32 temp_cfg[] = {
	HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL, 0,
};
static const struct hwmon_channel_info temp_info = {
	.type = hwmon_temp, .config = temp_cfg,
};
static const struct hwmon_channel_info * const hwmon_inf[] = {
	&fan_info, &temp_info, NULL,
};
static const struct hwmon_chip_info chip_info = {
	.ops = &hwmon_ops, .info = hwmon_inf,
};

static int reg_hwmon(struct validation *d)
{
	int r;

	if (d->hwmon_dev || !d->fan_wdev || !d->mbv_wdev)
		return 0;

	d->hwmon_dev = hwmon_device_register_with_info(&d->fan_wdev->dev,
		"thinkbook_wmi", d, &chip_info, extra_grps);
	if (IS_ERR(d->hwmon_dev)) {
		r = PTR_ERR(d->hwmon_dev);
		d->hwmon_dev = NULL;
		return r;
	}
	return 0;
}

static void detach_hwmon(struct validation *d)
{
	struct device *hw;

	if (d->hwmon_dev) {
		hw = d->hwmon_dev;
		d->hwmon_dev = NULL;
		hwmon_device_unregister(hw);
	}
}

/* --- WMI probe/remove/shutdown --- */

static int fan_probe(struct wmi_device *w, const void *c)
{
	int r;

	if (wmidev_instance_count(w) != 1)
		return -ENODEV;

	mutex_lock(&g.fw_lock);
	g.fan_wdev = w;
	r = reg_hwmon(&g);
	if (r)
		g.fan_wdev = NULL;
	mutex_unlock(&g.fw_lock);
	return r;
}

static void fan_remove(struct wmi_device *w)
{
	unsigned long f;
	int cerr;

	mutex_lock(&g.action_lock);

	spin_lock_irqsave(&g.state_lock, f);
	g.ready = false;
	g.exiting = true;
	spin_unlock_irqrestore(&g.state_lock, f);

	cerr = cleanup(&g);
	flush_workqueue(g.recovery_wq);

	spin_lock_irqsave(&g.state_lock, f);
	if (cerr) {
		g.mode = M_UNRECOVERED;
		g.possibly_manual = true;
	}
	spin_unlock_irqrestore(&g.state_lock, f);

	mutex_lock(&g.fw_lock);
	g.fan_wdev = NULL;
	mutex_unlock(&g.fw_lock);

	mutex_unlock(&g.action_lock);

	detach_hwmon(&g);
}

static void fan_shutdown(struct wmi_device *w)
{
	unsigned long f;
	int cerr;

	mutex_lock(&g.action_lock);
	spin_lock_irqsave(&g.state_lock, f);
	g.ready = false;
	g.exiting = true;
	spin_unlock_irqrestore(&g.state_lock, f);
	cerr = cleanup(&g);
	flush_workqueue(g.recovery_wq);
	if (cerr) {
		unsigned long f;

		spin_lock_irqsave(&g.state_lock, f);
		g.mode = M_UNRECOVERED;
		g.possibly_manual = true;
		spin_unlock_irqrestore(&g.state_lock, f);
	}
	mutex_unlock(&g.action_lock);
}

static int mbv_probe(struct wmi_device *w, const void *c)
{
	int r;

	if (wmidev_instance_count(w) != 1)
		return -ENODEV;

	mutex_lock(&g.fw_lock);
	g.mbv_wdev = w;
	r = reg_hwmon(&g);
	if (r)
		g.mbv_wdev = NULL;
	mutex_unlock(&g.fw_lock);
	return r;
}

static void mbv_remove(struct wmi_device *w)
{
	unsigned long f;
	int cerr;

	mutex_lock(&g.action_lock);

	spin_lock_irqsave(&g.state_lock, f);
	g.ready = false;
	g.exiting = true;
	spin_unlock_irqrestore(&g.state_lock, f);

	cerr = cleanup(&g);
	flush_workqueue(g.recovery_wq);

	spin_lock_irqsave(&g.state_lock, f);
	if (cerr) {
		g.mode = M_UNRECOVERED;
		g.possibly_manual = true;
	}
	spin_unlock_irqrestore(&g.state_lock, f);

	mutex_lock(&g.fw_lock);
	g.mbv_wdev = NULL;
	mutex_unlock(&g.fw_lock);

	mutex_unlock(&g.action_lock);

	detach_hwmon(&g);
}

static void mbv_shutdown(struct wmi_device *w)
{
	unsigned long f;
	int cerr;

	mutex_lock(&g.action_lock);
	spin_lock_irqsave(&g.state_lock, f);
	g.ready = false;
	g.exiting = true;
	spin_unlock_irqrestore(&g.state_lock, f);
	cerr = cleanup(&g);
	flush_workqueue(g.recovery_wq);
	if (cerr) {
		unsigned long f;

		spin_lock_irqsave(&g.state_lock, f);
		g.mode = M_UNRECOVERED;
		g.possibly_manual = true;
		spin_unlock_irqrestore(&g.state_lock, f);
	}
	mutex_unlock(&g.action_lock);
}

static const struct wmi_device_id fan_ids[] = {
	{ THINKBOOK_FAN_WMI_GUID, NULL }, {},
};
MODULE_DEVICE_TABLE(wmi, fan_ids);

static const struct wmi_device_id mbv_ids[] = {
	{ THINKBOOK_MBV_WMI_GUID, NULL }, {},
};
MODULE_DEVICE_TABLE(wmi, mbv_ids);

static struct wmi_driver fan_drv = {
	.driver = { .name = "thinkbook-validation-fan" },
	.id_table = fan_ids,
	.probe = fan_probe,
	.remove = fan_remove,
	.shutdown = fan_shutdown,
};

static struct wmi_driver mbv_drv = {
	.driver = { .name = "thinkbook-validation-mbv" },
	.id_table = mbv_ids,
	.probe = mbv_probe,
	.remove = mbv_remove,
	.shutdown = mbv_shutdown,
};

static const struct dmi_system_id dmi_tbl[] = {
	{
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "21J8"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "LNVNB161216"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "LRCN52WW"),
		},
	},
	{},
};
MODULE_DEVICE_TABLE(dmi, dmi_tbl);

/* --- Debugfs --- */

struct dbuf {
	char *d;
	size_t l;
};

static int status_open(struct inode *ino, struct file *filp)
{
	struct dbuf *b;
	struct telemetry tm = { };
	struct jout j;
	unsigned long f;

	b = kzalloc_obj(*b, GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	b->d = kzalloc(2048, GFP_KERNEL);
	if (!b->d) {
		kfree(b);
		return -ENOMEM;
	}

	mutex_lock(&g.fw_lock);
	read_telem(&g, &tm);
	mutex_unlock(&g.fw_lock);

	jinit(&j, b->d, 2048);

	spin_lock_irqsave(&g.state_lock, f);
	jpf(&j, "{\"version\":\"1.0\",\"generation\":%llu,\"sequence\":%llu,\"mode\":\"%s\",\"ready\":%s,\"action_pending\":%s,\"manual_active\":%s,\"possibly_manual\":%s,\"lease_armed\":%s,\"low_lease_armed\":%s,\"action\":\"%s\",\"telemetry_valid\":%s,\"fans\":[%ld,%ld],\"temps\":[%ld,%ld,%ld,%ld,%ld,%ld,%ld],\"policy\":{", g.generation, g.action_sequence, mode_names[g.mode], g.ready ? "true" : "false", g.action_pending ? "true" : "false", g.manual_active ? "true" : "false", g.possibly_manual ? "true" : "false", g.lease_armed ? "true" : "false", g.low_lease_armed ? "true" : "false", g.action_name, tm.valid ? "true" : "false", tm.fans[0], tm.fans[1], tm.temps[0], tm.temps[1], tm.temps[2], tm.temps[3], tm.temps[4], tm.temps[5], tm.temps[6]);
	spin_unlock_irqrestore(&g.state_lock, f);

	jpol(&j, tm.policy);
	jpf(&j, "}}\n");

	b->l = strlen(b->d);
	filp->private_data = b;
	return 0;
}

static ssize_t status_read(struct file *f, char __user *u, size_t c, loff_t *o)
{
	struct dbuf *b = f->private_data;

	return simple_read_from_buffer(u, c, o, b->d, b->l);
}

static int status_rel(struct inode *i, struct file *f)
{
	struct dbuf *b = f->private_data;

	kfree(b->d);
	kfree(b);
	return 0;
}

static const struct file_operations status_fops = {
	.owner = THIS_MODULE,
	.open = status_open,
	.read = status_read,
	.llseek = default_llseek,
	.release = status_rel,
};

static int result_open(struct inode *ino, struct file *filp)
{
	struct dbuf *b;
	struct jout j;
	unsigned long f;

	b = kzalloc_obj(*b, GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	b->d = kzalloc(4096, GFP_KERNEL);
	if (!b->d) {
		kfree(b);
		return -ENOMEM;
	}

	spin_lock_irqsave(&g.result_lock, f);
	if (g.has_result) {
		struct action_result r;

		r = g.last_result;
		spin_unlock_irqrestore(&g.result_lock, f);

		jinit(&j, b->d, 4096);
		jpf(&j, "{\"version\":\"1.0\",\"generation\":%llu,\"sequence\":%llu,\"action\":\"%s\",\"errno\":%d,\"ack\":%d,\"recovery_state\":\"%s\",\"recovery_errno\":%d,\"recovery_ack\":%d,\"simulated\":%s,\"deadline_kind\":\"%s\",\"deadline_armed_ns\":%llu,\"reset_queued_ns\":%llu,\"reset_call_start_ns\":%llu,\"reset_complete_ns\":%llu,\"final_mode\":\"%s\",\"final_manual_active\":%s,\"final_possibly_manual\":%s,\"lease_armed\":%s,\"low_lease_armed\":%s,\"telemetry_valid\":%s,\"pre\":{", r.generation, r.sequence, r.action, r.errno_val, r.ack, r.recovery_state, r.recovery_errno, r.recovery_ack, r.simulated ? "true" : "false", r.deadline_kind, r.deadline_armed_ns, r.reset_queued_ns, r.reset_call_start_ns, r.reset_complete_ns, r.final_mode, r.final_manual_active ? "true" : "false", r.final_possibly_manual ? "true" : "false", r.lease_armed ? "true" : "false", r.low_lease_armed ? "true" : "false", r.telemetry_valid ? "true" : "false");
		jtm(&j, &r.pre);
		jpf(&j, "},\"post\":{");
		jtm(&j, &r.post);
		jpf(&j, "}}\n");
	} else {
		spin_unlock_irqrestore(&g.result_lock, f);
		memcpy(b->d, "{\"action\":\"none\",\"state\":\"idle\"}\n", 34);
	}

	b->l = strlen(b->d);
	filp->private_data = b;
	return 0;
}

static ssize_t result_read(struct file *f, char __user *u, size_t c, loff_t *o)
{
	struct dbuf *b = f->private_data;

	return simple_read_from_buffer(u, c, o, b->d, b->l);
}

static int result_rel(struct inode *i, struct file *f)
{
	struct dbuf *b = f->private_data;

	kfree(b->d);
	kfree(b);
	return 0;
}

static const struct file_operations result_fops = {
	.owner = THIS_MODULE,
	.open = result_open,
	.read = result_read,
	.llseek = default_llseek,
	.release = result_rel,
};

static ssize_t cap_read(struct file *f, char __user *u, size_t c, loff_t *o)
{
	return simple_read_from_buffer(u, c, o, caps_str,
				       sizeof(caps_str) - 1);
}

static const struct file_operations cap_fops = {
	.owner = THIS_MODULE,
	.read = cap_read,
	.llseek = default_llseek,
};

static ssize_t action_write(struct file *f, const char __user *u,
			    size_t c, loff_t *o)
{
	char a[128];
	int r;

	if (!c || c >= sizeof(a))
		return -EINVAL;
	if (copy_from_user(a, u, c))
		return -EFAULT;

	a[c] = '\0';

	if (memchr(a, '\0', c))
		return -EINVAL;

	if (a[c - 1] == '\n')
		a[c - 1] = '\0';

	if (strcspn(a, " \t\r\n\v\f") != strlen(a))
		return -EINVAL;

	if (!a[0])
		return -EINVAL;
	if (!action_ok(a))
		return -EINVAL;

	r = execute_action(&g, a);
	return r ? r : c;
}

static const struct file_operations act_fops = {
	.owner = THIS_MODULE,
	.write = action_write,
	.llseek = noop_llseek,
};

/* --- PM / reboot --- */

static int pm_cb(struct notifier_block *n, unsigned long m, void *u)
{
	unsigned long f;
	int cerr;

	if (m == PM_POST_SUSPEND || m == PM_POST_HIBERNATION) {
		mutex_lock(&g.action_lock);

		spin_lock_irqsave(&g.state_lock, f);
		if (g.exiting && g.mode == M_IDLE &&
		    g.fan_wdev && g.mbv_wdev) {
			g.exiting = false;
			g.ready = true;
		}
		spin_unlock_irqrestore(&g.state_lock, f);

		mutex_unlock(&g.action_lock);
		return NOTIFY_DONE;
	}

	if (m != PM_HIBERNATION_PREPARE && m != PM_SUSPEND_PREPARE)
		return NOTIFY_DONE;

	mutex_lock(&g.action_lock);

	spin_lock_irq(&g.state_lock);
	g.ready = false;
	g.exiting = true;
	spin_unlock_irq(&g.state_lock);

	cerr = cleanup(&g);
	flush_workqueue(g.recovery_wq);

	spin_lock_irq(&g.state_lock);
	if (cerr) {
		g.mode = M_UNRECOVERED;
		g.possibly_manual = true;
	} else {
		g.mode = M_IDLE;
		g.possibly_manual = false;
	}
	g.action_pending = false;
	spin_unlock_irq(&g.state_lock);

	mutex_unlock(&g.action_lock);

	if (cerr)
		return NOTIFY_BAD;
	return NOTIFY_OK;
}

static int reboot_cb(struct notifier_block *n, unsigned long c, void *cmd)
{
	unsigned long f;
	int cerr;

	mutex_lock(&g.action_lock);
	spin_lock_irqsave(&g.state_lock, f);
	g.ready = false;
	g.exiting = true;
	spin_unlock_irqrestore(&g.state_lock, f);
	cerr = cleanup(&g);
	flush_workqueue(g.recovery_wq);
	if (cerr) {
		unsigned long f;

		spin_lock_irqsave(&g.state_lock, f);
		g.mode = M_UNRECOVERED;
		g.possibly_manual = true;
		spin_unlock_irqrestore(&g.state_lock, f);
	}
	mutex_unlock(&g.action_lock);
	return NOTIFY_DONE;
}

/* --- Init/exit --- */

static int __init thinkbook_validation_init(void)
{
	int r;

	if (!dmi_check_system(dmi_tbl))
		return -ENODEV;

	r = verify_dsdt();
	if (r)
		return r;
	g.dsdt_verified = true;

	r = init_handles(&g);
	if (r)
		return r;

	g.generation = 1;
	g.action_sequence = 0;
	g.action_epoch = 0;
	g.mode = M_IDLE;

	hrtimer_setup(&g.lease_timer, lease_exp_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	INIT_DELAYED_WORK(&g.monitor_work, monitor_work_fn);

	g.recovery_wq = alloc_workqueue("thinkbook_recovery",
		WQ_HIGHPRI | WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!g.recovery_wq)
		return -ENOMEM;

	INIT_WORK(&g.recovery_work, recovery_work_fn);
	init_completion(&g.recovery_done);

	g.pm_nb.notifier_call = pm_cb;
	g.pm_nb.priority = INT_MAX;
	g.reboot_nb.notifier_call = reboot_cb;
	g.reboot_nb.priority = INT_MAX;

	r = wmi_driver_register(&mbv_drv);
	if (r)
		goto e0;

	r = wmi_driver_register(&fan_drv);
	if (r)
		goto e1;

	if (!g.fan_wdev || !g.mbv_wdev) {
		r = -ENODEV;
		goto e2;
	}

	g.debugfs_dir = debugfs_create_dir("thinkbook_21j8_validation", NULL);
	if (IS_ERR_OR_NULL(g.debugfs_dir)) {
		r = g.debugfs_dir ? PTR_ERR(g.debugfs_dir) : -ENOMEM;
		g.debugfs_dir = NULL;
		goto e2;
	}

	if (!debugfs_create_file("capabilities", 0444, g.debugfs_dir,
				 NULL, &cap_fops)) {
		r = -ENOMEM;
		goto e3;
	}
	if (!debugfs_create_file("status", 0444, g.debugfs_dir,
				 NULL, &status_fops)) {
		r = -ENOMEM;
		goto e3;
	}
	if (!debugfs_create_file("result", 0444, g.debugfs_dir,
				 NULL, &result_fops)) {
		r = -ENOMEM;
		goto e3;
	}

	r = register_pm_notifier(&g.pm_nb);
	if (r)
		goto e3;

	r = register_reboot_notifier(&g.reboot_nb);
	if (r)
		goto e4;

	if (!debugfs_create_file("action", 0200, g.debugfs_dir,
				 NULL, &act_fops)) {
		r = -ENOMEM;
		goto e5;
	}

	spin_lock_irq(&g.state_lock);
	g.ready = true;
	spin_unlock_irq(&g.state_lock);

	return 0;

e5:
	unregister_reboot_notifier(&g.reboot_nb);
e4:
	unregister_pm_notifier(&g.pm_nb);
e3:
	debugfs_remove_recursive(g.debugfs_dir);
	g.debugfs_dir = NULL;
e2:
	wmi_driver_unregister(&fan_drv);
e1:
	wmi_driver_unregister(&mbv_drv);
e0:
	destroy_workqueue(g.recovery_wq);
	return r;
}
module_init(thinkbook_validation_init);

static void __exit thinkbook_validation_exit(void)
{
	unsigned long f;
	int cerr;

	spin_lock_irqsave(&g.state_lock, f);
	g.exiting = true;
	g.ready = false;
	spin_unlock_irqrestore(&g.state_lock, f);

	unregister_reboot_notifier(&g.reboot_nb);
	unregister_pm_notifier(&g.pm_nb);

	mutex_lock(&g.action_lock);
	cerr = cleanup(&g);
	flush_workqueue(g.recovery_wq);

	if (cerr) {
		spin_lock_irqsave(&g.state_lock, f);
		g.mode = M_UNRECOVERED;
		g.possibly_manual = true;
		spin_unlock_irqrestore(&g.state_lock, f);
	}

	mutex_unlock(&g.action_lock);

	wmi_driver_unregister(&fan_drv);
	wmi_driver_unregister(&mbv_drv);

	debugfs_remove_recursive(g.debugfs_dir);
	detach_hwmon(&g);
	destroy_workqueue(g.recovery_wq);
}
module_exit(thinkbook_validation_exit);

MODULE_AUTHOR("OpenCode");
MODULE_DESCRIPTION("ThinkBook 21J8 exact-machine validation backend");
MODULE_LICENSE("GPL");
