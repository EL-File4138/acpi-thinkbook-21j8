/* SPDX-License-Identifier: GPL-2.0-only */
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif
#include "profile_transaction.h"

/* Audited normal SET commands of the dsdt.dsl DYTC method (Case One),
 * produced by tb21j8_policy_command:
 *   functions 4..8, mode 0x0f: VSTP/VAPM/VAQM/VIEP/VIBS set or clear
 *   MMC disable   function 11, mode 0x0f, enable 0 -> 0x000fb001
 *   MMC LP/perf   function 11, mode 3/2,  enable 1 -> 0x0013b001/0x0012b001
 *   VAIM off      function 13, mode 0x0f, enable 0 -> 0x000fd001
 *   VAIM 1/2      function 13, mode 1/2,  enable 1 -> 0x0011d001/0x0012d001
 * Gaming uses the separate Case 0x0b branch (0x000f100b / 0x001f100b).
 * The global 0x1ff default-policy command is never issued by this engine.
 */

/*
 * Internal narrow helper: the dsdt.dsl Case-Zero pass-through (function 0,
 * mode 0x0f, enable 0 -> 0x000f0001) mutates no latent field and only
 * reruns the shared SET tail. The audited encoder deliberately rejects
 * function 0; the composed engine needs this one command after a gaming
 * disable because the gaming SET branch alone leaves FCMO stale. It is
 * not part of any public ABI.
 */
static int encode_tail_recompute(unsigned int *command)
{
	if (!command)
		return -EINVAL;
	*command = 1U | (0U << 12) | (0x0fU << 16) | (0U << 20);
	return 0;
}

/*
 * dsdt.dsl normal SET tail: after every audited normal SET the effective
 * state is recomputed with the documented precedence quiet -> VAPM -> VAIM
 * -> VIBS -> VIEP -> MMC -> VSTP (VSTP changes CICF only). The VAQM and
 * VAPM branches clear the VAIM flag; SAIM is retained. SUBE only feeds the
 * SMMC=2 FCMO choice, so a SUBE change takes effect only through the next
 * MMC recompute. SMYH, SAIM, gaming, SUBE, VSTD and unrelated latent
 * flags pass through untouched.
 */
static void model_tail(struct tb21j8_policy *p)
{
	p->fcmo = 0;
	p->function = 0;
	if (p->flags & TB21J8_POLICY_FLAG_VAQM) {
		p->function = 6;
		p->flags &= ~TB21J8_POLICY_FLAG_VAIM;
		p->fcmo = 4;
	}
	if (p->flags & TB21J8_POLICY_FLAG_VAPM) {
		p->function = 5;
		p->flags &= ~TB21J8_POLICY_FLAG_VAIM;
		p->fcmo = 3;
	}
	if ((p->flags & TB21J8_POLICY_FLAG_VAIM) && p->saim == 1) {
		p->function = 0x0d;
		p->fcmo = 9;
	}
	if ((p->flags & TB21J8_POLICY_FLAG_VAIM) && p->saim == 2) {
		p->function = 0x0d;
		p->fcmo = 0x0a;
	}
	if (p->flags & TB21J8_POLICY_FLAG_VIBS) {
		p->function = 8;
		p->fcmo = 7;
	}
	if (p->flags & TB21J8_POLICY_FLAG_VIEP) {
		p->function = 7;
		p->fcmo = 6;
	}
	if (p->flags & TB21J8_POLICY_FLAG_VMMC) {
		p->function = 0x0b;
		if (p->smmc == 2)
			p->fcmo = p->sube ? 0x0b : 1;
		else if (p->smmc == 3)
			p->fcmo = 2;
		else
			p->fcmo = 0;
	}
	if (p->flags & TB21J8_POLICY_FLAG_VSTP)
		p->function = 4;
	p->mode = p->function == 3 ? p->smyh :
		  p->function == 0x0b ? p->smmc :
		  p->function == 0x0d ? p->saim : 0x0f;
}

enum step_kind {
	STEP_NORMAL,
	STEP_TAIL_RECOMPUTE,
	STEP_GAMING,
	STEP_SUBE,
};

