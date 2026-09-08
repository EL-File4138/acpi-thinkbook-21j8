/* SPDX-License-Identifier: GPL-2.0-only */
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif
#include "control.h"

int tb21j8_target(unsigned int channel, unsigned int rpm,
		  unsigned int *payload)
{
	unsigned int units;

	if (!payload || channel > 1 || rpm > TB21J8_MAX_RPM)
		return -EINVAL;
	units = (rpm + 99U) / 100U;
	*payload = (units << 8) | (0x61U + channel);
	return (int)(units * 100U);
}

int tb21j8_curve_validate(const struct tb21j8_point *points, unsigned int count)
{
	unsigned int i;

	if (!points || !count || count > TB21J8_MAX_POINTS)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		if (points[i].temperature_mc < 0 ||
		    points[i].temperature_mc > 150000 ||
		    points[i].rpm > TB21J8_MAX_RPM)
			return -EINVAL;
		if (i && (points[i].temperature_mc <= points[i - 1].temperature_mc ||
			  points[i].rpm < points[i - 1].rpm))
			return -EINVAL;
	}
	return 0;
}

int tb21j8_curve_target(const struct tb21j8_point *points, unsigned int count,
			int temperature_mc)
{
	unsigned int i, payload;
	int ret = tb21j8_curve_validate(points, count);

	if (ret)
		return ret;
	for (i = 1; i < count; i++)
		if (temperature_mc < points[i].temperature_mc)
			break;
	return tb21j8_target(0, points[i - 1].rpm, &payload);
}
