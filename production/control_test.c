/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include "control.h"

int main(void)
{
	unsigned int payload = 42, channel, rpm;
	struct tb21j8_point curve[] = { {40000, 0}, {60000, 2301}, {85000, 4600} };

	for (channel = 0; channel < 2; channel++) {
		for (rpm = 0; rpm <= TB21J8_MAX_RPM; rpm++) {
			int applied = tb21j8_target(channel, rpm, &payload);
			assert(applied == (int)(((rpm + 99) / 100) * 100));
			assert(payload == (((rpm + 99) / 100) << 8 | (0x61 + channel)));
		}
	}
	payload = 42;
	assert(tb21j8_target(2, 0, &payload) == -EINVAL);
	assert(tb21j8_target(0, UINT_MAX, &payload) == -EINVAL);
	assert(tb21j8_target(0, 4601, &payload) == -EINVAL);
	assert(tb21j8_target(0, 0, NULL) == -EINVAL);
	assert(payload == 42);
	assert(tb21j8_curve_target(curve, 3, -1) == 0);
	assert(tb21j8_curve_target(curve, 3, 59999) == 0);
	assert(tb21j8_curve_target(curve, 3, 60000) == 2400);
	assert(tb21j8_curve_target(curve, 3, INT_MAX) == 4600);
	assert(tb21j8_curve_validate(NULL, 3) == -EINVAL);
	assert(tb21j8_curve_validate(curve, 0) == -EINVAL);
	assert(tb21j8_curve_validate(curve, 17) == -EINVAL);
	curve[1].temperature_mc = 40000;
	assert(tb21j8_curve_validate(curve, 3) == -EINVAL);
	curve[1].temperature_mc = 60000;
	curve[1].rpm = 4601;
	assert(tb21j8_curve_validate(curve, 3) == -EINVAL);
	curve[1].rpm = 4500;
	curve[2].rpm = 4400;
	assert(tb21j8_curve_validate(curve, 3) == -EINVAL);
	return 0;
}