/* The derived worst case is ten mutations (six overlay disables plus the
 * VAIM set, one SUBE write, then gaming disable and recompute); the bound
 * keeps headroom for the SUBE recompute insertion. */
#define REQUEST_MAX_STEPS 12

struct plan_step {
	int kind;
	unsigned int value;
};

struct plan {
	struct plan_step steps[REQUEST_MAX_STEPS];
	unsigned int n;
	/* Resolved request targets, for the final intent check. */
	unsigned int t_vaqm, t_vapm, t_vstp, t_viep, t_vibs, t_vmmc, t_smmc;
	unsigned int t_vaim, t_saim;
	int t_sube;
};

static unsigned int flag_bit(unsigned int function)
{
	switch (function) {
	case 4: return TB21J8_POLICY_FLAG_VSTP;
	case 5: return TB21J8_POLICY_FLAG_VAPM;
	case 6: return TB21J8_POLICY_FLAG_VAQM;
	case 7: return TB21J8_POLICY_FLAG_VIEP;
	case 8: return TB21J8_POLICY_FLAG_VIBS;
	}
	return 0;
}

/*
 * Apply one planned step to a modelled policy exactly as the dsdt.dsl
 * branches do: normal SETs mutate their flag/hidden fields and rerun the
 * shared tail, the recompute only reruns the tail, the gaming branch has
 * its own resolution (enable CICF 1 / FCMO 8; disable clears CICF and
 * leaves FCMO stale) and a SUBE write runs no tail at all.
 */
static int model_step(struct tb21j8_policy *p, int kind, unsigned int value)
{
	unsigned int function, mode, enable;

	switch (kind) {
	case STEP_SUBE:
		p->sube = value;
		return 0;
	case STEP_TAIL_RECOMPUTE:
		model_tail(p);
		return 0;
	case STEP_GAMING:
		enable = (value >> 20) & 1;
		p->gaming = enable;
		p->function = enable ? 1 : 0;
		p->mode = 0x0f;
		if (enable)
			p->fcmo = 8;
		return 0;
	default:
		break;
	}
	function = (value >> 12) & 0xf;
	mode = (value >> 16) & 0xf;
	enable = (value >> 20) & 1;
	switch (function) {
	case 4:
	case 5:
	case 6:
	case 7:
	case 8:
		if (enable)
			p->flags |= flag_bit(function);
		else
			p->flags &= ~flag_bit(function);
		break;
	case 11:
		if (enable) {
			p->flags |= TB21J8_POLICY_FLAG_VMMC;
			p->smmc = mode;
		} else {
			p->flags &= ~TB21J8_POLICY_FLAG_VMMC;
			p->smmc = mode == 0x0f ? 0x0f : 0;
		}
		break;
	case 13:
		if (enable) {
			p->flags |= TB21J8_POLICY_FLAG_VAIM;
			p->saim = mode;
		} else {
			p->flags &= ~TB21J8_POLICY_FLAG_VAIM;
			p->saim = 0;
		}
		break;
	default:
		return -EINVAL;
	}
	model_tail(p);
	return 0;
}

/*
 * The initial snapshot must be describable by the AML model, otherwise no
 * plan can predict its steps exactly. A gaming-effective machine (CICF 1,
 * FCMO 8, CICM 0x0f) is the one accepted alternative, because a normal
 * SET after a gaming enable leaves VGKM set with the normal resolution.
 */
static int state_consistent(const struct tb21j8_policy *p)
{
	struct tb21j8_policy model = *p;

	model_tail(&model);
	if (model.fcmo == p->fcmo && model.function == p->function &&
	    model.mode == p->mode)
		return 1;
	return p->gaming == 1 && p->function == 1 && p->fcmo == 8 &&
	       p->mode == 0x0f;
}

/* Only two audited interrupted transitions can be settled without changing
 * latent intent: SUBE committed before MMC recompute, or gaming disabled
 * before its shared tail. Reject a tail that would erase a latent overlay.
 */
