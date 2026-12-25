/* Gn PDP cleanup policies (Delete PDP Context toward GGSN) */

#include <osmocom/core/timer.h>
#include <osmocom/gsm/gsm23003.h>

#include <osmocom/sgsn/debug.h>
#include <osmocom/sgsn/gtp.h>
#include <osmocom/sgsn/gprs_mm_state_iu_fsm.h>
#include <osmocom/sgsn/sgsn_pdp_gn.h>
#include <osmocom/sgsn/iu_rnc.h>
#include <osmocom/sgsn/mmctx.h>
#include <osmocom/sgsn/pdpctx.h>
#include <osmocom/sgsn/sgsn.h>

#if BUILD_IU

#include <osmocom/sgsn/gprs_gmm.h>
#include <osmocom/sgsn/gprs_gmm_attach.h>
#include <osmocom/sgsn/gprs_gmm_fsm.h>
#include <osmocom/sgsn/gprs_ranap.h>
#include <osmocom/sgsn/iu_client.h>
#include <osmocom/sgsn/iu_rnc_fsm.h>
#include <osmocom/sgsn/sccp.h>
#include <time.h>

static bool mm_has_active_gn_pdp(const struct sgsn_mm_ctx *mm)
{
	struct sgsn_pdp_ctx *pdp;

	llist_for_each_entry(pdp, &mm->pdp_list, list) {
		if (pdp->ggsn && pdp->lib)
			return true;
	}
	return false;
}

static void mm_iu_unreachable_pdp_timer_cb(void *data)
{
	struct sgsn_mm_ctx *mm = data;

	LOGMMCTXP(LOGL_NOTICE, mm,
		  "PMM-IDLE unreachable timer expired, deleting PDP contexts on Gn\n");
	sgsn_mm_ctx_delete_all_pdp_gn(mm);
}

void sgsn_mm_iu_unreachable_timer_stop(struct sgsn_mm_ctx *mm)
{
	if (!mm || mm->ran_type != MM_CTX_T_UTRAN_Iu)
		return;
	osmo_timer_del(&mm->iu.unreachable_gn_pdp_timer);
}

void sgsn_mm_iu_unreachable_timer_start(struct sgsn_mm_ctx *mm)
{
	unsigned int timeout;

	if (!mm || mm->ran_type != MM_CTX_T_UTRAN_Iu)
		return;

	timeout = sgsn->cfg.iu.unreachable_pdp_timer_sec;
	if (!timeout || !mm_has_active_gn_pdp(mm))
		return;

	if (mm->iu.mm_state_fsm->state != ST_PMM_IDLE)
		return;

	osmo_timer_schedule(&mm->iu.unreachable_gn_pdp_timer, timeout, 0);
	LOGMMCTXP(LOGL_INFO, mm,
		  "Started PMM-IDLE unreachable Gn PDP timer (%u s)\n", timeout);
}

bool sgsn_mm_ctx_on_rnc(const struct sgsn_mm_ctx *mm, const struct ranap_iu_rnc *rnc)
{
	struct iu_lac_rac_entry *e;

	if (!mm || !rnc || mm->ran_type != MM_CTX_T_UTRAN_Iu)
		return false;

	if (mm->iu.ue_ctx && mm->iu.ue_ctx->rnc == rnc)
		return true;

	llist_for_each_entry(e, &rnc->lac_rac_list, entry) {
		if (osmo_rai_cmp(&e->rai, &mm->ra) == 0)
			return true;
	}
	return false;
}

static bool pdp_needs_gn_delete(const struct sgsn_pdp_ctx *pdp)
{
	return pdp && pdp->ggsn && pdp->lib && sgsn_pdp_ctx_gn_confirmed(pdp);
}

void sgsn_mm_ctx_delete_incomplete_pdp_gn(struct sgsn_mm_ctx *mm)
{
	struct sgsn_pdp_ctx *pdp, *pdp2;

	if (!mm)
		return;

	llist_for_each_entry_safe(pdp, pdp2, &mm->pdp_list, list) {
		if (pdp->state == PDP_STATE_CR_CONF || pdp->ue_pdp_active)
			continue;
		if (!pdp_needs_gn_delete(pdp))
			continue;
		LOGPDPCTXP(LOGL_NOTICE, pdp,
			   "Deleting incomplete PDP context on Gn (state=%d)\n",
			   pdp->state);
		sgsn_delete_pdp_ctx(pdp);
	}
}

