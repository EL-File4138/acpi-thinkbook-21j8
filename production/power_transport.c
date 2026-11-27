/* SPDX-License-Identifier: GPL-2.0-only */
#include "power_transport.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

int tb21j8_power_transport_read(struct tb21j8_power_transport *transport,
			      unsigned int channel, unsigned int *value)
{
	unsigned int raw;
	int ret;

	if (!transport || !transport->call || !value || channel > 1)
		return -EINVAL;
	ret = transport->call(transport->context, channel ? 9 : 7, 0, &raw);
	if (ret)
		return ret;
	if (raw > 4095)
		return -EIO;
	*value = raw;
	return 0;
}

int tb21j8_power_transport_write(struct tb21j8_power_transport *transport,
			       unsigned int channel, unsigned int value)
{
	unsigned int result;
	int ret;

	if (!transport || !transport->call || channel > 1 || value > 4095)
		return -EINVAL;
	ret = transport->call(transport->context, channel ? 10 : 8, &value, &result);
	if (ret)
		return ret;
	return result ? -EIO : 0;
}
