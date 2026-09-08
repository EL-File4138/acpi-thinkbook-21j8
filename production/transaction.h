/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_TRANSACTION_H
#define TB21J8_TRANSACTION_H

enum tb21j8_mode {
	TB21J8_UNKNOWN,
	TB21J8_AUTOMATIC,
	TB21J8_MANUAL,
	TB21J8_FAULT,
};

/* Caller serializes access and retains transport lifetime throughout a call. */
struct tb21j8_transaction {
	int (*write)(void *context, unsigned int payload, unsigned int *ack);
	void *context;
	enum tb21j8_mode mode;
	unsigned int requested[2];
	unsigned int applied[2];
	unsigned int possibly_manual;
	unsigned int applied_valid;
	int operation_error;
	int recovery_error;
};

int tb21j8_reset(struct tb21j8_transaction *state);
int tb21j8_set_pair(struct tb21j8_transaction *state,
		    unsigned int first_rpm, unsigned int second_rpm);

#endif
