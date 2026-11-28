/* SPDX-License-Identifier: GPL-2.0-only */
/* Host fixture for verbatim controller functions; kernel boundaries are mocked. */
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "control.h"
#include "transaction.h"
#include "supervisor.h"
#include "profile_transaction.h"

typedef uint64_t u64;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1U << (n))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(t, a, b) min((t)(a), (t)(b))
#define GFP_KERNEL 0
#define THIS_MODULE NULL
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))

struct device { void *data; };
struct device_attribute { struct { const char *name; } attr; };
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; };
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define to_delayed_work(ptr) container_of(ptr, struct delayed_work, work)
struct tb21j8_curve_config {
	struct tb21j8_point points[TB21J8_MAX_POINTS];
	unsigned int count, source, hysteresis, rise_ms, fall_ms;
	struct tb21j8_curve_runtime runtime;
};
struct tb21j8_device {
	int io_lock, vpc, policy_control;
	struct delayed_work monitor;
	bool stopping, suspended, pinned, override, curve_mode, fan_policy_valid;
	struct tb21j8_transaction fan;
	struct tb21j8_curve_config curve[2];
	struct tb21j8_policy fan_policy;
	unsigned int desired[2], retry_ms, curve_generation;
	u64 started_ms[2], session_deadline_ms;
	int last_error;
};

static bool enable_control = true;
static void *control_wq;
static const struct tb21j8_limits limits = {
	.cpu_max_mc = 90000, .gpu_max_mc = 80000, .stale_ms = 1000,
};
static unsigned int writes, policy_calls, allocations, locks, references;
static unsigned int schedules, scheduled_ms, sleeps;
static unsigned int fail_write, fail_resets;
static bool refuse_pin, bad_ack;
static int telemetry_error, policy_error;
static long fan_rpm[2] = {2000, 2000};
static u64 now_ms = 100;
static struct tb21j8_policy observed_policy;

static void *dev_get_drvdata(struct device *dev) { return dev->data; }
static void mutex_lock(int *lock) { assert(!*lock); *lock = 1; locks++; }
static void mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
static void lockdep_assert_held(int *lock) { assert(*lock); }
static bool try_module_get(void *module)
{
	if (refuse_pin)
		return false;
	references++;
	return true;
}
static void module_put(void *module) { assert(references); references--; }
static void msleep(unsigned int ms) { assert(ms == 200); sleeps++; }
static unsigned int msecs_to_jiffies(unsigned int ms) { return ms; }
static void mod_delayed_work(void *queue, void *work, unsigned int delay)
{
	schedules++;
	scheduled_ms = delay;
}
static u64 ktime_get_boottime(void) { return now_ms; }
static u64 ktime_to_ms(u64 time) { return time; }
static char *kstrndup(const char *buf, size_t count, int flags)
{
	allocations++;
	return strndup(buf, count);
}
#define kfree free
static char *skip_spaces(const char *text)
{
	while (isspace((unsigned char)*text))
		text++;
	return (char *)text;
}
static char *strim(char *text)
{
	char *start = skip_spaces(text), *end = start + strlen(start);
	while (end > start && isspace((unsigned char)end[-1]))
		*--end = 0;
	return start;
}
static int kstrtoint(const char *text, int base, int *out)
{
	char *end;
	long value;
	if (!text || !*text)
		return -EINVAL;
	errno = 0;
	value = strtol(text, &end, base);
	if (errno || end == text || (*end && strcmp(end, "\n")) ||
	    value < INT_MIN || value > INT_MAX)
		return -EINVAL;
	*out = value;
	return 0;
}
static int kstrtouint(const char *text, int base, unsigned int *out)
{
	int value, ret = kstrtoint(text, base, &value);
	if (ret || value < 0)
		return -EINVAL;
	*out = value;
	return 0;
}
static bool sysfs_streq(const char *a, const char *b)
{
	size_t n = strlen(b);
	return !strncmp(a, b, n) && (!a[n] || !strcmp(a + n, "\n"));
}
static int match_string(const char * const *strings, size_t count, const char *text)
{
	size_t i;
	for (i = 0; i < count; i++)
		if (!strcmp(strings[i], text))
			return i;
	return -EINVAL;
}
static int tb21j8_policy_passive(struct tb21j8_policy *policy)
{
	if (!policy_error)
		*policy = observed_policy;
	return policy_error;
}
static struct tb21j8_profile_request last_request;
static int tb21j8_policy_execute(int vpc, int *control,
	const struct tb21j8_profile_request *request, bool adopt)
{
	policy_calls++;
	if (request)
		last_request = *request;
	return 0;
}
static int telemetry_locked(struct tb21j8_device *data, bool temperature,
	unsigned int channel, long *value)
{
	*value = temperature ? 40000 : fan_rpm[channel];
	return telemetry_error;
}
static int transport(void *context, unsigned int payload, unsigned int *ack)
{
	writes++;
	*ack = bad_ack ? 0 : 0xac;
	if (payload == 0x64 && fail_resets) {
		fail_resets--;
		return -EIO;
	}
	return writes == fail_write ? -EIO : 0;
}

