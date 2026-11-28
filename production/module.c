// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/wmi.h>
#include <linux/workqueue.h>
#include <linux/suspend.h>
#include <linux/reboot.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include "transaction.h"
#include "supervisor.h"
#include "policy_kernel.h"
#include "power.h"
#include "power_transport.h"
#include "../integration/ideapad/thinkbook-bridge.h"

#define THERMAL_GUID "777B54E3-DDDC-4B2C-8B88-68A26A8835D0"
#define MBV_GUID "033D22A2-8254-46B8-BB7B-59C488C96A3F"

/* Registry lock also serializes teardown against endpoint attachment. */
static DEFINE_MUTEX(registry_lock);
static LIST_HEAD(devices);
static struct workqueue_struct *control_wq;
static bool enable_control;
module_param(enable_control, bool, 0400);
MODULE_PARM_DESC(enable_control, "Enable writable fan, policy, and power controls (default: false)");

struct tb21j8_curve_config {
	struct tb21j8_point points[TB21J8_MAX_POINTS];
	unsigned int count, source, hysteresis, rise_ms, fall_ms;
	struct tb21j8_curve_runtime runtime;
};

struct tb21j8_device {
	struct list_head entry;
	struct device *parent;
	struct wmi_device *endpoint[2];
	struct device *hwmon;
	struct mutex io_lock;
	acpi_handle vpc;
	struct tb21j8_policy_control policy_control;
	bool profile_bound;
	struct tb21j8_transaction fan;
	struct tb21j8_policy fan_policy;
	bool fan_policy_valid;
	struct delayed_work monitor;
	struct delayed_work power_monitor;
	struct tb21j8_power_transaction power;
	struct tb21j8_power_transport power_transport;
	unsigned int desired[2];
	unsigned int retry_ms;
	u64 started_ms[2];
	u64 session_deadline_ms;
	bool stopping, suspended, pinned, override;
	int last_error;
	bool curve_mode;
	struct tb21j8_curve_config curve[2];
	u64 curve_generation;
};

static const struct attribute_group control_group;

/* Exact-firmware namespace association, not a GUID-wide search for a VPC. */
static int resolve_vpc(struct device *parent, acpi_handle *vpc)
{
	acpi_handle wm00;

	if (!parent->parent ||
	    ACPI_FAILURE(acpi_get_handle(NULL, "\\_SB.WM00", &wm00)) ||
	    ACPI_HANDLE(parent->parent) != wm00 ||
	    ACPI_FAILURE(acpi_get_handle(NULL, "\\_SB.PC00.LPCB.EC0.VPC0", vpc)))
		return -ENODEV;
	return 0;
}

