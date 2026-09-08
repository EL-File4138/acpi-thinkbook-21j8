/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_SUPERVISOR_H
#define TB21J8_SUPERVISOR_H
#include "control.h"

enum tb21j8_decision { TB21J8_KEEP, TB21J8_MAXIMUM, TB21J8_RECOVER };
struct tb21j8_limits {
	int cpu_max_mc;
	int gpu_max_mc;
	unsigned int stale_ms;
};
struct tb21j8_observation {
	int cpu_mc;
	int gpu_mc;
	unsigned int age_ms;
	unsigned int valid;
	unsigned int fan_fault;
};
struct tb21j8_curve_runtime {
	unsigned int active;
	unsigned int level;
	unsigned int candidate;
	unsigned long long since_ms;
	unsigned long long last_ms;
};

int tb21j8_pwm_target(unsigned int pwm);
int tb21j8_rpm_pwm(unsigned int rpm);
int tb21j8_supervise(const struct tb21j8_limits *limits,
		     const struct tb21j8_observation *sample);
/* Runtime must be cleared on atomic replacement of curve configuration. */
int tb21j8_curve_step(const struct tb21j8_point *points, unsigned int count,
		      int temperature_mc, unsigned int hysteresis_mc,
		      unsigned int rise_ms, unsigned int fall_ms,
		      unsigned long long now_ms,
		      struct tb21j8_curve_runtime *runtime);
#endif