#include "module_glue.inc"

static struct tb21j8_device fixture(void)
{
	struct tb21j8_device data = {0};
	writes = policy_calls = allocations = locks = references = 0;
	schedules = scheduled_ms = sleeps = fail_write = fail_resets = 0;
	refuse_pin = bad_ack = false;
	telemetry_error = policy_error = 0;
	fan_rpm[0] = fan_rpm[1] = 2000;
	memset(&observed_policy, 0, sizeof(observed_policy));
	enable_control = true;
	now_ms = 100;
	data.fan.write = transport;
	data.fan.mode = TB21J8_AUTOMATIC;
	data.desired[0] = data.desired[1] = 1500;
	for (unsigned int i = 0; i < 2; i++) {
		data.curve[i].count = 2;
		data.curve[i].points[0] = (struct tb21j8_point){30000, 1000};
		data.curve[i].points[1] = (struct tb21j8_point){70000, 3000};
	}
	return data;
}

static void malformed_requests(void)
{
	typedef ssize_t (*store)(struct device *, struct device_attribute *,
		const char *, size_t);
	const struct { store call; const char *input; size_t count; } cases[] = {
		{fan_control_store, "manual\0automatic", sizeof("manual\0automatic") - 1},
		{fan_control_store, "automatic\0garbage", sizeof("automatic\0garbage") - 1},
		{fan_targets_store, "0 0\0invalid", sizeof("0 0\0invalid") - 1},
		{policy_request_store, "base=quiet\0 base=performance",
		 sizeof("base=quiet\0 base=performance") - 1},
		{policy_reconcile_store, "adopt\0garbage", sizeof("adopt\0garbage") - 1},
		{fan_control_store, "", 0}, {fan_targets_store, "", 0},
		{policy_request_store, "", 0}, {policy_reconcile_store, "", 0},
	};
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct tb21j8_device data = fixture(), before = data;
		struct device dev = {&data};
		assert(cases[i].call(&dev, NULL, cases[i].input, cases[i].count) == -EINVAL);
		assert(!memcmp(&before, &data, sizeof(data)));
		assert(!writes && !policy_calls && !allocations && !locks && !references);
	}
	struct tb21j8_device data = fixture();
	struct device dev = {&data};
	const char request[] = "base=quiet vstp=1\n";
	const char duplicate[] = "base=quiet base=performance";
	assert(policy_request_store(&dev, NULL, request, sizeof(request) - 1) == sizeof(request) - 1);
	assert(policy_reconcile_store(&dev, NULL, "adopt\n", 6) == 6);
	assert(policy_calls == 2);
	assert(policy_request_store(&dev, NULL, duplicate, sizeof(duplicate) - 1) == -EINVAL);
	assert(policy_calls == 2);
	assert(policy_request_store(&dev, NULL, "recover=0", 9) == -EINVAL);
	assert(policy_request_store(&dev, NULL, "recover=0 base=quiet", 20) == -EINVAL);
	assert(policy_request_store(&dev, NULL, "recover=1 base=quiet", 20) == -EINVAL);
	assert(policy_calls == 2);
	assert(policy_request_store(&dev, NULL, "recover=1", 9) == 9);
	assert(last_request.recover == 1 && last_request.base == TB21J8_REQUEST_BASE_KEEP);
	assert(last_request.sube == -1 && last_request.intelligent == -1);
	enable_control = false;
	assert(policy_request_store(&dev, NULL, "recover=1", 9) == -EPERM);
	assert(policy_calls == 3);
}