/* Each read is a fresh consistent sample, not an atomic multi-file snapshot. */
#define POLICY_ATTRIBUTE(name, member) \
static ssize_t policy_##name##_show(struct device *dev, \
		struct device_attribute *attr, char *buf) \
{ \
	struct tb21j8_device *data = dev_get_drvdata(dev); \
	struct tb21j8_policy policy; \
	int ret = tb21j8_policy_snapshot(data->vpc, &data->policy_control, &policy); \
	return ret ? ret : sysfs_emit(buf, "%u\n", policy.member); \
} \
static DEVICE_ATTR_RO(policy_##name)

POLICY_ATTRIBUTE(fcmo, fcmo);
POLICY_ATTRIBUTE(sube, sube);
POLICY_ATTRIBUTE(function, function);
POLICY_ATTRIBUTE(mode, mode);
POLICY_ATTRIBUTE(flags, flags);
POLICY_ATTRIBUTE(gaming, gaming);
POLICY_ATTRIBUTE(smyh, smyh);
POLICY_ATTRIBUTE(smmc, smmc);
POLICY_ATTRIBUTE(saim, saim);

static struct attribute *policy_attrs[] = {
	&dev_attr_policy_fcmo.attr, &dev_attr_policy_sube.attr,
	&dev_attr_policy_function.attr, &dev_attr_policy_mode.attr,
	&dev_attr_policy_flags.attr, &dev_attr_policy_gaming.attr,
	&dev_attr_policy_smyh.attr, &dev_attr_policy_smmc.attr,
	&dev_attr_policy_saim.attr, NULL,
};
static const struct attribute_group policy_group = { .attrs = policy_attrs };
static const struct attribute_group *policy_groups[] = {
	&policy_group, &control_group, NULL,
};

static int invoke(struct wmi_device *endpoint, u32 method,
		  const __le32 *payload, u32 *value)
{
	const struct wmi_buffer input = {
		.length = payload ? sizeof(*payload) : 0,
		.data = (void *)payload,
	};
	struct wmi_buffer output = {};
	int ret;

	ret = wmidev_invoke_method(endpoint, 0, method, &input, &output, sizeof(*value));
	if (ret) {
		kfree(output.data);
		return ret;
	}
	if (!output.data || output.length != sizeof(*value)) {
		kfree(output.data);
		return -EIO;
	}
	*value = le32_to_cpup(output.data);
	kfree(output.data);
	return 0;
}

static int power_call(void *context, unsigned int method, const unsigned int *input,
		      unsigned int *output)
{
	struct tb21j8_device *data = context;
	__le32 payload;

	lockdep_assert_held(&data->io_lock);
	if (!data->endpoint[0])
		return -ENODEV;
	if (input) {
		/* No setter path is reachable until qualified bounds are bound. */
		if (!data->power.qualified || !READ_ONCE(enable_control))
			return -EOPNOTSUPP;
		if (method != 8 && method != 10)
			return -EINVAL;
		payload = cpu_to_le32(*input);
	} else if (method != 7 && method != 9) {
		return -EINVAL;
	}
	return invoke(data->endpoint[0], method, input ? &payload : NULL, output);
}

static int power_read(void *context, struct tb21j8_power_sample *sample)
{
	struct tb21j8_device *data = context;
	struct tb21j8_policy after;
	unsigned int ac_after, channel;
	int ret;

	lockdep_assert_held(&data->io_lock);
	memset(sample, 0, sizeof(*sample));
	ret = tb21j8_policy_passive(&sample->policy);
	if (!ret)
		ret = tb21j8_ac_passive(&sample->ac_online);
	for (channel = 0; !ret && channel < 2; channel++)
		ret = tb21j8_power_transport_read(&data->power_transport, channel,
			&sample->limit[channel]);
	if (!ret)
		ret = tb21j8_ac_passive(&ac_after);
	if (!ret)
		ret = tb21j8_policy_passive(&after);
	if (!ret && (ac_after != sample->ac_online ||
		memcmp(&after, &sample->policy, sizeof(after))))
		ret = -EAGAIN;
	return ret;
}

static int power_write(void *context, unsigned int channel, unsigned int value)
{
	struct tb21j8_device *data = context;

	lockdep_assert_held(&data->io_lock);
	return tb21j8_power_transport_write(&data->power_transport, channel, value);
}

static void power_monitor_work(struct work_struct *work)
{
	struct tb21j8_device *data = container_of(to_delayed_work(work),
		struct tb21j8_device, power_monitor);

	mutex_lock(&data->io_lock);
	if (!data->stopping && !data->suspended && data->power.owned) {
		tb21j8_power_observe(&data->power);
		if (data->power.owned)
			mod_delayed_work(control_wq, &data->power_monitor, msecs_to_jiffies(1000));
	}
	mutex_unlock(&data->io_lock);
}

static ssize_t power_request_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	unsigned int values[2];
	char *copy, *cursor, *token;
	int ret;

	if (memchr(buf, '\0', count))
		return -EINVAL;
	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	cursor = strim(copy);
	token = strsep(&cursor, " \t");
	ret = kstrtouint(token, 10, &values[0]);
	if (!ret && cursor)
		ret = kstrtouint(skip_spaces(cursor), 10, &values[1]);
	else
		ret = -EINVAL;
	kfree(copy);
	if (ret || values[0] > 4095 || values[1] > 4095)
		return -EINVAL;
	mutex_lock(&data->io_lock);
	if (data->stopping || data->suspended)
		ret = -EBUSY;
	else if (!READ_ONCE(enable_control))
		ret = -EPERM;
	else if (data->fan.possibly_manual)
		ret = -EBUSY;
	else {
		ret = tb21j8_power_apply(&data->power, 3, values);
		if (!ret && data->power.owned)
			mod_delayed_work(control_wq, &data->power_monitor, msecs_to_jiffies(1000));
	}
	mutex_unlock(&data->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(power_request);

static ssize_t power_reconcile_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	int ret;

	if (!sysfs_streq(buf, "adopt") || memchr(buf, '\0', count))
		return -EINVAL;
	mutex_lock(&data->io_lock);
	ret = data->stopping || data->suspended ? -EBUSY : tb21j8_power_adopt(&data->power);
	mutex_unlock(&data->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(power_reconcile);

#define POWER_VALUE(name, channel) \
static ssize_t name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	struct tb21j8_device *data = dev_get_drvdata(dev); \
	int ret; \
	mutex_lock(&data->io_lock); \
	ret = data->stopping || data->suspended ? -EBUSY : tb21j8_power_observe(&data->power); \
	if (!ret) \
		ret = sysfs_emit(buf, "%u\n", data->power.observed.limit[channel]); \
	mutex_unlock(&data->io_lock); \
	return ret; \
} \
static DEVICE_ATTR_RO(name)
POWER_VALUE(power1_transport, 0);
POWER_VALUE(power2_transport, 1);

#define POWER_STATE(name, member) \
static ssize_t name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	struct tb21j8_device *data = dev_get_drvdata(dev); \
	ssize_t ret; \
	mutex_lock(&data->io_lock); \
	ret = sysfs_emit(buf, "%d\n", data->power.member); \
	mutex_unlock(&data->io_lock); \
	return ret; \
} \
static DEVICE_ATTR_RO(name)
POWER_STATE(power_control_qualified, qualified);
POWER_STATE(power_dirty, dirty);
POWER_STATE(power_owned, owned);
POWER_STATE(power_operation_error, operation_error);
POWER_STATE(power_observation_error, observation_error);

/* io_lock owns the transaction, endpoint lifetime and every firmware call. */
static int fan_write(void *context, unsigned int command, unsigned int *ack)
{
	struct tb21j8_device *data = context;
	__le32 payload = cpu_to_le32(command);

	lockdep_assert_held(&data->io_lock);
	if (!data->endpoint[1])
		return -ENODEV;
	return invoke(data->endpoint[1], 6, &payload, ack);
}

static int telemetry_locked(struct tb21j8_device *data, bool temperature,
			    unsigned int channel, long *value)
{
	__le32 payload = cpu_to_le32(((channel + 1) << 8) | 0x60);
	u32 raw;
	int ret;

	lockdep_assert_held(&data->io_lock);
	if (!data->endpoint[0] || !data->endpoint[1])
		return -ENODEV;
	ret = invoke(data->endpoint[temperature ? 1 : 0],
		temperature ? 5 : (channel ? 5 : 3), temperature ? &payload : NULL, &raw);
	if (ret)
		return ret;
	if (temperature) {
		if (raw > 255 || raw == 1 || raw == 0xfa)
			return -EIO;
		if (!raw)
			return -ENODATA;
		*value = raw * 1000;
	} else {
		if (raw > 25500 || raw % 100)
			return -EIO;
		*value = raw;
	}
	return 0;
}

static int pin_locked(struct tb21j8_device *data)
{
	if (!data->pinned) {
		if (!try_module_get(THIS_MODULE))
			return -ESHUTDOWN;
		data->pinned = true;
	}
	return 0;
}

static void unpin_locked(struct tb21j8_device *data)
{
	if (data->pinned && !data->fan.possibly_manual) {
		data->pinned = false;
		module_put(THIS_MODULE);
	}
}

static int reset_locked(struct tb21j8_device *data)
{
	int ret = -EIO, attempt;

	for (attempt = 0; attempt < 5; attempt++) {
		ret = tb21j8_reset(&data->fan);
		if (!ret)
			break;
		if (attempt < 4)
			msleep(200);
	}
	data->last_error = ret;
	if (!ret) {
		data->override = false;
		data->curve_mode = false;
		data->fan_policy_valid = false;
		data->retry_ms = 0;
		data->session_deadline_ms = 0;
		unpin_locked(data);
	} else if (!data->stopping && !data->suspended) {
		data->retry_ms = data->retry_ms ? min(data->retry_ms * 2, 60000U) : 5000;
		mod_delayed_work(control_wq, &data->monitor,
			msecs_to_jiffies(data->retry_ms));
	}
	return ret;
}

static bool expire_session_locked(struct tb21j8_device *data)
{
	if (!data->session_deadline_ms ||
	    ktime_to_ms(ktime_get_boottime()) < data->session_deadline_ms)
		return false;
	reset_locked(data);
	return true;
}

static int sample_locked(struct tb21j8_device *data,
			 struct tb21j8_observation *sample)
{
	long cpu, gpu, rpm[2];
	unsigned int i;
	int ret;
	u64 started = ktime_to_ms(ktime_get_boottime());

	memset(sample, 0, sizeof(*sample));
	ret = telemetry_locked(data, true, 0, &cpu);
	if (!ret)
		ret = telemetry_locked(data, true, 1, &gpu);
	for (i = 0; !ret && i < 2; i++)
		ret = telemetry_locked(data, false, i, &rpm[i]);
	if (ret)
		return ret;
	sample->valid = 1;
	sample->cpu_mc = cpu;
	sample->gpu_mc = gpu;
	sample->age_ms = min_t(u64, ktime_to_ms(ktime_get_boottime()) - started, UINT_MAX);
	/* Allow ten seconds for a newly commanded fan to start or settle. */
	if (data->fan.applied_valid)
		for (i = 0; i < 2; i++)
			if (data->fan.applied[i] &&
			    ktime_to_ms(ktime_get_boottime()) - data->started_ms[i] >= 10000 &&
			    rpm[i] < data->fan.applied[i] / 2)
				sample->fan_fault = 1;
	return 0;
}

static const struct tb21j8_limits limits = {
	.cpu_max_mc = 90000, .gpu_max_mc = 80000, .stale_ms = 1000,
};

static int session_policy_locked(struct tb21j8_device *data, bool establish)
{
	struct tb21j8_policy observed;
	int ret;

	lockdep_assert_held(&data->io_lock);
	ret = tb21j8_policy_passive(&observed);
	if (ret)
		return ret;
	if (establish) {
		data->fan_policy = observed;
		data->fan_policy_valid = true;
		return 0;
	}
	if (!data->fan_policy_valid ||
	    memcmp(&observed, &data->fan_policy, sizeof(observed)))
		return -EUCLEAN;
	return 0;
}

static int set_targets_locked(struct tb21j8_device *data, unsigned int first,
			      unsigned int second)
{
	unsigned int target[2] = { first, second }, i;
	unsigned int previous[2] = { data->fan.applied[0], data->fan.applied[1] };
	bool valid = data->fan.applied_valid;
	u64 now = ktime_to_ms(ktime_get_boottime());
	int ret;

	ret = tb21j8_set_pair(&data->fan, first, second);
	if (ret) {
		if (!data->fan.possibly_manual && data->fan.mode == TB21J8_AUTOMATIC) {
			data->override = false;
			data->curve_mode = false;
			data->fan_policy_valid = false;
			data->retry_ms = 0;
			data->session_deadline_ms = 0;
			unpin_locked(data);
		}
		return ret;
	}
	/* An existing settling window cannot be extended by target changes. */
	for (i = 0; i < 2; i++)
		if (target[i] && (!valid ||
		    (data->fan.applied[i] > previous[i] &&
		     now - data->started_ms[i] >= 10000)))
			data->started_ms[i] = now;
	return 0;
}

static int curve_targets_locked(struct tb21j8_device *data)
{
	unsigned int i, target[2];
	long temperature;
	int ret;

	for (i = 0; i < 2; i++) {
		if (!data->curve[i].count)
			return -ENODATA;
		ret = telemetry_locked(data, true, data->curve[i].source, &temperature);
		if (ret)
			return ret;
		ret = tb21j8_curve_step(data->curve[i].points, data->curve[i].count,
			temperature, data->curve[i].hysteresis, data->curve[i].rise_ms,
			data->curve[i].fall_ms, ktime_to_ms(ktime_get_boottime()),
			&data->curve[i].runtime);
		if (ret < 0)
			return ret;
		target[i] = ret;
	}
	data->desired[0] = target[0];
	data->desired[1] = target[1];
	return 0;
}

static int apply_locked(struct tb21j8_device *data)
{
	struct tb21j8_observation sample;
	unsigned int first, second;
	bool override;
	int ret, decision;

	if (!READ_ONCE(enable_control))
		return -EPERM;
	if (data->stopping || data->suspended)
		return -EBUSY;
	ret = session_policy_locked(data, !data->fan.possibly_manual);
	if (ret) {
		if (data->fan.possibly_manual)
			reset_locked(data);
		return ret;
	}
	if (data->curve_mode) {
		ret = curve_targets_locked(data);
		if (ret) {
			if (data->fan.possibly_manual)
				reset_locked(data);
			return ret;
		}
	}
	ret = sample_locked(data, &sample);
	decision = ret ? TB21J8_RECOVER : tb21j8_supervise(&limits, &sample);
	if (decision == TB21J8_RECOVER) {
		if (data->fan.possibly_manual)
			reset_locked(data);
		return ret ? ret : -EIO;
	}
	override = decision == TB21J8_MAXIMUM;
	first = override ? TB21J8_MAX_RPM : data->desired[0];
	second = override ? TB21J8_MAX_RPM : data->desired[1];
	ret = pin_locked(data);
	if (ret)
		return ret;
	ret = set_targets_locked(data, first, second);
	data->last_error = ret;
	if (ret) {
		if (data->fan.possibly_manual)
			reset_locked(data);
		else {
			/* The transaction may already have acknowledged automatic recovery. */
			if (data->fan.mode == TB21J8_AUTOMATIC)
				data->session_deadline_ms = 0;
			unpin_locked(data);
		}
	} else {
		data->override = override;
		mod_delayed_work(control_wq, &data->monitor, msecs_to_jiffies(250));
	}
	return ret;
}

static void monitor_work(struct work_struct *work)
{
	struct tb21j8_device *data = container_of(to_delayed_work(work),
		struct tb21j8_device, monitor);
	struct tb21j8_observation sample;
	int ret, decision;

	mutex_lock(&data->io_lock);
	if (data->stopping || data->suspended)
		goto out;
	if (expire_session_locked(data))
		goto out;
	if (data->fan.mode == TB21J8_FAULT) {
		reset_locked(data);
		goto out;
	}
	if (data->fan.mode != TB21J8_MANUAL)
		goto out;
	ret = session_policy_locked(data, false);
	if (ret) {
		reset_locked(data);
		goto out;
	}
	ret = sample_locked(data, &sample);
	decision = ret ? TB21J8_RECOVER : tb21j8_supervise(&limits, &sample);
	if (decision == TB21J8_RECOVER) {
		reset_locked(data);
		goto out;
	}
	/* A maximum override latches until the user submits another request. */
	if (decision == TB21J8_MAXIMUM && !data->override) {
		data->override = true;
		ret = set_targets_locked(data, TB21J8_MAX_RPM, TB21J8_MAX_RPM);
		data->last_error = ret;
		if (ret) {
			if (data->fan.possibly_manual)
				reset_locked(data);
			goto out;
		}
	}
	if (data->curve_mode && !data->override) {
		unsigned int payload;
		int first, second;

		ret = curve_targets_locked(data);
		if (ret) {
			reset_locked(data);
			goto out;
		}
		first = tb21j8_target(0, data->desired[0], &payload);
		second = tb21j8_target(1, data->desired[1], &payload);
		if (first < 0 || second < 0) {
			reset_locked(data);
			goto out;
		}
		if (data->fan.applied[0] != first || data->fan.applied[1] != second) {
			ret = set_targets_locked(data, data->desired[0], data->desired[1]);
			data->last_error = ret;
			if (ret) {
				if (data->fan.possibly_manual)
					reset_locked(data);
				goto out;
			}
		}
	}
	mod_delayed_work(control_wq, &data->monitor, msecs_to_jiffies(250));
out:
	mutex_unlock(&data->io_lock);
}

static umode_t visible(const void *data, enum hwmon_sensor_types type,
		       u32 attr, int channel)
{
	if (channel >= 0 && ((type == hwmon_fan && attr == hwmon_fan_input && channel < 2) ||
	    (type == hwmon_temp && attr == hwmon_temp_input && channel < 7)))
		return 0444;
	if (channel >= 0 && channel < 2 &&
	    ((type == hwmon_fan && attr == hwmon_fan_target) ||
	     (type == hwmon_pwm && (attr == hwmon_pwm_input || attr == hwmon_pwm_enable))))
		return 0644;
	return 0;
}

static int read_sensor(struct device *dev, enum hwmon_sensor_types type,
		       u32 attr, int channel, long *value)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	int ret = -EOPNOTSUPP;

	mutex_lock(&data->io_lock);
	if (!data->endpoint[0] || !data->endpoint[1]) {
		ret = -ENODEV;
		goto out;
	}
	if (data->stopping || data->suspended) {
		ret = -EBUSY;
		goto out;
	}
	if (type == hwmon_fan && attr == hwmon_fan_input && channel >= 0 && channel < 2) {
		ret = telemetry_locked(data, false, channel, value);
	} else if (type == hwmon_temp && attr == hwmon_temp_input && channel >= 0 && channel < 7) {
		ret = telemetry_locked(data, true, channel, value);
	} else if (channel >= 0 && channel < 2) {
		ret = 0;
		if (type == hwmon_fan && attr == hwmon_fan_target)
			*value = data->desired[channel];
		else if (type == hwmon_pwm && attr == hwmon_pwm_input)
			*value = tb21j8_rpm_pwm(data->desired[channel]);
		else if (type == hwmon_pwm && attr == hwmon_pwm_enable) {
			if (data->fan.mode == TB21J8_UNKNOWN || data->fan.mode == TB21J8_FAULT)
				ret = -ENODATA;
			else
				*value = data->fan.mode == TB21J8_AUTOMATIC ? 2 : 1;
		} else
			ret = -EOPNOTSUPP;
	}
out:
	mutex_unlock(&data->io_lock);
	return ret;
}