void sgsn_mm_ctx_delete_all_pdp_gn(struct sgsn_mm_ctx *mm)
{
	struct sgsn_pdp_ctx *pdp, *pdp2;

	if (!mm)
		return;

	sgsn_mm_iu_unreachable_timer_stop(mm);

	llist_for_each_entry_safe(pdp, pdp2, &mm->pdp_list, list) {
		if (!pdp->ggsn || !pdp->lib)
			continue;
		/* Create PDP still in flight: GGSN address IEs are empty and
		 * libgtp Delete-PDP SEGVs on GSN address len=0. */
		if (!sgsn_pdp_ctx_gn_confirmed(pdp)) {
			LOGPDPCTXP(LOGL_NOTICE, pdp,
				   "Skip Gn delete, PDP not confirmed yet (state=%d)\n",
				   pdp->state);
			continue;
		}
		LOGPDPCTXP(LOGL_NOTICE, pdp, "Deleting PDP context on Gn\n");
		sgsn_delete_pdp_ctx(pdp);
	}

	/* Create may still be in flight. Keep the idle timer so a later
	 * confirmation is cleaned up instead of sitting forever. */
	if (mm_has_active_gn_pdp(mm))
		sgsn_mm_iu_unreachable_timer_start(mm);
}

bool sgsn_mm_iu_rnc_unavailable(const struct sgsn_mm_ctx *mm)
{
	struct ranap_iu_rnc *rnc;
	bool matched = false;

	if (!mm || mm->ran_type != MM_CTX_T_UTRAN_Iu)
		return false;

	if (mm->iu.ue_ctx && mm->iu.ue_ctx->rnc) {
		rnc = mm->iu.ue_ctx->rnc;
		return !rnc->fi || rnc->fi->state != IU_RNC_ST_READY;
	}

	llist_for_each_entry(rnc, &sgsn->rnc_list, entry) {
		if (!sgsn_mm_ctx_on_rnc(mm, rnc))
			continue;
		matched = true;
		if (rnc->fi && rnc->fi->state == IU_RNC_ST_READY)
			return false;
	}
	return matched;
}

extern struct sgsn_mm_ctx *sgsn_mm_ctx_free_watch;
extern bool sgsn_mm_ctx_free_watch_hit;

static void sgsn_mm_iu_handle_rnc_loss(struct sgsn_mm_ctx *mm)
{
	struct osmo_fsm_inst *fi;
	struct sgsn_mm_ctx *prev_watch = sgsn_mm_ctx_free_watch;
	bool prev_hit = sgsn_mm_ctx_free_watch_hit;

	if (!mm || mm->ran_type != MM_CTX_T_UTRAN_Iu)
		return;

	/* Aborting an attach in progress discards the MS and frees mm (seen
	 * 2026-12-16: SEGV in sgsn_mm_ctx_delete_all_pdp_gn() reading the
	 * freed mm->pdp_list after an STP restart made the RNC unreachable).
	 * Watch mm and stop as soon as any step freed it. */
	sgsn_mm_ctx_free_watch = mm;
	sgsn_mm_ctx_free_watch_hit = false;

	gmm_att_req_abort_on_iu_loss(mm);
	if (sgsn_mm_ctx_free_watch_hit)
		goto out;

	sgsn_mm_iu_unreachable_timer_stop(mm);
	fi = mm->iu.mm_state_fsm;

	if (fi && fi->state == ST_PMM_CONNECTED) {
		/* Iu is gone: PMM-IDLE. iu_release policy may Update GTP; rnc_loss
		 * delete-gn below overrides that toward the GGSN (TS 23.060). */
		osmo_fsm_inst_dispatch(fi, E_PMM_PS_CONN_RELEASE, NULL);
	} else {
		sgsn_mm_ctx_iu_ranap_free(mm);
	}
	if (sgsn_mm_ctx_free_watch_hit)
		goto out;

	if (sgsn->cfg.iu.rnc_loss_pdp == SGSN_RNC_LOSS_PDP_DELETE_GN)
		sgsn_mm_ctx_delete_all_pdp_gn(mm);
out:
	sgsn_mm_ctx_free_watch = prev_watch;
	sgsn_mm_ctx_free_watch_hit = prev_hit;
}

