/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <errno.h>
#include "supervisor.h"

int main(void)
{
	struct tb21j8_limits limits = {95000, 85000, 1000};
	struct tb21j8_observation observation = {60000, 50000, 0, 1, 0};
	struct tb21j8_point points[] = {{40000, 0}, {60000, 3000}, {85000, 4600}};
	struct tb21j8_curve_runtime runtime = {0};
	unsigned int pwm;
	int previous = 0;

	assert(tb21j8_pwm_target(0) == 0);
	assert(tb21j8_pwm_target(255) == 4600);
	assert(tb21j8_pwm_target(256) == -EINVAL);
	assert(tb21j8_rpm_pwm(0) == 0);
	assert(tb21j8_rpm_pwm(4600) == 255);
	assert(tb21j8_rpm_pwm(4601) == -EINVAL);
	for (pwm = 1; pwm <= 255; pwm++) {
		int rpm = tb21j8_pwm_target(pwm);
		assert(rpm >= previous && rpm <= 4600 && rpm % 100 == 0);
		previous = rpm;
	}
	assert(tb21j8_supervise(&limits, &observation) == TB21J8_KEEP);
	observation.cpu_mc = 95000;
	assert(tb21j8_supervise(&limits, &observation) == TB21J8_MAXIMUM);
	observation.valid = 0;
	assert(tb21j8_supervise(&limits, &observation) == TB21J8_RECOVER);
	observation.valid = 1;
	observation.age_ms = 1001;
	assert(tb21j8_supervise(&limits, &observation) == TB21J8_RECOVER);
	assert(tb21j8_curve_step(points, 3, 50000, 2000, 100, 200, 0, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 2000, 100, 200, 1, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 2000, 100, 200, 101, &runtime) == 3000);
	assert(tb21j8_curve_step(points, 3, 59000, 2000, 100, 200, 102, &runtime) == 3000);
	assert(tb21j8_curve_step(points, 3, 57000, 2000, 100, 200, 103, &runtime) == 3000);
	assert(tb21j8_curve_step(points, 3, 57000, 2000, 100, 200, 303, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 57000, 2000, 100, 200, 302, &runtime) == -EINVAL);
	runtime = (struct tb21j8_curve_runtime){0};
	assert(tb21j8_curve_step(points, 3, 50000, 0, 100, 200, 0, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 0, 100, 200, 1, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 85000, 0, 100, 200, 50, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 0, 100, 200, 101, &runtime) == 3000);
	assert(tb21j8_curve_step(points, 3, 85000, 0, 100, 200, 102, &runtime) == 3000);
	assert(tb21j8_curve_step(points, 3, 85000, 0, 100, 200, 202, &runtime) == 4600);
	assert(tb21j8_curve_step(points, 3, 50000, 0, 100, 200, 203, &runtime) == 4600);
	assert(tb21j8_curve_step(points, 3, 60000, 0, 100, 200, 250, &runtime) == 4600);
	assert(tb21j8_curve_step(points, 3, 50000, 0, 100, 200, 403, &runtime) == 3000);
	runtime = (struct tb21j8_curve_runtime){0};
	assert(tb21j8_curve_step(points, 3, 50000, 0, 100, 200, 0, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 0, 100, 200, 1, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 50000, 0, 100, 200, 90, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 0, 100, 200, 100, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 0, 100, 200, 199, &runtime) == 0);
	assert(tb21j8_curve_step(points, 3, 60000, 0, 100, 200, 200, &runtime) == 3000);
	assert(tb21j8_curve_step(points, 3, 85000, 0, 0, 0, 201, &runtime) == 4600);
	return 0;
}