static int write_sensor(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long value)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	int ret = -EINVAL;

	if (channel < 0 || channel > 1 || value < 0)
		return -EINVAL;
	mutex_lock(&data->io_lock);
	if (data->stopping || data->suspended) {
		ret = -EBUSY;
		goto out;
	}
	if (type == hwmon_pwm && attr == hwmon_pwm_enable && value == 2) {
		ret = reset_locked(data);
		goto out;
	}
	if (!READ_ONCE(enable_control)) {
		ret = -EPERM;
		goto out;
	}
	if (type == hwmon_fan && attr == hwmon_fan_target && value <= TB21J8_MAX_RPM)
		data->desired[channel] = value;
	else if (type == hwmon_pwm && attr == hwmon_pwm_input && value <= 255)
		data->desired[channel] = tb21j8_pwm_target(value);
	else if (type == hwmon_pwm && attr == hwmon_pwm_enable && value <= 1) {
		if (!value)
			data->desired[0] = data->desired[1] = TB21J8_MAX_RPM;
	} else
		goto out;
	data->curve_mode = false;
	ret = apply_locked(data);
	if (!ret)
		data->session_deadline_ms = 0;
out:
	mutex_unlock(&data->io_lock);
	return ret;
}

static ssize_t fan_control_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	const char *state;
	ssize_t ret;

	mutex_lock(&data->io_lock);
	switch (data->fan.mode) {
	case TB21J8_AUTOMATIC: state = "automatic"; break;
	case TB21J8_MANUAL: state = data->curve_mode ? "curve" : "manual"; break;
	case TB21J8_FAULT: state = "fault"; break;
	default: state = "unknown"; break;
	}
	ret = sysfs_emit(buf, "%s\n", state);
	mutex_unlock(&data->io_lock);
	return ret;
}

