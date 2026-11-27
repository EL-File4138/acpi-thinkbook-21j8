/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_POWER_TRANSPORT_H
#define TB21J8_POWER_TRANSPORT_H

struct tb21j8_power_transport {
	int (*call)(void *context, unsigned int method, const unsigned int *input,
		    unsigned int *output);
	void *context;
};

/* Fixed semantic methods, not a raw WMI interface. Setter return zero is AML's
 * completion value, not proof of application; the transaction verifies readback.
 * The caller must establish operating bounds before reaching write().
 */
int tb21j8_power_transport_read(struct tb21j8_power_transport *transport,
			      unsigned int channel, unsigned int *value);
int tb21j8_power_transport_write(struct tb21j8_power_transport *transport,
			       unsigned int channel, unsigned int value);
#endif