void sgsn_rnc_handle_ps_loss(struct ranap_iu_rnc *rnc)
{
	struct ranap_ue_conn_ctx *ue, *ue2;
	struct sgsn_mm_ctx *mm, *mm2;

	if (!rnc)
		return;

	LOG_RNC(rnc, LOGL_NOTICE, "RNC unreachable, releasing PS sessions for served UEs\n");

	/* Connected UEs with active Iu on this RNC. PS_CONN_RELEASE may free ue. */
	llist_for_each_entry_safe(ue, ue2, &sgsn->sccp.scu_iups->ue_conn_ctx_list, list) {
		if (ue->rnc != rnc)
			continue;
		mm = sgsn_mm_ctx_by_ue_ctx(ue);
		if (mm)
			sgsn_mm_iu_handle_rnc_loss(mm);
	}

	/* PMM-IDLE UEs last served in this RNC's routing area(s). */
	llist_for_each_entry_safe(mm, mm2, &sgsn->mm_list, list) {
		if (!sgsn_mm_ctx_on_rnc(mm, rnc))
			continue;
		if (mm->iu.ue_ctx && mm->iu.ue_ctx->rnc == rnc)
			continue;
		sgsn_mm_iu_handle_rnc_loss(mm);
	}
}

void sgsn_mm_iu_unreachable_timer_init(struct sgsn_mm_ctx *mm)
{
	if (!mm)
		return;
	osmo_timer_setup(&mm->iu.unreachable_gn_pdp_timer,
			 mm_iu_unreachable_pdp_timer_cb, mm);
}

static void sgsn_iu_sweep_orphan_pdp(void)
{
	struct sgsn_pdp_ctx *pdp, *pdp2;

	llist_for_each_entry_safe(pdp, pdp2, &sgsn->pdp_list, g_list) {
		if (pdp->mm || pdp->lib)
			continue;
		LOGPDPCTXP(LOGL_NOTICE, pdp,
			   "Freeing orphan PDP context without GTP handle\n");
		sgsn_pdp_ctx_free(pdp);
	}
}

void sgsn_iu_ctx_cleanup_tick(void)
{
	struct sgsn_mm_ctx *mm, *mm2;
	struct timespec now_tp;
	time_t now, max_age;
	int rc;

	rc = osmo_clock_gettime(CLOCK_MONOTONIC, &now_tp);
	if (rc < 0)
		return;
	now = now_tp.tv_sec;
	max_age = gprs_max_time_to_idle();

	sgsn_iu_sweep_orphan_pdp();

	llist_for_each_entry_safe(mm, mm2, &sgsn->mm_list, list) {
		time_t age;

		if (mm->ran_type != MM_CTX_T_UTRAN_Iu)
			continue;

		if (!mm->last_seen)
			mm->last_seen = now;

		if (mm->iu.mm_state_fsm &&
		    mm->iu.mm_state_fsm->state == ST_PMM_IDLE &&
		    mm_has_active_gn_pdp(mm) &&
		    !osmo_timer_pending(&mm->iu.unreachable_gn_pdp_timer))
			sgsn_mm_iu_unreachable_timer_start(mm);

		if (!mm->iu.mm_state_fsm ||
		    mm->iu.mm_state_fsm->state != ST_PMM_IDLE)
			continue;

		age = now - mm->last_seen;
		if (age > max_age || age < 0) {
			LOGMMCTXP(LOGL_NOTICE, mm,
				  "Iu MM inactivity timeout, age %d s, implicit detach\n",
				  (int)age);
			gsm0408_gprs_access_cancelled(mm, SGSN_ERROR_CAUSE_NONE);
		}
	}
}

#endif /* BUILD_IU */