static ssize_t fan_control_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	int ret = -EINVAL;
	unsigned int seconds = 0;

	if (!count || memchr(buf, '\0', count))
		return -EINVAL;
	mutex_lock(&data->io_lock);
	if (data->stopping || data->suspended) {
		ret = -EBUSY;
		goto out;
	}
	if (sysfs_streq(buf, "automatic")) {
		ret = reset_locked(data);
		goto out;
	}
	if (!READ_ONCE(enable_control)) {
		ret = -EPERM;
		goto out;
	}
	if (!strncmp(buf, "timed ", 6)) {
		if (kstrtouint(buf + 6, 10, &seconds) || !seconds || seconds > 86400)
			goto out;
		data->curve_mode = false;
	} else if (sysfs_streq(buf, "manual"))
		data->curve_mode = false;
	else if (sysfs_streq(buf, "curve")) {
		if (!data->curve[0].count || !data->curve[1].count) {
			ret = -ENODATA;
			goto out;
		}
		data->curve_mode = true;
		memset(&data->curve[0].runtime, 0, sizeof(data->curve[0].runtime));
		memset(&data->curve[1].runtime, 0, sizeof(data->curve[1].runtime));
	} else
		goto out;
	ret = apply_locked(data);
	if (!ret)
		data->session_deadline_ms = seconds ? ktime_to_ms(ktime_get_boottime()) +
			(u64)seconds * 1000 : 0;
	if (ret && !data->fan.possibly_manual)
		data->curve_mode = false;
