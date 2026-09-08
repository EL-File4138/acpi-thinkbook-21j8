/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_CONTROL_H
#define TB21J8_CONTROL_H

#define TB21J8_MAX_RPM 4600U
#define TB21J8_MAX_POINTS 16U

struct tb21j8_point {
	int temperature_mc;
	unsigned int rpm;
};

/* Returns applied RPM; payload is untouched on failure. Zero means stop. */
int tb21j8_target(unsigned int channel, unsigned int rpm,
		  unsigned int *payload);
int tb21j8_curve_validate(const struct tb21j8_point *points, unsigned int count);
/* Step curve: clamp below/above endpoints; thresholds select the newer point. */
int tb21j8_curve_target(const struct tb21j8_point *points, unsigned int count,
			int temperature_mc);

#endif
