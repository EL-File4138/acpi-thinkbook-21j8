/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_POLICY_H
#define TB21J8_POLICY_H

/* Names describe firmware fields, not inferred user intent. */
struct tb21j8_policy {
	unsigned int fcmo, sube, function, mode;
	unsigned int flags;
	unsigned int gaming;
	unsigned int smyh, smmc, saim;
};

#define TB21J8_POLICY_FLAGS 0x2dfdU

/* Latent status-word flag bits in DYTC status assembly order. */
#define TB21J8_POLICY_FLAG_VSTD 0x0001U
#define TB21J8_POLICY_FLAG_VFBC 0x0004U
#define TB21J8_POLICY_FLAG_VMYH 0x0008U
#define TB21J8_POLICY_FLAG_VSTP 0x0010U
#define TB21J8_POLICY_FLAG_VAPM 0x0020U
#define TB21J8_POLICY_FLAG_VAQM 0x0040U
#define TB21J8_POLICY_FLAG_VIEP 0x0080U
#define TB21J8_POLICY_FLAG_VIBS 0x0100U
#define TB21J8_POLICY_FLAG_VAAA 0x0400U
#define TB21J8_POLICY_FLAG_VMMC 0x0800U
#define TB21J8_POLICY_FLAG_VAIM 0x2000U

/* Semantic profile names, not inferred firmware state. */
enum tb21j8_profile {
	TB21J8_PROFILE_LOW_POWER,
	TB21J8_PROFILE_QUIET,
	TB21J8_PROFILE_BALANCED,
	TB21J8_PROFILE_BALANCED_PERFORMANCE,
	TB21J8_PROFILE_PERFORMANCE,
	TB21J8_PROFILE_CUSTOM,
};

int tb21j8_policy_validate(const struct tb21j8_policy *policy);
int tb21j8_policy_status(const struct tb21j8_policy *policy,
			 unsigned long long normal, unsigned long long gaming);
/* Writes output only for audited normal SET functions and mode domains. */
int tb21j8_policy_command(unsigned int function, unsigned int mode,
			  unsigned int enable, unsigned int *command);
/* Gaming uses a separate command family, not normal SET function 1. */
int tb21j8_gaming_command(unsigned int enable, unsigned int *command);
/*
 * Canonical name only when the full latent state matches a documented clean
 * policy; any other overlay, hidden or stale state reports CUSTOM instead of
 * being erased or misreported. VSTD is status-only and may be 0 or 1.
 */
enum tb21j8_profile tb21j8_profile_classify(const struct tb21j8_policy *policy);

/*
 * Profile-to-operation intent only: no execution and no reset planning,
 * because overlays must be preserved and reset is not generic rollback.
 * restore_default denotes balanced semantic intent, not a command selection.
 * Canonical execution uses targeted disables; firmware command 0x1ff is a
 * destructive reset, not an overlay-preserving shortcut. sube is the required
 * value or -1 to preserve.
 */
struct tb21j8_profile_intent {
	int sube;
	int has_command;
	int restore_default;
	unsigned int function, mode, enable;
};

int tb21j8_profile_intent(enum tb21j8_profile profile,
			  struct tb21j8_profile_intent *intent);
/* Caller holds owner lock. Failed or unstable reads leave output untouched. */
int tb21j8_policy_collect(int (*read)(void *, struct tb21j8_policy *),
			 void *context, struct tb21j8_policy *output);
#endif