out:
	mutex_unlock(&data->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(fan_control);

static ssize_t fan_targets_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	ssize_t ret;

	mutex_lock(&data->io_lock);
	ret = sysfs_emit(buf, "%u %u\n", data->desired[0], data->desired[1]);
	mutex_unlock(&data->io_lock);
	return ret;
}

static ssize_t fan_targets_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	unsigned int first, second;
	char *copy, *cursor, *token;
	int ret;

	if (!count || memchr(buf, '\0', count))
		return -EINVAL;
	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	cursor = strim(copy);
	token = strsep(&cursor, " \t");
	ret = kstrtouint(token, 10, &first);
	if (!ret && cursor)
		ret = kstrtouint(skip_spaces(cursor), 10, &second);
	else
		ret = -EINVAL;
	kfree(copy);
	if (ret || first > TB21J8_MAX_RPM || second > TB21J8_MAX_RPM)
		return -EINVAL;
	mutex_lock(&data->io_lock);
	if (!READ_ONCE(enable_control))
		ret = -EPERM;
	else if (data->stopping || data->suspended)
		ret = -EBUSY;
	else {
		data->desired[0] = first;
		data->desired[1] = second;
		data->curve_mode = false;
		ret = apply_locked(data);
		if (!ret)
			data->session_deadline_ms = 0;
	}
	mutex_unlock(&data->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(fan_targets);

#define CONTROL_RO(name, expression) \
static ssize_t name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	struct tb21j8_device *data = dev_get_drvdata(dev); \
	ssize_t ret; \
	mutex_lock(&data->io_lock); \
	ret = sysfs_emit(buf, "%d\n", (int)(expression)); \
	mutex_unlock(&data->io_lock); \
	return ret; \
} \
static DEVICE_ATTR_RO(name)

static ssize_t fan_control_enabled_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	ssize_t ret;

	mutex_lock(&data->io_lock);
	ret = sysfs_emit(buf, "%d\n", (int)READ_ONCE(enable_control));
	mutex_unlock(&data->io_lock);
	return ret;
}

static ssize_t fan_control_enabled_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	bool enabled;
	int ret = 0;

	if (!count || memchr(buf, '\0', count))
		return -EINVAL;
	if (sysfs_streq(buf, "1") || sysfs_streq(buf, "true") ||
	    sysfs_streq(buf, "Y") || sysfs_streq(buf, "y"))
		enabled = true;
	else if (sysfs_streq(buf, "0") || sysfs_streq(buf, "false") ||
		 sysfs_streq(buf, "N") || sysfs_streq(buf, "n"))
		enabled = false;
	else
		return -EINVAL;
	mutex_lock(&data->io_lock);
	if (data->stopping || data->suspended) {
		ret = -EBUSY;
		goto out;
	}
	WRITE_ONCE(enable_control, enabled);
	if (!enabled && data->fan.possibly_manual)
		ret = reset_locked(data);
out:
	mutex_unlock(&data->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(fan_control_enabled);

CONTROL_RO(fan_safety_override, data->override);
CONTROL_RO(fan_possibly_manual, data->fan.possibly_manual);
CONTROL_RO(fan_last_error, data->last_error);
CONTROL_RO(fan_recovery_error, data->fan.recovery_error);
CONTROL_RO(fan1_applied, data->fan.applied_valid ? data->fan.applied[0] : -1);
CONTROL_RO(fan2_applied, data->fan.applied_valid ? data->fan.applied[1] : -1);

static ssize_t fan_session_remaining_ms_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	u64 now, remaining;
	ssize_t ret;

	mutex_lock(&data->io_lock);
	now = ktime_to_ms(ktime_get_boottime());
	remaining = data->session_deadline_ms > now ? data->session_deadline_ms - now : 0;
	ret = sysfs_emit(buf, "%llu\n", remaining);
	mutex_unlock(&data->io_lock);
	return ret;
}
static DEVICE_ATTR_RO(fan_session_remaining_ms);

/* Atomic per-channel configuration; active curves must be stopped first. */
static ssize_t curve_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	unsigned int channel = !strcmp(attr->attr.name, "fan2_curve"), i;
	ssize_t len;

	mutex_lock(&data->io_lock);
	len = sysfs_emit(buf, "%u %u %u %u", data->curve[channel].source + 1,
		data->curve[channel].hysteresis, data->curve[channel].rise_ms,
		data->curve[channel].fall_ms);
	for (i = 0; i < data->curve[channel].count; i++)
		len += sysfs_emit_at(buf, len, " %d:%u",
			data->curve[channel].points[i].temperature_mc,
			data->curve[channel].points[i].rpm);
	len += sysfs_emit_at(buf, len, "\n");
	mutex_unlock(&data->io_lock);
	return len;
}

static char *next_token(char **cursor)
{
	char *token;

	while ((token = strsep(cursor, " \t\n")))
		if (*token)
			return token;
	return NULL;
}

static int parse_curve(char *cursor, struct tb21j8_curve_config *curve)
{
	unsigned int config[4], n = 0, i;
	char *token, *rpm;
	int ret;

	memset(curve, 0, sizeof(*curve));
	for (i = 0; i < ARRAY_SIZE(config); i++) {
		token = next_token(&cursor);
		if (!token || kstrtouint(token, 10, &config[i]))
			return -EINVAL;
	}
	if (config[0] < 1 || config[0] > 7 || config[1] > 20000 ||
	    config[2] > 60000 || config[3] > 60000)
		return -EINVAL;
	while ((token = next_token(&cursor))) {
		rpm = strchr(token, ':');
		if (n == TB21J8_MAX_POINTS || !rpm)
			return -EINVAL;
		*rpm++ = '\0';
		if (kstrtoint(token, 10, &curve->points[n].temperature_mc) ||
		    kstrtouint(rpm, 10, &curve->points[n].rpm))
			return -EINVAL;
		n++;
	}
	ret = tb21j8_curve_validate(curve->points, n);
	if (ret)
		return ret;
	curve->count = n;
	curve->source = config[0] - 1;
	curve->hysteresis = config[1];
	curve->rise_ms = config[2];
	curve->fall_ms = config[3];
	return 0;
}

