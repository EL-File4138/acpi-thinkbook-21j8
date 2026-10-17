/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_POLICY_KERNEL_H
#define TB21J8_POLICY_KERNEL_H
#include <linux/acpi.h>
#include <linux/platform_profile.h>
#include "policy.h"
#include "profile_transaction.h"
#include <linux/mutex.h>

struct tb21j8_policy_control {
	struct mutex lock;
	struct mutex *io_lock;
	bool blocked;
	struct tb21j8_profile_transaction transaction;
};

void tb21j8_policy_control_init(struct tb21j8_policy_control *control);
int tb21j8_policy_execute(acpi_handle vpc, struct tb21j8_policy_control *control,
			 const struct tb21j8_profile_request *request, bool reconcile);

int tb21j8_policy_snapshot(acpi_handle vpc, struct tb21j8_policy_control *control,
			   struct tb21j8_policy *snapshot);
int tb21j8_policy_refresh(acpi_handle vpc, struct tb21j8_policy_control *control);
/* Passive RegionFields only. Caller holds common I/O lock when comparing a fan
 * session with Linux policy writers; this does not exclude firmware actors.
 */
int tb21j8_policy_passive(struct tb21j8_policy *snapshot);
int tb21j8_ac_passive(unsigned int *online);
int tb21j8_policy_provider_get(acpi_handle vpc, struct tb21j8_policy_control *control,
			     enum platform_profile_option *effective);
int tb21j8_policy_provider_set(acpi_handle vpc, struct tb21j8_policy_control *control,
			     enum platform_profile_option requested,
			     enum platform_profile_option *effective);
#endif