static void replace_curves(struct tb21j8_device *data, bool busy)
{
	struct device dev = {data};
	struct device_attribute attr = {{"fan1_curve"}};
	const char curve[] = "1 0 0 0 30000:1000 70000:3000";
	const char pair[] = "1 0 0 0 30000:1000 70000:3000|2 0 0 0 30000:1000 70000:3000";
	unsigned int generation = data->curve_generation;
	assert(curve_store(&dev, &attr, curve, sizeof(curve) - 1) ==
		(busy ? -EBUSY : (ssize_t)sizeof(curve) - 1));
	assert(fan_curves_store(&dev, NULL, pair, sizeof(pair) - 1) ==
		(busy ? -EBUSY : (ssize_t)sizeof(pair) - 1));
	assert(data->curve_generation == generation + (busy ? 0 : 2));
}

static void curve_failures(void)
{
	for (unsigned int failure = 0; failure < 4; failure++) {
		struct tb21j8_device data = fixture();
		struct device dev = {&data};
		if (failure == 0)
			telemetry_error = -ENODATA;
		else if (failure == 1)
			policy_error = -EIO;
		else if (failure == 2)
			fail_write = 2; /* Partial pair, then acknowledged automatic recovery. */
		else
			refuse_pin = true;
		assert(fan_control_store(&dev, NULL, "curve\n", 6) < 0);
		assert(!data.curve_mode && !data.fan.possibly_manual && !data.pinned);
		assert(!references);
		replace_curves(&data, false);
	}
}

static void recovery_and_admission(void)
{
	struct tb21j8_device data = fixture();
	struct device dev = {&data};
	fail_write = 2;
	fail_resets = 6; /* Transaction recovery plus five controller attempts. */
	assert(fan_control_store(&dev, NULL, "curve", 5) == -EIO);
	assert(data.curve_mode && data.fan.possibly_manual && data.pinned);
	assert(references == 1 && data.retry_ms == 5000 && scheduled_ms == 5000);
	assert(sleeps == 4);
	replace_curves(&data, true);
	assert(fan_control_store(&dev, NULL, "automatic", 9) == 9);
	assert(!data.curve_mode && !data.fan.possibly_manual && !references);
	replace_curves(&data, false);

	data = fixture();
	assert(fan_targets_store(&dev, NULL, "1500 2000\n", 10) == 10);
	assert(writes == 2 && data.pinned && references == 1 && scheduled_ms == 250);
	observed_policy.sube = 1;
	assert(fan_control_store(&dev, NULL, "manual", 6) == -EUCLEAN);
	assert(writes == 3 && !data.fan.possibly_manual && !references);

	for (unsigned int suspended = 0; suspended < 2; suspended++) {
		data = fixture();
		data.suspended = suspended;
		data.stopping = !suspended;
		assert(fan_control_store(&dev, NULL, "manual", 6) == -EBUSY);
		assert(fan_targets_store(&dev, NULL, "0 0", 3) == -EBUSY);
		assert(!writes && !schedules && !references);
	}
	data = fixture();
	bad_ack = true;
	assert(fan_control_store(&dev, NULL, "manual", 6) == -EIO);
	assert(data.fan.possibly_manual && data.pinned && references == 1);
	bad_ack = false;
	assert(fan_control_store(&dev, NULL, "automatic", 9) == 9);
	assert(!references);
}

