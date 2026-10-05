/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef THINKBOOK_IDEAPAD_BRIDGE_H
#define THINKBOOK_IDEAPAD_BRIDGE_H

#include <linux/acpi.h>
#include <linux/platform_profile.h>
#include <linux/module.h>

/* Called under DYTC locking, never reenter the bridge or platform-profile core. */
struct ideapad_tb21j8_profile_ops {
	int (*get)(acpi_handle handle, void *context,
		   enum platform_profile_option *effective);
	int (*set)(acpi_handle handle, void *context,
		   enum platform_profile_option requested,
		   enum platform_profile_option *effective);
};
int ideapad_tb21j8_profile_bind(acpi_handle handle,
	const struct ideapad_tb21j8_profile_ops *ops, void *context,
	struct module *owner);
void ideapad_tb21j8_profile_unbind(acpi_handle handle, void *context);

/*
 * Synchronous kernel-only transaction. The callback executes with ideapad's
 * lifetime guard and DYTC mutex held. It must not reenter platform_profile,
 * this API, or any ideapad shared-state API. Acquire controller I/O locks only
 * inside the callback. The caller retains its module and context lifetime.
 *
 * With update_profile=true, profile starts at the cached value and must return its
 * verified effective canonical profile (CUSTOM for an unrepresentable state).
 * On failure the cache is invalidated to CUSTOM, not left falsely authoritative.
 * With update_profile=false the callback is observational: cache and notification
 * are untouched, including on failure. It must not mutate firmware policy.
 */
int ideapad_tb21j8_transaction(acpi_handle handle,
	int (*execute)(acpi_handle handle, void *context,
		       enum platform_profile_option *profile), void *context,
	bool update_profile);

#endif