static ssize_t curve_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	struct tb21j8_curve_config curve;
	unsigned int channel = !strcmp(attr->attr.name, "fan2_curve");
	char *copy;
	int ret;

	if (memchr(buf, '\0', count))
		return -EINVAL;
	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	ret = parse_curve(copy, &curve);
	kfree(copy);
	if (ret)
		return ret;
	mutex_lock(&data->io_lock);
	if (data->stopping || data->suspended || data->curve_mode)
		ret = -EBUSY;
	else {
		data->curve[channel] = curve;
		data->curve_generation++;
	}
	mutex_unlock(&data->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR(fan1_curve, 0644, curve_show, curve_store);
static DEVICE_ATTR(fan2_curve, 0644, curve_show, curve_store);

static ssize_t fan_curves_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	struct tb21j8_curve_config curves[2];
	char *copy, *second;
	int ret = -EINVAL;

	if (memchr(buf, '\0', count))
		return -EINVAL;
	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	second = strchr(copy, '|');
	if (!second || strchr(second + 1, '|'))
		goto out;
	*second++ = '\0';
	ret = parse_curve(copy, &curves[0]);
	if (!ret)
		ret = parse_curve(second, &curves[1]);
	if (ret)
		goto out;
	mutex_lock(&data->io_lock);
	if (data->stopping || data->suspended || data->curve_mode)
		ret = -EBUSY;
	else {
		memcpy(data->curve, curves, sizeof(curves));
		data->curve_generation++;
	}
	mutex_unlock(&data->io_lock);
out:
	kfree(copy);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(fan_curves);

static ssize_t fan_curve_generation_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	ssize_t ret;

	mutex_lock(&data->io_lock);
	ret = sysfs_emit(buf, "%llu\n", data->curve_generation);
	mutex_unlock(&data->io_lock);
	return ret;
}
static DEVICE_ATTR_RO(fan_curve_generation);

static ssize_t policy_request_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	struct tb21j8_profile_request request = {
		.base = TB21J8_REQUEST_BASE_KEEP, .intelligent = -1, .sube = -1,
	};
	char *copy, *cursor, *token, *value;
	unsigned int seen = 0;
	int ret = -EINVAL, parsed, key;
	static const char * const keys[] = {
		"base", "vstp", "vapm", "vaqm", "viep", "vibs", "gaming", "intelligent", "sube", "recover",
	};
	static const char * const profiles[] = {
		"low-power", "quiet", "balanced", "balanced-performance", "performance",
	};

	if (!count || memchr(buf, '\0', count))
		return -EINVAL;
	if (!READ_ONCE(enable_control))
		return -EPERM;
	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	cursor = copy;
	while ((token = next_token(&cursor))) {
		value = strchr(token, '=');
		if (!value)
			goto out;
		*value++ = '\0';
		key = match_string(keys, ARRAY_SIZE(keys), token);
		if (key < 0 || (seen & BIT(key)))
			goto out;
		seen |= BIT(key);
		if (!key) {
			parsed = match_string(profiles, ARRAY_SIZE(profiles), value);
			if (parsed < 0)
				goto out;
			request.base = parsed;
			continue;
		}
		if (kstrtoint(value, 10, &parsed) || parsed < 0 || parsed > (key == 7 ? 2 : 1))
			goto out;
		switch (key) {
		case 1: request.vstp = parsed ? TB21J8_REQUEST_ON : TB21J8_REQUEST_OFF; break;
		case 2: request.vapm = parsed ? TB21J8_REQUEST_ON : TB21J8_REQUEST_OFF; break;
		case 3: request.vaqm = parsed ? TB21J8_REQUEST_ON : TB21J8_REQUEST_OFF; break;
		case 4: request.viep = parsed ? TB21J8_REQUEST_ON : TB21J8_REQUEST_OFF; break;
		case 5: request.vibs = parsed ? TB21J8_REQUEST_ON : TB21J8_REQUEST_OFF; break;
		case 6: request.gaming = parsed ? TB21J8_REQUEST_ON : TB21J8_REQUEST_OFF; break;
		case 7: request.intelligent = parsed; break;
		case 8: request.sube = parsed; break;
		case 9: request.recover = parsed; break;
		}
	}
	if (!seen || ((seen & BIT(9)) && (seen != BIT(9) || !request.recover)))
		goto out;
	/* Never hold io_lock across the bridge: its owner lock comes first. */
	ret = tb21j8_policy_execute(data->vpc, &data->policy_control, &request, false);
out:
	kfree(copy);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(policy_request);

static ssize_t policy_reconcile_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct tb21j8_device *data = dev_get_drvdata(dev);
	int ret;

	if (!count || memchr(buf, '\0', count) || !sysfs_streq(buf, "adopt"))
		return -EINVAL;
	ret = tb21j8_policy_execute(data->vpc, &data->policy_control, NULL, true);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(policy_reconcile);

#define POLICY_CONTROL_RO(name, member) \
static ssize_t name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	struct tb21j8_device *data = dev_get_drvdata(dev); \
	ssize_t ret; \
	mutex_lock(&data->policy_control.lock); \
	ret = sysfs_emit(buf, "%d\n", data->policy_control.transaction.member); \
	mutex_unlock(&data->policy_control.lock); \
	return ret; \
} \
static DEVICE_ATTR_RO(name)
POLICY_CONTROL_RO(policy_dirty, dirty);
POLICY_CONTROL_RO(policy_operation_error, operation_error);
POLICY_CONTROL_RO(policy_recovery_error, recovery_error);

