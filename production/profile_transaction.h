/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_PROFILE_TRANSACTION_H
#define TB21J8_PROFILE_TRANSACTION_H
#include "policy.h"

/* Caller holds the single policy-owner lock throughout, including recovery.
 * read returns one sample; the engine performs bounded stability collection.
 * Mutators return errno, including an uncertain or unexpected firmware reply.
 *
 * observed_valid is historical: it only reports that t.observed holds the
 * most recently completed collect, which may already be stale when the
 * caller inspects it. It is not a claim about the current firmware state,
 * an atomic snapshot, or proof that any field is still preserved.
 *
 * Targeted per-step verify executor. The engine never issues the global
 * 0x1ff default-policy command and never resets. Every request becomes a
 * bounded step plan derived from the initial snapshot:
 *   1. unwanted overlay disables (VAQM 0x000f6001, VAPM 0x000f5001,
 *      VSTP 0x000f4001, VIEP 0x000f7001, VIBS 0x000f8001, MMC 0x000fb001,
 *      VAIM 0x000fd001); VAQM/VAPM clears always precede a VAIM enable
 *      because the shared tail would otherwise erase the VAIM flag,
 *   2. the intelligent-mode set/rewrite (function 13, mode 1/2),
 *   3. a SUBE write only for an explicit difference; SUBE takes effect
 *      only through the next tail that resolves SMMC 2, so the engine
 *      either relies on a later normal command or inserts the MMC
 *      recompute 0x0012b001 itself,
 *   4. the base/target enables (quiet 0x001f6001, MMC low-power
 *      0x0013b001, MMC performance 0x0012b001) and the explicit overlay
 *      enables; balanced needs no enable because the disable steps
 *      already restore the default resolution,
 *   5. gaming last: the gaming SET branch has its own resolution, so a
 *      gaming enable (0x001f100b) is always issued after all normal
 *      changes, and a gaming disable (0x000f100b) is always followed by
 *      the internal tail recompute 0x000f0001 because the gaming branch
 *      alone leaves FCMO stale. KEEP of an initially enabled gaming mode
 *      is re-asserted last after any normal change.
 * After every step the engine collects a bounded stable snapshot and
 * requires it to equal the exact predicted state derived from the dsdt.dsl
 * normal SET tail (precedence quiet -> VAPM -> VAIM -> VIBS -> VIEP -> MMC
 * -> VSTP; VAQM and VAPM clear the VAIM flag but retain SAIM; gaming,
 * SMYH, SAIM, SUBE, VSTD and unrelated latent flags pass through). The
 * initial snapshot must itself match the AML model (with gaming effective
 * as CICF 1 / FCMO 8 / CICM 0x0f as the one accepted alternative);
 * an unmodelable state is rejected before any dispatch.
 *
 * No absolute preservation or atomicity claim is made: unrelated observed
 * fields are only planned to pass through, KEEP is conditional on firmware
 * side effects, and each verification is a bounded snapshot, not a proof
 * that the state stayed unchanged outside the observed instants. The tail
 * race is a real, unresolved limitation: firmware may overlay VAIM between
 * the snapshot and a following VAQM or VAPM tail, and that tail erases the
 * VAIM flag. The engine cannot detect that an overlay existed and was
 * erased; only residue such as SAIM survives to be caught as divergence.
 * Nothing in the firmware excludes autonomous overlays, so success never
 * proves that no history was erased.
 *
 * After any failed step the engine stops all further writes. It writes no
 * rollback commands, only re-observes the real state, and retains dirty=1,
 * reporting recovery_error as -EUCLEAN when the observation succeeded (a
 * divergent or autonomous state is deliberately preserved, never reset) or
 * the observation errno otherwise.
 * A mutator that returns errno may still have applied its effect; dirty=1
 * is retained even when the observation reaches the requested target.
 * The engine is host/transport-only and is not wired to any runtime
 * provider; a successful return says nothing about a live machine.
 */
