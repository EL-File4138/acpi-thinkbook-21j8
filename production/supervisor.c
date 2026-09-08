/* SPDX-License-Identifier: GPL-2.0-only */
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif
#include "supervisor.h"

int tb21j8_pwm_target(unsigned int pwm)
{
	unsigned int payload;

	if (pwm > 255)
		return -EINVAL;
	return tb21j8_target(0, (pwm * TB21J8_MAX_RPM + 254) / 255, &payload);
}

int tb21j8_rpm_pwm(unsigned int rpm)
{
	if (rpm > TB21J8_MAX_RPM)
		return -EINVAL;
	return (int)((rpm * 255 + TB21J8_MAX_RPM - 1) / TB21J8_MAX_RPM);
}

int tb21j8_supervise(const struct tb21j8_limits *limits,
		     const struct tb21j8_observation *sample)
{
	if (!limits || !sample || limits->cpu_max_mc <= 0 ||
	    limits->cpu_max_mc > 150000 || limits->gpu_max_mc <= 0 ||
	    limits->gpu_max_mc > 150000 || !limits->stale_ms)
		return -EINVAL;
	if (!sample->valid || sample->age_ms > limits->stale_ms ||
	    sample->cpu_mc <= 0 || sample->gpu_mc <= 0 ||
	    sample->cpu_mc > 150000 || sample->gpu_mc > 150000 || sample->fan_fault)
		return TB21J8_RECOVER;
	if (sample->cpu_mc >= limits->cpu_max_mc ||
	    sample->gpu_mc >= limits->gpu_max_mc)
		return TB21J8_MAXIMUM;
	return TB21J8_KEEP;
}

int tb21j8_curve_step(const struct tb21j8_point *points, unsigned int count,
		      int temperature_mc, unsigned int hysteresis_mc,
		      unsigned int rise_ms, unsigned int fall_ms,
		      unsigned long long now_ms,
		      struct tb21j8_curve_runtime *runtime)
{
	unsigned int level = 0, delay, payload;
	int ret = tb21j8_curve_validate(points, count);

	if (ret || !runtime || hysteresis_mc > 150000 || temperature_mc <= 0 ||
	    temperature_mc > 150000)
		return -EINVAL;
	if (runtime->active && (runtime->level >= count ||
	    runtime->candidate >= count || now_ms < runtime->last_ms))
		return -EINVAL;
	while (level + 1 < count && temperature_mc >= points[level + 1].temperature_mc)
		level++;
	if (!runtime->active) {
		runtime->active = 1;
		runtime->level = level;
		runtime->candidate = level;
		runtime->since_ms = now_ms;
	}
	/* Descend only after crossing each level's falling threshold. */
	if (level < runtime->level) {
		level = runtime->level;
		while (level && temperature_mc <
		       points[level].temperature_mc - (int)hysteresis_mc)
			level--;
	}
	if (level == runtime->level || runtime->candidate == runtime->level ||
	    (level > runtime->level) != (runtime->candidate > runtime->level)) {
		runtime->candidate = level;
		runtime->since_ms = now_ms;
	} else if ((level > runtime->level && level < runtime->candidate) ||
		   (level < runtime->level && level > runtime->candidate)) {
		/* Retain only the level supported throughout this delay. */
		runtime->candidate = level;
	}
	delay = runtime->candidate > runtime->level ? rise_ms : fall_ms;
	if (now_ms - runtime->since_ms >= delay)
		runtime->level = runtime->candidate;
	runtime->last_ms = now_ms;
	return tb21j8_target(0, points[runtime->level].rpm, &payload);
}