static struct attribute *control_attrs[] = {
	&dev_attr_fan_session_remaining_ms.attr,
	&dev_attr_power1_transport.attr, &dev_attr_power2_transport.attr,
	&dev_attr_power_request.attr, &dev_attr_power_reconcile.attr,
	&dev_attr_power_control_qualified.attr, &dev_attr_power_dirty.attr,
	&dev_attr_power_owned.attr, &dev_attr_power_operation_error.attr,
	&dev_attr_power_observation_error.attr,
	&dev_attr_policy_request.attr, &dev_attr_policy_reconcile.attr,
	&dev_attr_policy_dirty.attr, &dev_attr_policy_operation_error.attr,
	&dev_attr_policy_recovery_error.attr,
	&dev_attr_fan_control.attr, &dev_attr_fan_targets.attr,
	&dev_attr_fan_control_enabled.attr, &dev_attr_fan_safety_override.attr,
	&dev_attr_fan_possibly_manual.attr, &dev_attr_fan_last_error.attr,
	&dev_attr_fan_recovery_error.attr, &dev_attr_fan1_applied.attr,
	&dev_attr_fan2_applied.attr, &dev_attr_fan1_curve.attr, &dev_attr_fan2_curve.attr,
	&dev_attr_fan_curves.attr, &dev_attr_fan_curve_generation.attr,
	NULL,
};
static const struct attribute_group control_group = { .attrs = control_attrs };

static const struct hwmon_ops sensor_ops = {
	.is_visible = visible, .read = read_sensor, .write = write_sensor,
};
static const struct hwmon_channel_info * const sensor_info[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_TARGET, HWMON_F_INPUT | HWMON_F_TARGET),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT, HWMON_T_INPUT, HWMON_T_INPUT,
		HWMON_T_INPUT, HWMON_T_INPUT, HWMON_T_INPUT, HWMON_T_INPUT),
	NULL,
};
static const struct hwmon_chip_info chip = { .ops = &sensor_ops, .info = sensor_info };

static int provider_get(acpi_handle vpc, void *context,
			enum platform_profile_option *effective)
{
	struct tb21j8_device *data = context;

	return tb21j8_policy_provider_get(vpc, &data->policy_control, effective);
}

static int provider_set(acpi_handle vpc, void *context,
			enum platform_profile_option requested,
			enum platform_profile_option *effective)
{
	struct tb21j8_device *data = context;

	if (!READ_ONCE(enable_control))
		return -EPERM;
	return tb21j8_policy_provider_set(vpc, &data->policy_control, requested, effective);
}

static const struct ideapad_tb21j8_profile_ops provider_ops = {
	.get = provider_get, .set = provider_set,
};

static int attach(struct wmi_device *wdev, const void *context)
{
	unsigned long slot = (unsigned long)context;
	struct tb21j8_device *data = NULL, *item;
	acpi_handle vpc;
	int ret = 0;

	if (wmidev_instance_count(wdev) != 1 || !wdev->dev.parent)
		return -ENODEV;
	ret = resolve_vpc(wdev->dev.parent, &vpc);
	if (ret)
		return ret;
	mutex_lock(&registry_lock);
	list_for_each_entry(item, &devices, entry) {
		if (item->parent == wdev->dev.parent) {
			data = item;
			break;
		}
	}
	if (!data) {
		data = kzalloc(sizeof(*data), GFP_KERNEL);
		if (!data) {
			ret = -ENOMEM;
			goto out;
		}
		mutex_init(&data->io_lock);
		tb21j8_policy_control_init(&data->policy_control);
		data->policy_control.io_lock = &data->io_lock;
		data->stopping = true;
		data->policy_control.blocked = true;
		INIT_DELAYED_WORK(&data->monitor, monitor_work);
		INIT_DELAYED_WORK(&data->power_monitor, power_monitor_work);
		data->power.read = power_read;
		data->power.write = power_write;
		data->power.context = data;
		/* Qualified on 21J8 / LNVNB161216 / LRCN52WW / EC 1.46 (2026-11-27):
		 * 120 cross-context read samples + bounded AC setter/hold/restore proof.
		 */
		data->power.qualified = 1;
		data->power.minimum[0] = TB21J8_POWER_CPL1_MIN;
		data->power.maximum[0] = TB21J8_POWER_CPL1_MAX;
		data->power.minimum[1] = TB21J8_POWER_CPL2_MIN;
		data->power.maximum[1] = TB21J8_POWER_CPL2_MAX;
		data->power_transport.call = power_call;
		data->power_transport.context = data;
		data->fan.write = fan_write;
		data->fan.context = data;
		data->fan.mode = TB21J8_UNKNOWN;
		data->desired[0] = data->desired[1] = TB21J8_MAX_RPM;
		data->vpc = vpc;
		data->parent = get_device(wdev->dev.parent);
		list_add(&data->entry, &devices);
	}
	mutex_lock(&data->io_lock);
	if (data->endpoint[slot]) {
		ret = -EBUSY;
		goto unlock;
	}
	data->endpoint[slot] = wdev;
	get_device(&wdev->dev);
	mutex_unlock(&data->io_lock);
	if (data->endpoint[0] && data->endpoint[1]) {
		ret = ideapad_tb21j8_profile_bind(data->vpc, &provider_ops, data, THIS_MODULE);
		if (ret) {
			if (ret == -ENODEV)
				ret = -EPROBE_DEFER;
			goto rollback;
		}
		data->profile_bound = true;
		data->hwmon = hwmon_device_register_with_info(&data->endpoint[0]->dev,
			"thinkbook_21j8", data, &chip, policy_groups);
		if (IS_ERR(data->hwmon)) {
			ret = PTR_ERR(data->hwmon);
			data->hwmon = NULL;
			ideapad_tb21j8_profile_unbind(data->vpc, data);
			data->profile_bound = false;
			goto rollback;
		}
		/* Attributes can be visible before registration returns: open only now. */
		mutex_lock(&data->io_lock);
		mutex_lock(&data->policy_control.lock);
		data->stopping = false;
		data->policy_control.blocked = data->stopping || data->suspended;
		mutex_unlock(&data->policy_control.lock);
		mutex_unlock(&data->io_lock);
		tb21j8_policy_refresh(data->vpc, &data->policy_control);
	}
	if (!ret)
		dev_set_drvdata(&wdev->dev, data);
	goto check_empty;
rollback:
	mutex_lock(&data->io_lock);
	data->endpoint[slot] = NULL;
	put_device(&wdev->dev);
unlock:
	mutex_unlock(&data->io_lock);
check_empty:
	if (ret && !data->endpoint[0] && !data->endpoint[1]) {
		list_del(&data->entry);
		put_device(data->parent);
		kfree(data);
	}
out:
	mutex_unlock(&registry_lock);
	return ret;
}