static void timed_sessions(void)
{
	struct tb21j8_device data = fixture();
	struct device dev = {&data};
	const char *invalid[] = {"timed 0", "timed 86401", "timed -1", "timed 1 extra"};

	for (unsigned int i = 0; i < ARRAY_SIZE(invalid); i++)
		assert(fan_control_store(&dev, NULL, invalid[i], strlen(invalid[i])) == -EINVAL);
	assert(!writes && !references);
	assert(fan_control_store(&dev, NULL, "timed 1", 7) == 7);
	assert(data.session_deadline_ms == 1100 && data.fan.possibly_manual);
	now_ms = 1099;
	assert(!expire_session_locked(&data));
	assert(writes == 2);
	now_ms = 1100;
	monitor_work(&data.monitor.work);
	assert(writes == 3 && !data.session_deadline_ms && !references);
	assert(data.fan.mode == TB21J8_AUTOMATIC);
	assert(fan_control_store(&dev, NULL, "timed 2", 7) == 7);
	fail_resets = 5;
	now_ms += 2000;
	monitor_work(&data.monitor.work);
	assert(data.fan.mode == TB21J8_FAULT && references == 1);
	assert(data.session_deadline_ms && scheduled_ms == 5000);
	monitor_work(&data.monitor.work);
	assert(!data.session_deadline_ms && !references);
	assert(fan_control_store(&dev, NULL, "timed 86400", 11) == 11);
	u64 deadline = data.session_deadline_ms;
	refuse_pin = false;
	/* Invalid replacement cannot cancel the active deadline. */
	assert(fan_control_store(&dev, NULL, "timed 0", 7) == -EINVAL);
	assert(data.session_deadline_ms == deadline);
	assert(fan_control_store(&dev, NULL, "manual", 6) == 6);
	assert(!data.session_deadline_ms);
	assert(fan_control_store(&dev, NULL, "automatic", 9) == 9);
	assert(!references);
	data = fixture();
	telemetry_error = -EIO;
	assert(fan_control_store(&dev, NULL, "timed 2", 7) == -EIO);
	assert(!data.session_deadline_ms && !references);
	data = fixture();
	assert(fan_control_store(&dev, NULL, "timed 1", 7) == 7);
	fail_write = writes + 1;
	assert(fan_targets_store(&dev, NULL, "2000 2000", 9) == -EIO);
	assert(data.fan.mode == TB21J8_AUTOMATIC && !references);
	assert(!data.session_deadline_ms);
	unsigned int recovered_writes = writes;
	now_ms += 2000;
	/* The already queued monitor must not reset acknowledged automatic state. */
	monitor_work(&data.monitor.work);
	assert(writes == recovered_writes);
	data = fixture();
	assert(fan_control_store(&dev, NULL, "timed 1", 7) == 7);
	deadline = data.session_deadline_ms;
	fail_write = writes + 1;
	fail_resets = 6; /* Transaction recovery plus the controller's five attempts. */
	assert(fan_targets_store(&dev, NULL, "2000 2000", 9) == -EIO);
	assert(data.fan.mode == TB21J8_FAULT && references == 1);
	assert(data.session_deadline_ms == deadline && scheduled_ms == 5000);
	now_ms = deadline;
	monitor_work(&data.monitor.work);
	assert(!data.session_deadline_ms && !references);
}

static void target_increase_grace(void)
{
	struct tb21j8_device data = fixture();
	struct device dev = {&data};

	assert(fan_targets_store(&dev, NULL, "1000 1000", 9) == 9);
	now_ms = 20100;
	assert(fan_targets_store(&dev, NULL, "4400 1000", 9) == 9);
	now_ms = 20101;
	monitor_work(&data.monitor.work);
	assert(data.fan.mode == TB21J8_MANUAL);
	/* Repeated upward changes must not extend the original grace deadline. */
	now_ms = 25000;
	assert(fan_targets_store(&dev, NULL, "4600 1000", 9) == 9);
	now_ms = 30099;
	monitor_work(&data.monitor.work);
	assert(data.fan.mode == TB21J8_MANUAL);
	now_ms = 30100;
	monitor_work(&data.monitor.work);
	assert(data.fan.mode == TB21J8_AUTOMATIC);
	assert(!references);

	data = fixture();
	assert(fan_targets_store(&dev, NULL, "1000 1000", 9) == 9);
	now_ms = 20100;
	assert(fan_targets_store(&dev, NULL, "4400 1000", 9) == 9);
	now_ms = 25000;
	fan_rpm[0] = 2300;
	monitor_work(&data.monitor.work);
	now_ms = 30100;
	monitor_work(&data.monitor.work);
	assert(data.fan.mode == TB21J8_MANUAL);
	assert(fan_control_store(&dev, NULL, "automatic", 9) == 9);
	assert(!references);
}