static int state_recoverable(const struct tb21j8_policy *p)
{
	struct tb21j8_policy model = *p, old_sube = *p;

	model_tail(&model);
	old_sube.sube = !p->sube;
	model_tail(&old_sube);
	if (state_consistent(p) || model.flags != p->flags)
		return 0;
	if (!p->gaming && p->function == 0 && p->mode == 0x0f &&
	    (p->fcmo == 8 || p->fcmo == model.fcmo ||
	     ((p->flags & TB21J8_POLICY_FLAG_VMMC) && p->smmc == 2 &&
	      p->fcmo == old_sube.fcmo)))
		return 1;
	return (p->flags & TB21J8_POLICY_FLAG_VMMC) && p->smmc == 2 &&
	       old_sube.function == p->function && old_sube.mode == p->mode &&
	       old_sube.fcmo == p->fcmo;
}

int tb21j8_profile_request_check(const struct tb21j8_profile_request *req)
{
	if (!req)
		return -EINVAL;
	if (req->recover < 0 || req->recover > 1)
		return -EINVAL;
	if (req->recover && (req->base != TB21J8_REQUEST_BASE_KEEP ||
	    req->vstp != TB21J8_REQUEST_KEEP || req->vapm != TB21J8_REQUEST_KEEP ||
	    req->vaqm != TB21J8_REQUEST_KEEP || req->viep != TB21J8_REQUEST_KEEP ||
	    req->vibs != TB21J8_REQUEST_KEEP || req->gaming != TB21J8_REQUEST_KEEP ||
	    req->intelligent != TB21J8_REQUEST_INTELLIGENT_KEEP || req->sube != -1))
		return -EINVAL;
	if (req->base < TB21J8_REQUEST_BASE_KEEP ||
	    req->base > TB21J8_PROFILE_PERFORMANCE)
		return -EINVAL;
	if (req->vstp > TB21J8_REQUEST_ON || req->vapm > TB21J8_REQUEST_ON ||
	    req->vaqm > TB21J8_REQUEST_ON || req->viep > TB21J8_REQUEST_ON ||
	    req->vibs > TB21J8_REQUEST_ON || req->gaming > TB21J8_REQUEST_ON)
		return -EINVAL;
	if (req->intelligent < TB21J8_REQUEST_INTELLIGENT_KEEP ||
	    req->intelligent > 2)
		return -EINVAL;
	if (req->sube < -1 || req->sube > 1)
		return -EINVAL;
	/* The base owns quiet and MMC; an explicit VAQM choice overlaps it. */
	if (req->base >= 0 && req->vaqm != TB21J8_REQUEST_KEEP)
		return -EINVAL;
	/* Explicit intelligent mode 1/2 with quiet or VAPM can never be
	 * honored: their shared-tail branches erase the VAIM flag. This
	 * stateless check cannot see the machine, so a KEEP'd intelligent
	 * mode is deliberately not rejected here; the resolved conflict
	 * is rejected -EBUSY after the stable initial snapshot. */
	if (req->intelligent >= 1 &&
	    (req->base == TB21J8_PROFILE_QUIET ||
	     req->vaqm == TB21J8_REQUEST_ON ||
	     req->vapm == TB21J8_REQUEST_ON))
		return -EINVAL;
	/* SUBE contradicts a base that implies the other value. */
	if (req->base == TB21J8_PROFILE_BALANCED_PERFORMANCE && req->sube == 1)
		return -EINVAL;
	if (req->base == TB21J8_PROFILE_PERFORMANCE && req->sube == 0)
		return -EINVAL;
	return 0;
}

static unsigned int choice_target(enum tb21j8_request_choice choice,
				  int current)
{
	if (choice == TB21J8_REQUEST_ON)
		return 1;
	if (choice == TB21J8_REQUEST_KEEP)
		return current ? 1 : 0;
	return 0;
}

static int emit_step(struct plan *plan, struct tb21j8_policy *cur, int kind,
		     unsigned int value)
{
	if (plan->n >= REQUEST_MAX_STEPS)
		return -EOVERFLOW;
	plan->steps[plan->n].kind = kind;
	plan->steps[plan->n].value = value;
	plan->n++;
	return model_step(cur, kind, value);
}

