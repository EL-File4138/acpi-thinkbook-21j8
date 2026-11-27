/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_IDEAPAD_COMPAT_H
#define TB21J8_IDEAPAD_COMPAT_H

#include <linux/version.h>

/*
 * Linux 7.3.6 / 7.4 introduced exclusive AML evaluation helpers
 * (commit 80892972ff23) used by ideapad-laptop (commit f91c2cd6dbce).
 * Fall back to the standard evaluators when building the bundled v7.3.6
 * ideapad-laptop snapshot against earlier 7.x kernels.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 3, 6)
#define acpi_evaluate_integer_exclusive acpi_evaluate_integer
#define acpi_execute_simple_method_exclusive acpi_execute_simple_method
#define acpi_evaluate_object_exclusive acpi_evaluate_object
#endif

#endif