static void detach(struct wmi_device *wdev)
{
	struct tb21j8_device *data = dev_get_drvdata(&wdev->dev);
	struct device *hwmon;
	unsigned int slot;

	mutex_lock(&registry_lock);
	/* Drain delegated callbacks before taking locks they may need. */
	if (data->profile_bound) {
		ideapad_tb21j8_profile_unbind(data->vpc, data);
		data->profile_bound = false;
	}
	mutex_lock(&data->io_lock);
	data->stopping = true;
	tb21j8_power_invalidate(&data->power, -ENODEV);
	mutex_lock(&data->policy_control.lock);
	data->policy_control.blocked = true;
	mutex_unlock(&data->policy_control.lock);
	if (data->fan.possibly_manual && reset_locked(data))
		dev_crit(&wdev->dev, "Endpoint removal with unacknowledged fan reset\n");
	hwmon = data->hwmon;
	data->hwmon = NULL;
	for (slot = 0; slot < 2; slot++)
		if (data->endpoint[slot] == wdev)
			data->endpoint[slot] = NULL;
	mutex_unlock(&data->io_lock);
	/* Unregister drains active sysfs readers without holding their I/O lock. */
	cancel_delayed_work_sync(&data->monitor);
	cancel_delayed_work_sync(&data->power_monitor);
	if (hwmon)
		hwmon_device_unregister(hwmon);
	put_device(&wdev->dev);
	dev_set_drvdata(&wdev->dev, NULL);
	if (!data->endpoint[0] && !data->endpoint[1]) {
		list_del(&data->entry);
		put_device(data->parent);
		kfree(data);
	}
	mutex_unlock(&registry_lock);
}

static const struct wmi_device_id ids[] = {
	{ THERMAL_GUID, (void *)0 },
	{ MBV_GUID, (void *)1 },
	{}
};
MODULE_DEVICE_TABLE(wmi, ids);
static struct wmi_driver driver = {
	.driver = { .name = "thinkbook-21j8", .suppress_bind_attrs = true },
	.id_table = ids,
	.probe = attach,
	.remove = detach,
};

static int lifecycle(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct tb21j8_device *data;
	bool resume = event == PM_POST_SUSPEND || event == PM_POST_HIBERNATION ||
		event == PM_POST_RESTORE;
	int result = NOTIFY_OK;

	if (!resume && event != PM_SUSPEND_PREPARE && event != PM_HIBERNATION_PREPARE &&
	    event != PM_RESTORE_PREPARE)
		return NOTIFY_DONE;
	mutex_lock(&registry_lock);
	list_for_each_entry(data, &devices, entry) {
		bool refresh = false;

		mutex_lock(&data->io_lock);
		data->suspended = !resume;
		if (!resume)
			tb21j8_power_invalidate(&data->power, -EHOSTDOWN);
		mutex_lock(&data->policy_control.lock);
		data->policy_control.blocked = data->stopping || data->suspended;
		mutex_unlock(&data->policy_control.lock);
		if (!resume && data->fan.possibly_manual && reset_locked(data))
			result = NOTIFY_BAD;
		if (resume && data->fan.mode == TB21J8_FAULT)
			mod_delayed_work(control_wq, &data->monitor, 0);
		refresh = resume && data->profile_bound && !data->stopping;
		mutex_unlock(&data->io_lock);
		if (refresh)
			tb21j8_policy_refresh(data->vpc, &data->policy_control);
		if (!resume) {
			cancel_delayed_work_sync(&data->monitor);
			cancel_delayed_work_sync(&data->power_monitor);
		}
	}
	/* An aborted prepare must not leave supervision disabled. */
	if (result == NOTIFY_BAD)
		list_for_each_entry(data, &devices, entry) {
			mutex_lock(&data->io_lock);
			data->suspended = false;
			mutex_lock(&data->policy_control.lock);
			data->policy_control.blocked = data->stopping || data->suspended;
			mutex_unlock(&data->policy_control.lock);
			if (data->fan.mode == TB21J8_FAULT)
				mod_delayed_work(control_wq, &data->monitor, msecs_to_jiffies(5000));
			mutex_unlock(&data->io_lock);
		}
	mutex_unlock(&registry_lock);
	return result;
}

static int shutdown_notify(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct tb21j8_device *data;

	mutex_lock(&registry_lock);
	list_for_each_entry(data, &devices, entry) {
		mutex_lock(&data->io_lock);
		data->suspended = true;
		tb21j8_power_invalidate(&data->power, -ESHUTDOWN);
		mutex_lock(&data->policy_control.lock);
		data->policy_control.blocked = true;
		mutex_unlock(&data->policy_control.lock);
		if (data->fan.possibly_manual && reset_locked(data))
			dev_crit(data->parent, "Shutdown fan reset failed\n");
		mutex_unlock(&data->io_lock);
		cancel_delayed_work_sync(&data->monitor);
		cancel_delayed_work_sync(&data->power_monitor);
	}
	mutex_unlock(&registry_lock);
	return NOTIFY_DONE;
}

static struct notifier_block pm_notifier = { .notifier_call = lifecycle };
static struct notifier_block reboot_notifier = { .notifier_call = shutdown_notify };

static int __init tb21j8_init(void)
{
	int ret;

	if (!dmi_match(DMI_SYS_VENDOR, "LENOVO") ||
	    !dmi_match(DMI_PRODUCT_NAME, "21J8") ||
	    !dmi_match(DMI_BOARD_NAME, "LNVNB161216") ||
	    !dmi_match(DMI_BIOS_VERSION, "LRCN52WW") ||
	    !dmi_match(DMI_EC_FIRMWARE_RELEASE, "1.46"))
		return -ENODEV;
	control_wq = alloc_workqueue("tb21j8-control", WQ_HIGHPRI | WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!control_wq)
		return -ENOMEM;
	ret = register_pm_notifier(&pm_notifier);
	if (ret)
		goto queue;
	ret = register_reboot_notifier(&reboot_notifier);
	if (ret)
		goto pm;
	ret = wmi_driver_register(&driver);
	if (!ret)
		return 0;
	unregister_reboot_notifier(&reboot_notifier);
pm:
	unregister_pm_notifier(&pm_notifier);
queue:
	destroy_workqueue(control_wq);
	return ret;
}

static void __exit tb21j8_exit(void)
{
	unregister_reboot_notifier(&reboot_notifier);
	unregister_pm_notifier(&pm_notifier);
	wmi_driver_unregister(&driver);
	destroy_workqueue(control_wq);
}
module_init(tb21j8_init);
module_exit(tb21j8_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lenovo ThinkBook 21J8 integrated thermal, policy, and power controller");