struct tb21j8_profile_transaction {
	int (*read)(void *context, struct tb21j8_policy *policy);
	int (*command)(void *context, unsigned int command);
	int (*sube)(void *context, unsigned int value);
	void *context;
	struct tb21j8_policy before, observed;
	enum tb21j8_profile requested;
	int dirty, observed_valid, operation_error, recovery_error;
};

/*
 * Composed semantic request. No raw ABI: callers name owned firmware
 * controls, never command words.
 *
 * base selects the canonical profile whose quiet (VAQM) and MMC
 * (VMMC/SMMC) ownership the engine applies, or TB21J8_REQUEST_BASE_KEEP to
 * leave both untouched. Each explicit choice owns one overlay flag:
 * KEEP preserves the observed field conditional on firmware side effects
 * (not an absolute exclusion), OFF clears it, ON sets it. intelligent is
 * TB21J8_REQUEST_INTELLIGENT_KEEP (-1) to preserve the observed VAIM/SAIM,
 * 0 to clear both, or 1/2 to set VAIM with SAIM 1/2. sube is -1 to
 * preserve the observed value or 0/1 to write it.
 */
#define TB21J8_REQUEST_BASE_KEEP (-1)
#define TB21J8_REQUEST_INTELLIGENT_KEEP (-1)
enum tb21j8_request_choice {
	TB21J8_REQUEST_KEEP,
	TB21J8_REQUEST_OFF,
	TB21J8_REQUEST_ON,
};
struct tb21j8_profile_request {
	int base;
	enum tb21j8_request_choice vstp, vapm, vaqm, viep, vibs, gaming;
	int intelligent;
	int sube;
	/* Explicit tail-only recovery; every other field must be KEEP. */
	int recover;
};

/*
 * Semantic self-consistency only, and state-blind: rejects explicit
 * contradictions and ownership overlaps (base with an explicit VAQM
 * choice, SUBE against a base that implies the other value, explicit
 * intelligent mode 1/2 with quiet or VAPM) before any I/O. A KEEP'd
 * intelligent mode is not judged here. The executor additionally rejects
 * a resolved kept-active VAIM conflict with -EBUSY after the stable
 * initial snapshot and before any write, and verifies the planned end
 * state against every explicit field of the request (base-owned flags
 * and SMMC, overlays, intelligent mode and SAIM, SUBE, effective gaming)
 * for the same reason. Passing this check does not mean the machine can
 * honor the request.
 */
int tb21j8_profile_request_check(const struct tb21j8_profile_request *request);

/*
 * Composed executor with the same failure semantics as
 * tb21j8_profile_apply. Unlike the canonical wrapper it accepts
 * non-canonical initial states whenever the model can describe them, and
 * a request whose base succeeds may still leave the effective state
 * CUSTOM because of overlays the request explicitly kept; callers must
 * classify t.observed themselves instead of assuming the base was reached.
 */
int tb21j8_profile_request_apply(struct tb21j8_profile_transaction *t,
				 const struct tb21j8_profile_request *request);

/* Explicitly abandon the failed request and adopt a fresh stable observation.
 * Caller holds the owner lock and has drained every in-flight mutator. Only
 * read is required; no firmware write or automatic retry occurs. Success clears
 * dirty and recovery_error, but preserves before/requested/operation_error as
 * failure history. This acknowledges ownership uncertainty, not successful
 * execution or firmware recovery. Even an unmodelable but width-valid state may
 * be adopted; a subsequent request still passes its own model/preflight checks.
 * Failed collection invalidates observed_valid and retains dirty. All snapshots
 * remain historical; this operation cannot exclude later autonomous changes.
 */
int tb21j8_profile_reconcile(struct tb21j8_profile_transaction *transaction);

/* Canonical five-state wrapper over the composed engine: base = profile,
 * every explicit choice KEEP, SUBE per the profile intent. Initial states
 * that do not classify exactly as the canonical profile are rejected with
 * -EBUSY before any mutation, as before. */
int tb21j8_profile_apply(struct tb21j8_profile_transaction *transaction,
			 enum tb21j8_profile profile);
#endif