static void recovered_transaction_state(void)
{
	struct tb21j8_device data = fixture();
	struct device dev = {&data};

	assert(fan_control_store(&dev, NULL, "timed 10", 8) == 8);
	data.override = true;
	data.retry_ms = 5000;
	fail_write = writes + 1;
	assert(fan_targets_store(&dev, NULL, "2000 2000", 9) == -EIO);
	assert(data.fan.mode == TB21J8_AUTOMATIC && !data.fan.possibly_manual);
	assert(!data.override && !data.fan_policy_valid && !data.retry_ms);
	assert(!data.session_deadline_ms && !data.curve_mode && !references);

	data = fixture();
	assert(fan_control_store(&dev, NULL, "curve", 5) == 5);
	data.curve[0].points[0].rpm = 2000;
	fail_write = writes + 1;
	unsigned int before = writes;
	monitor_work(&data.monitor.work);
	assert(writes == before + 2); /* Failed setter, one acknowledged reset. */
	assert(data.fan.mode == TB21J8_AUTOMATIC && !data.curve_mode);
	assert(!data.fan_policy_valid && !references);

	data = fixture();
	assert(fan_control_store(&dev, NULL, "curve", 5) == 5);
	data.curve[0].points[0].rpm = 2000;
	fail_write = writes + 1;
	fail_resets = 6;
	monitor_work(&data.monitor.work);
	assert(data.fan.mode == TB21J8_FAULT && data.fan.possibly_manual);
	assert(data.curve_mode && data.pinned && references == 1 && scheduled_ms == 5000);
	monitor_work(&data.monitor.work);
	assert(data.fan.mode == TB21J8_AUTOMATIC && !data.curve_mode && !references);
}

static void control_toggle(void)
{
	struct tb21j8_device data = fixture();
	struct device dev = {&data};
	const char *invalid[] = {"", "2", "1abc", "on", "off"};

	for (unsigned int i = 0; i < ARRAY_SIZE(invalid); i++)
		assert(fan_control_enabled_store(&dev, NULL, invalid[i], strlen(invalid[i])) == -EINVAL);
	assert(enable_control);

	/* Disabling control while fans are manual must reset fans to automatic. */
	assert(fan_targets_store(&dev, NULL, "3000 3200", 9) == 9);
	assert(data.fan.possibly_manual && references == 1);
	assert(fan_control_enabled_store(&dev, NULL, "0\n", 2) == 2);
	assert(!enable_control);
	assert(data.fan.mode == TB21J8_AUTOMATIC && !data.fan.possibly_manual && !references);
	assert(fan_targets_store(&dev, NULL, "3000 3200", 9) == -EPERM);
	assert(policy_request_store(&dev, NULL, "base=balanced", 13) == -EPERM);

	/* Blocked lifecycle rejects toggle without mutating state. */
	data.suspended = true;
	assert(fan_control_enabled_store(&dev, NULL, "1", 1) == -EBUSY);
	assert(!enable_control);
	data.suspended = false;

	/* Re-enabling control restores write admission. */
	assert(fan_control_enabled_store(&dev, NULL, "1", 1) == 1);
	assert(enable_control);
	assert(fan_targets_store(&dev, NULL, "2600 2800", 9) == 9);
	assert(fan_control_store(&dev, NULL, "automatic", 9) == 9);
	assert(!references);
}

int main(void)
{
	malformed_requests();
	curve_failures();
	recovery_and_admission();
	timed_sessions();
	target_increase_grace();
	recovered_transaction_state();
	control_toggle();
	puts("module glue tests passed");
	return 0;
}
