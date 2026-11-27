/* SPDX-License-Identifier: GPL-2.0-only */
#include "power_transport.h"
#include <assert.h>
#include <errno.h>

struct fake {
	unsigned int calls, method, has_input, input, result;
	int error;
};

static int call(void *context, unsigned int method, const unsigned int *input,
		unsigned int *output)
{
	struct fake *f = context;
	f->calls++;
	f->method = method;
	f->has_input = input != 0;
	if (input)
		f->input = *input;
	*output = f->result;
	return f->error;
}

int main(void)
{
	struct fake f = {0};
	struct tb21j8_power_transport t = {call, &f};
	unsigned int channel, value, output;

	for (channel = 0; channel < 2; channel++)
		for (value = 0; value <= 4095; value++) {
			f.result = value;
			assert(!tb21j8_power_transport_read(&t, channel, &output));
			assert(output == value && !f.has_input);
			assert(f.method == (channel ? 9U : 7U));
			f.result = 0;
			assert(!tb21j8_power_transport_write(&t, channel, value));
			assert(f.has_input && f.input == value);
			assert(f.method == (channel ? 10U : 8U));
		}
	f.calls = 0;
	assert(tb21j8_power_transport_read(&t, 2, &output) == -EINVAL);
	assert(tb21j8_power_transport_read(&t, 0, 0) == -EINVAL);
	assert(tb21j8_power_transport_write(&t, 2, 0) == -EINVAL);
	assert(tb21j8_power_transport_write(&t, 0, 4096) == -EINVAL);
	assert(tb21j8_power_transport_write(0, 0, 0) == -EINVAL);
	assert(!f.calls);
	f.result = 4096;
	output = 123;
	assert(tb21j8_power_transport_read(&t, 0, &output) == -EIO && output == 123);
	f.result = 1;
	assert(tb21j8_power_transport_write(&t, 0, 95) == -EIO);
	f.error = -ETIMEDOUT;
	assert(tb21j8_power_transport_read(&t, 1, &output) == -ETIMEDOUT);
	assert(tb21j8_power_transport_write(&t, 1, 115) == -ETIMEDOUT);
	return 0;
}