static int emit_normal(struct plan *plan, struct tb21j8_policy *cur,
		       unsigned int function, unsigned int mode,
		       unsigned int enable)
{
	unsigned int command;
	int ret;

	ret = tb21j8_policy_command(function, mode, enable, &command);
	if (ret)
		return ret;
	return emit_step(plan, cur, STEP_NORMAL, command);
}

/*
 * Static finite plan derived only from the request and the initial
 * snapshot. Disables precede the VAIM set (the tail would otherwise erase
 * it), SUBE precedes the commands that fold it in, and gaming always comes
 * last: enable after every normal change, disable followed by the tail
 * recompute that repairs the stale FCMO.
 */
static int build_plan(const struct tb21j8_profile_request *req,
		      const struct tb21j8_policy *before, struct plan *plan)
{
	struct tb21j8_policy cur = *before;
	unsigned int gaming_on, gaming_off, recompute;
	unsigned int t_vapm, t_vstp, t_viep, t_vibs, t_vmmc, t_smmc, t_saim;
	unsigned int t_gaming;
	int t_vaqm, t_vaim, t_sube;
	int will_vapm, will_vstp, will_viep, will_vibs, will_vaqm, will_mmc;
	int gaming_disable, gaming_enable, gaming_effective_initial;
	int normal_tail_in_b, sube_step, mutations;
	int ret;

	memset(plan, 0, sizeof(*plan));
	ret = tb21j8_gaming_command(1, &gaming_on);
	if (ret)
		return ret;
	ret = tb21j8_gaming_command(0, &gaming_off);
	if (ret)
		return ret;
	ret = encode_tail_recompute(&recompute);
	if (ret)
		return ret;

	/* Targets: KEEP resolves to the observed value, so an unchanged
	 * field never emits a command. The base owns quiet and MMC. */
	t_vaqm = req->base < 0 ?
		 (int)choice_target(req->vaqm,
				    !!(cur.flags & TB21J8_POLICY_FLAG_VAQM)) :
		 req->base == TB21J8_PROFILE_QUIET;
	t_vapm = choice_target(req->vapm,
			       !!(cur.flags & TB21J8_POLICY_FLAG_VAPM));
	t_vstp = choice_target(req->vstp,
			       !!(cur.flags & TB21J8_POLICY_FLAG_VSTP));
	t_viep = choice_target(req->viep,
			       !!(cur.flags & TB21J8_POLICY_FLAG_VIEP));
	t_vibs = choice_target(req->vibs,
			       !!(cur.flags & TB21J8_POLICY_FLAG_VIBS));
	t_vmmc = req->base < 0 ?
		 !!(cur.flags & TB21J8_POLICY_FLAG_VMMC) :
		 (req->base == TB21J8_PROFILE_LOW_POWER ||
		  req->base == TB21J8_PROFILE_BALANCED_PERFORMANCE ||
		  req->base == TB21J8_PROFILE_PERFORMANCE);
	t_smmc = req->base == TB21J8_PROFILE_LOW_POWER ? 3 :
		 (req->base == TB21J8_PROFILE_BALANCED_PERFORMANCE ||
		  req->base == TB21J8_PROFILE_PERFORMANCE) ? 2 :
		 req->base < 0 ? cur.smmc : 0x0f;
	if (req->intelligent < 0) {
		t_vaim = !!(cur.flags & TB21J8_POLICY_FLAG_VAIM);
		t_saim = cur.saim;
	} else if (!req->intelligent) {
		t_vaim = 0;
		t_saim = 0;
	} else {
		t_vaim = 1;
		t_saim = (unsigned int)req->intelligent;
	}
	t_gaming = choice_target(req->gaming, cur.gaming);
	t_sube = req->sube >= 0 ? req->sube :
		 req->base == TB21J8_PROFILE_BALANCED_PERFORMANCE ? 0 :
		 req->base == TB21J8_PROFILE_PERFORMANCE ? 1 :
		 (int)cur.sube;
	plan->t_vaqm = (unsigned int)t_vaqm;
	plan->t_vapm = t_vapm;
	plan->t_vstp = t_vstp;
	plan->t_viep = t_viep;
	plan->t_vibs = t_vibs;
	plan->t_vmmc = t_vmmc;
	plan->t_smmc = t_smmc;
	plan->t_vaim = (unsigned int)t_vaim;
	plan->t_saim = t_saim;
	plan->t_sube = t_sube;

	/* Unwanted disables first; VAQM/VAPM clears must precede any VAIM
	 * set because their tail erases the VAIM flag. */
	if ((cur.flags & TB21J8_POLICY_FLAG_VAQM) && !t_vaqm) {
		ret = emit_normal(plan, &cur, 6, 15, 0);
		if (ret)
			return ret;
	}
	if ((cur.flags & TB21J8_POLICY_FLAG_VAPM) && !t_vapm) {
		ret = emit_normal(plan, &cur, 5, 15, 0);
		if (ret)
			return ret;
	}
	if ((cur.flags & TB21J8_POLICY_FLAG_VSTP) && !t_vstp) {
		ret = emit_normal(plan, &cur, 4, 15, 0);
		if (ret)
			return ret;
	}
	if ((cur.flags & TB21J8_POLICY_FLAG_VIEP) && !t_viep) {
		ret = emit_normal(plan, &cur, 7, 15, 0);
		if (ret)
			return ret;
	}
	if ((cur.flags & TB21J8_POLICY_FLAG_VIBS) && !t_vibs) {
		ret = emit_normal(plan, &cur, 8, 15, 0);
		if (ret)
			return ret;
	}
	/* The base owns the hidden SMMC mode as well: a balanced/quiet
	 * target requires SMMC 0x0f even when VMMC is already clear, so
	 * the disable fires for the flag or for an owned mode difference. */
	if (!t_vmmc && ((cur.flags & TB21J8_POLICY_FLAG_VMMC) ||
			cur.smmc != t_smmc)) {
		ret = emit_normal(plan, &cur, 11, 15, 0);
		if (ret)
			return ret;
	}
	if (req->intelligent == 0) {
		/* Explicit OFF must also clear stale SAIM residue left
		 * with the VAIM flag already clear. */
		if ((cur.flags & TB21J8_POLICY_FLAG_VAIM) || cur.saim) {
			ret = emit_normal(plan, &cur, 13, 15, 0);
			if (ret)
				return ret;
		}
	} else if (req->intelligent >= 1 &&
		   (!(cur.flags & TB21J8_POLICY_FLAG_VAIM) ||
		    cur.saim != t_saim)) {
		ret = emit_normal(plan, &cur, 13, t_saim, 1);
		if (ret)
			return ret;
	}

	sube_step = t_sube >= 0 && cur.sube != (unsigned int)t_sube;
	will_vapm = t_vapm && !(cur.flags & TB21J8_POLICY_FLAG_VAPM);
	will_vstp = t_vstp && !(cur.flags & TB21J8_POLICY_FLAG_VSTP);
	will_viep = t_viep && !(cur.flags & TB21J8_POLICY_FLAG_VIEP);
	will_vibs = t_vibs && !(cur.flags & TB21J8_POLICY_FLAG_VIBS);
	will_vaqm = t_vaqm && !(cur.flags & TB21J8_POLICY_FLAG_VAQM);
	will_mmc = t_vmmc && (!(cur.flags & TB21J8_POLICY_FLAG_VMMC) ||
			      cur.smmc != t_smmc);
	gaming_disable = !t_gaming && cur.gaming;
	/* The gaming disable's recompute is a normal tail command, so it
	 * also folds in a pending SUBE change. */
	normal_tail_in_b = will_vapm || will_vstp || will_viep || will_vibs ||
			   will_vaqm || will_mmc || gaming_disable;

	if (sube_step) {
		ret = emit_step(plan, &cur, STEP_SUBE, (unsigned int)t_sube);
		if (ret)
			return ret;
		/* SUBE only feeds the SMMC=2 FCMO choice; with no later
		 * tail command the engine inserts the MMC recompute. */
		if (t_vmmc && cur.smmc == 2 && !normal_tail_in_b) {
			ret = emit_normal(plan, &cur, 11, 2, 1);
			if (ret)
				return ret;
		}
	}
	if (will_vapm) {
		ret = emit_normal(plan, &cur, 5, 15, 1);
		if (ret)
			return ret;
	}
	if (will_vstp) {
		ret = emit_normal(plan, &cur, 4, 15, 1);
		if (ret)
			return ret;
	}
	if (will_viep) {
		ret = emit_normal(plan, &cur, 7, 15, 1);
		if (ret)
			return ret;
	}
	if (will_vibs) {
		ret = emit_normal(plan, &cur, 8, 15, 1);
		if (ret)
			return ret;
	}
	if (will_vaqm) {
		ret = emit_normal(plan, &cur, 6, 15, 1);
		if (ret)
			return ret;
	}
	if (will_mmc) {
		ret = emit_normal(plan, &cur, 11, t_smmc, 1);
		if (ret)
			return ret;
	}
	if (gaming_disable) {
		ret = emit_step(plan, &cur, STEP_GAMING, gaming_off);
		if (ret)
			return ret;
		ret = emit_step(plan, &cur, STEP_TAIL_RECOMPUTE, recompute);
		if (ret)
			return ret;
	}
	/* Gaming enable is last: normal SETs alter the effective gaming
	 * resolution despite the retained VGKM flag. Explicit ON must
	 * leave gaming effective, so a VGKM flag retained over a
	 * normal-effective resolution is re-asserted even without any
	 * other change; KEEP re-asserts only after normal changes and may
	 * otherwise no-op. */
	gaming_effective_initial = before->gaming == 1 &&
				   before->function == 1 &&
				   before->fcmo == 8 &&
				   before->mode == 0x0f;
	mutations = (int)plan->n - (gaming_disable ? 2 : 0);
	if (req->gaming == TB21J8_REQUEST_ON)
		gaming_enable = !before->gaming || mutations > 0 ||
				!gaming_effective_initial;
	else if (req->gaming == TB21J8_REQUEST_KEEP)
		gaming_enable = before->gaming && mutations > 0;
	else
		gaming_enable = 0;
	if (gaming_enable) {
		ret = emit_step(plan, &cur, STEP_GAMING, gaming_on);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * One targeted step: dispatch one mutation, then collect a bounded stable
 * snapshot and require it to equal the exact predicted state. Unrelated
 * observed flags, hidden modes and gaming are part of the prediction, so
 * any divergence - including autonomous overlays - is rejected.
 */
static int run_step(struct tb21j8_profile_transaction *t,
		    const struct tb21j8_policy *prediction, int is_sube,
		    unsigned int value)
{
	int ret = is_sube ? t->sube(t->context, value) :
		  t->command(t->context, value);

	if (ret)
		return ret;
	ret = tb21j8_policy_collect(t->read, t->context, &t->observed);
	if (ret)
		return ret;
	t->observed_valid = 1;
	if (memcmp(&t->observed, prediction, sizeof(*prediction)))
		return -EUCLEAN;
	return 0;
}

static int flag_matches(const struct tb21j8_policy *p, unsigned int bit,
			unsigned int target)
{
	return !!(p->flags & bit) == target;
}

/*
 * Final planned-model intent check: simulate the whole plan and require
 * the end state to satisfy the request, covering explicit fields (base-
 * owned flags and SMMC, the overlay flags, intelligent mode and SAIM,
 * SUBE, effective gaming) and retained fields generally (unowned status
 * flags, SMYH, the gaming field under KEEP). This is what evaluates the
 * actual planned normal-tail effects against KEEP and explicit
 * requirements: it catches any modeled success that would silently lose a
 * kept field - for example a quiet/VAPM tail erasing a kept active VAIM,
 * or a gaming-only recompute tail doing the same - before any write is
 * dispatched, while allowing no-ops and operations that lose nothing.
 */
static int plan_satisfies(const struct tb21j8_profile_request *req,
			  const struct plan *plan,
			  const struct tb21j8_policy *before)
{
	struct tb21j8_policy final = *before;
	struct tb21j8_policy model;
	unsigned int i;
	int ret;

	for (i = 0; i < plan->n; i++) {
		ret = model_step(&final, plan->steps[i].kind,
				 plan->steps[i].value);
		if (ret)
			return ret;
	}
	if (!flag_matches(&final, TB21J8_POLICY_FLAG_VAQM, plan->t_vaqm) ||
	    !flag_matches(&final, TB21J8_POLICY_FLAG_VAPM, plan->t_vapm) ||
	    !flag_matches(&final, TB21J8_POLICY_FLAG_VSTP, plan->t_vstp) ||
	    !flag_matches(&final, TB21J8_POLICY_FLAG_VIEP, plan->t_viep) ||
	    !flag_matches(&final, TB21J8_POLICY_FLAG_VIBS, plan->t_vibs) ||
	    !flag_matches(&final, TB21J8_POLICY_FLAG_VMMC, plan->t_vmmc))
		return -EBUSY;
	if (final.smmc != plan->t_smmc)
		return -EBUSY;
	if ((final.flags & (TB21J8_POLICY_FLAG_VSTD |
			    TB21J8_POLICY_FLAG_VFBC |
			    TB21J8_POLICY_FLAG_VMYH |
			    TB21J8_POLICY_FLAG_VAAA)) !=
	    (before->flags & (TB21J8_POLICY_FLAG_VSTD |
			      TB21J8_POLICY_FLAG_VFBC |
			      TB21J8_POLICY_FLAG_VMYH |
			      TB21J8_POLICY_FLAG_VAAA)) ||
	    final.smyh != before->smyh)
		return -EBUSY;
	if (req->intelligent == 0) {
		if ((final.flags & TB21J8_POLICY_FLAG_VAIM) || final.saim)
			return -EBUSY;
	} else if (req->intelligent >= 1) {
		if (!(final.flags & TB21J8_POLICY_FLAG_VAIM) ||
		    final.saim != (unsigned int)req->intelligent)
			return -EBUSY;
	} else if (!!(final.flags & TB21J8_POLICY_FLAG_VAIM) !=
		   plan->t_vaim || final.saim != plan->t_saim) {
		return -EBUSY;
	}
	if (plan->t_sube >= 0 && final.sube != (unsigned int)plan->t_sube)
		return -EBUSY;
	if (req->gaming == TB21J8_REQUEST_ON) {
		if (final.gaming != 1 || final.function != 1 ||
		    final.fcmo != 8 || final.mode != 0x0f)
			return -EBUSY;
	} else if (req->gaming == TB21J8_REQUEST_OFF) {
		model = final;
		model_tail(&model);
		if (final.gaming || model.function != final.function ||
		    model.fcmo != final.fcmo || model.mode != final.mode)
			return -EBUSY;
	} else if (final.gaming != before->gaming) {
		return -EBUSY;
	}
	return 0;
}

static int apply_initial(struct tb21j8_profile_transaction *t,
			 const struct tb21j8_profile_request *req)
{
	struct plan plan;
	struct tb21j8_policy predicted;
	unsigned int i;
	int ret;

	if (req->recover ? !state_recoverable(&t->before) : !state_consistent(&t->before)) {
		t->operation_error = -EUCLEAN;
		return -EUCLEAN;
	}
	if (req->recover) {
		unsigned int command;

		memset(&plan, 0, sizeof(plan));
		predicted = t->before;
		ret = encode_tail_recompute(&command);
		if (!ret)
			ret = emit_step(&plan, &predicted, STEP_TAIL_RECOMPUTE, command);
	} else {
		ret = build_plan(req, &t->before, &plan);
	}
	if (ret) {
		t->operation_error = ret;
		return ret;
	}
	/* The final intent check runs even for a zero-step plan: a no-op
	 * must still satisfy every explicit and retained requirement. */
	ret = req->recover ? 0 : plan_satisfies(req, &plan, &t->before);
	if (ret) {
		t->operation_error = ret;
		return ret;
	}
	if (!plan.n)
		return 0;
	t->dirty = 1;
	t->observed_valid = 0;
	predicted = t->before;
	for (i = 0; i < plan.n; i++) {
		ret = model_step(&predicted, plan.steps[i].kind,
				 plan.steps[i].value);
		if (!ret)
			ret = run_step(t, &predicted,
				       plan.steps[i].kind == STEP_SUBE,
				       plan.steps[i].value);
		if (ret)
			goto failed;
	}
	t->dirty = 0;
	return 0;
failed:
	t->operation_error = ret;
	t->observed_valid = 0;
	/* A failed step stops all further writes. There is no rollback and
	 * no reset: the mutator may still have applied its effect or the
	 * firmware may be autonomous. The engine only re-observes the real
	 * state and retains dirty=1, reporting recovery_error as -EUCLEAN
	 * when the observation succeeded or the observation errno otherwise.
	 */
	t->recovery_error = tb21j8_policy_collect(t->read, t->context,
						  &t->observed);
	if (!t->recovery_error) {
		t->observed_valid = 1;
		t->recovery_error = -EUCLEAN;
	}
	return ret;
}

int tb21j8_profile_reconcile(struct tb21j8_profile_transaction *t)
{
	int ret;

	if (!t || !t->read)
		return -EINVAL;
	t->observed_valid = 0;
	ret = tb21j8_policy_collect(t->read, t->context, &t->observed);
	t->recovery_error = ret;
	if (ret)
		return ret;
	t->observed_valid = 1;
	t->dirty = 0;
	return 0;
}

int tb21j8_profile_request_apply(struct tb21j8_profile_transaction *t,
				 const struct tb21j8_profile_request *req)
{
	int ret;

	if (!t || !t->read || !t->command || !t->sube)
		return -EINVAL;
	if (t->dirty)
		return -EBUSY;
	ret = tb21j8_profile_request_check(req);
	if (ret)
		return ret;
	t->requested = req->base >= 0 ? (enum tb21j8_profile)req->base
				      : TB21J8_PROFILE_CUSTOM;
	t->observed_valid = 0;
	t->operation_error = 0;
	t->recovery_error = 0;
	ret = tb21j8_policy_collect(t->read, t->context, &t->before);
	if (ret) {
		t->operation_error = ret;
		return ret;
	}
	t->observed = t->before;
	t->observed_valid = 1;
	return apply_initial(t, req);
}

int tb21j8_profile_apply(struct tb21j8_profile_transaction *t,
			 enum tb21j8_profile profile)
{
	struct tb21j8_profile_request request;
	struct tb21j8_profile_intent intent;
	int ret;

	if (!t || !t->read || !t->command || !t->sube)
		return -EINVAL;
	if (t->dirty)
		return -EBUSY;
	ret = tb21j8_profile_intent(profile, &intent);
	if (ret)
		return ret;
	request = (struct tb21j8_profile_request){
		.base = (int)profile,
		.vstp = TB21J8_REQUEST_KEEP, .vapm = TB21J8_REQUEST_KEEP,
		.vaqm = TB21J8_REQUEST_KEEP, .viep = TB21J8_REQUEST_KEEP,
		.vibs = TB21J8_REQUEST_KEEP, .gaming = TB21J8_REQUEST_KEEP,
		.intelligent = TB21J8_REQUEST_INTELLIGENT_KEEP,
		.sube = intent.sube,
	};
	t->requested = profile;
	t->observed_valid = 0;
	t->operation_error = 0;
	t->recovery_error = 0;
	ret = tb21j8_policy_collect(t->read, t->context, &t->before);
	if (ret) {
		t->operation_error = ret;
		return ret;
	}
	t->observed = t->before;
	t->observed_valid = 1;
	/* The canonical wrapper stays strict: any latent overlay, hidden
	 * mode or gaming state classifies CUSTOM and is never mutated. */
	if (tb21j8_profile_classify(&t->before) == TB21J8_PROFILE_CUSTOM) {
		t->operation_error = -EBUSY;
		return -EBUSY;
	}
	return apply_initial(t, &request);
}
