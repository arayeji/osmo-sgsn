/* TS 23.060 § 6.1.2 Mobility Management States (Iu mode) */
/*
 * (C) 2019 by sysmocom - s.f.m.c. GmbH <info@sysmocom.de>
 * All Rights Reserved
 *
 * SPDX-License-Identifier: AGPL-3.0+
 *
 * Author: Pau Espin Pedrol <pespin@sysmocom.de>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#include <arpa/inet.h>

#include <osmocom/core/tdef.h>

#include <osmocom/sgsn/gprs_mm_state_iu_fsm.h>

#include <osmocom/sgsn/debug.h>
#include <osmocom/sgsn/sgsn.h>
#include <osmocom/sgsn/gprs_ranap.h>
#include <osmocom/sgsn/gtp.h>
#include <osmocom/sgsn/gtp_ggsn.h>
#include <osmocom/sgsn/pdpctx.h>
#include <osmocom/sgsn/mmctx.h>
#include <osmocom/sgsn/sgsn_pdp_gn.h>

#define X(s) (1 << (s))

static const struct osmo_tdef_state_timeout mm_state_iu_fsm_timeouts[32] = {
	[ST_PMM_DETACHED] = { },
	[ST_PMM_CONNECTED] = { },
	[ST_PMM_IDLE] = { },
};

#define mm_state_iu_fsm_state_chg(fi, NEXT_STATE) \
	osmo_tdef_fsm_inst_state_chg(fi, NEXT_STATE, mm_state_iu_fsm_timeouts, sgsn->cfg.T_defs, -1)


static void pdpctx_change_gtpu_endpoint_to_sgsn(const struct sgsn_mm_ctx *mm_ctx, struct sgsn_pdp_ctx *pdp)
{
	char buf[INET_ADDRSTRLEN];
	LOGMMCTXP(LOGL_INFO, mm_ctx, "Changing GTP-U endpoints %s/0x%08x -> %s/0x%08x\n",
			sgsn_gtp_ntoa(&pdp->lib->gsnlu), pdp->lib->teid_own,
			inet_ntop(AF_INET, &sgsn->cfg.gtp_listenaddr.sin_addr, buf, sizeof(buf)),
			pdp->sgsn_teid_own);
	pdp->lib->gsnlu.l = sizeof(sgsn->cfg.gtp_listenaddr.sin_addr);
	memcpy(pdp->lib->gsnlu.v, &sgsn->cfg.gtp_listenaddr.sin_addr,
	       sizeof(sgsn->cfg.gtp_listenaddr.sin_addr));
	pdp->lib->teid_own = pdp->sgsn_teid_own;
	/* Disable Direct Tunnel Flags DTI. Other flags make no sense here, so also set to 0. */
	pdp->lib->dir_tun_flags.l = 1;
	pdp->lib->dir_tun_flags.v[0] = 0x00;
}

static void mmctx_change_gtpu_endpoints_to_sgsn(struct sgsn_mm_ctx *mm_ctx, struct sgsn_pdp_ctx *pdp_skip_gtp_upd_req)
{
	struct sgsn_pdp_ctx *pdp;
	llist_for_each_entry(pdp, &mm_ctx->pdp_list, list) {
		if (!pdp->ggsn || !pdp->lib || pdp->state != PDP_STATE_CR_CONF)
			continue;
		pdpctx_change_gtpu_endpoint_to_sgsn(mm_ctx, pdp);
		if (pdp != pdp_skip_gtp_upd_req)
			gtp_update_context(pdp->ggsn->gsn, pdp->lib, pdp, &pdp->lib->hisaddr0);
	}
}

static void st_pmm_detached(struct osmo_fsm_inst *fi, uint32_t event, void *data)
{
	switch(event) {
	case E_PMM_PS_CONN_RELEASE:
		break;
	case E_PMM_PS_ATTACH:
		mm_state_iu_fsm_state_chg(fi, ST_PMM_CONNECTED);
		break;
	case E_PMM_PS_DETACH:
		break;
	case E_PMM_RX_GGSN_GTPU_DT_EI:
		/* This should in general not happen, since Direct Tunnel is not
		 * enabled during PMM-IDLE, but there may be a race condition of
		 * packets/events, so simply ignore it. */
		break;
	}
}

static void st_pmm_connected(struct osmo_fsm_inst *fi, uint32_t event, void *data)
{
	struct sgsn_mm_ctx *ctx = fi->priv;
	struct sgsn_pdp_ctx *pctx;

	switch(event) {
	case E_PMM_PS_CONN_ESTABLISH:
		break;
	case E_PMM_PS_CONN_RELEASE:
		sgsn_mm_ctx_iu_ranap_free(ctx);
		mm_state_iu_fsm_state_chg(fi, ST_PMM_IDLE);
		/* Activation never reached the UE: do not keep a GGSN tunnel. */
		sgsn_mm_ctx_delete_incomplete_pdp_gn(ctx);
		if (sgsn->cfg.iu.iu_release_pdp == SGSN_IU_RELEASE_PDP_DELETE_GN) {
			LOGMMCTXP(LOGL_NOTICE, ctx,
				  "Iu release: deleting PDP contexts on Gn (policy delete-gn)\n");
			sgsn_mm_ctx_delete_all_pdp_gn(ctx);
		} else {
			mmctx_change_gtpu_endpoints_to_sgsn(ctx, NULL);
		}
		sgsn_mm_iu_unreachable_timer_start(ctx);
		break;
	case E_PMM_PS_DETACH:
		sgsn_mm_iu_unreachable_timer_stop(ctx);
		sgsn_mm_ctx_iu_ranap_release_free(ctx, NULL);
		mm_state_iu_fsm_state_chg(fi, ST_PMM_DETACHED);
		break;
	case E_PMM_RA_UPDATE:
		break;
	case E_PMM_RX_GGSN_GTPU_DT_EI:
		/* GTPU Direct Tunnel (RNC<->GGSN): GGSN Received Error Indication when transmitting DL data*/
		pctx = (struct sgsn_pdp_ctx *)data;
		sgsn_mm_ctx_iu_ranap_free(ctx);
		mm_state_iu_fsm_state_chg(fi, ST_PMM_IDLE);
		if (sgsn->cfg.iu.iu_release_pdp == SGSN_IU_RELEASE_PDP_DELETE_GN) {
			sgsn_mm_ctx_delete_all_pdp_gn(ctx);
		} else {
			mmctx_change_gtpu_endpoints_to_sgsn(ctx, pctx);
		}
		sgsn_mm_iu_unreachable_timer_start(ctx);
		break;
	}
}

static void st_pmm_idle(struct osmo_fsm_inst *fi, uint32_t event, void *data)
{
	struct sgsn_mm_ctx *ctx = fi->priv;

	switch(event) {
	case E_PMM_PS_ATTACH:
	case E_PMM_PS_CONN_ESTABLISH:
	case E_PMM_RA_UPDATE:
		sgsn_mm_iu_unreachable_timer_stop(ctx);
		mm_state_iu_fsm_state_chg(fi, ST_PMM_CONNECTED);
		/* GTP Create may have succeeded while Iu was already released. */
		sgsn_mm_ctx_iu_activate_rabs(ctx);
		break;
	case E_PMM_PS_CONN_RELEASE:
		break;
	case E_PMM_PS_DETACH:
		sgsn_mm_iu_unreachable_timer_stop(ctx);
		mm_state_iu_fsm_state_chg(fi, ST_PMM_DETACHED);
		break;
	case E_PMM_RX_GGSN_GTPU_DT_EI:
		/* This should in general not happen, since Direct Tunnel is not
		 * enabled during PMM-IDLE, but there may be a race condition of
		 * packets/events, so simply ignore it. */
		break;
	}
}

static struct osmo_fsm_state mm_state_iu_fsm_states[] = {
	[ST_PMM_DETACHED] = {
		.in_event_mask = X(E_PMM_PS_ATTACH) |
				 X(E_PMM_PS_DETACH) |
				 X(E_PMM_PS_CONN_RELEASE) |
				 X(E_PMM_RX_GGSN_GTPU_DT_EI),
		.out_state_mask = X(ST_PMM_CONNECTED),
		.name = "Detached",
		.action = st_pmm_detached,
	},
	[ST_PMM_CONNECTED] = {
		.in_event_mask =
			X(E_PMM_PS_CONN_RELEASE) |
			X(E_PMM_PS_CONN_ESTABLISH) |
			X(E_PMM_RA_UPDATE) |
			X(E_PMM_PS_DETACH) |
			X(E_PMM_RX_GGSN_GTPU_DT_EI),
		.out_state_mask = X(ST_PMM_DETACHED) | X(ST_PMM_IDLE),
		.name = "Connected",
		.action = st_pmm_connected,
	},
	[ST_PMM_IDLE] = {
		.in_event_mask =
			X(E_PMM_PS_DETACH) |
			X(E_PMM_PS_CONN_ESTABLISH) |
			X(E_PMM_PS_ATTACH) |
			X(E_PMM_RA_UPDATE) |
			X(E_PMM_PS_CONN_RELEASE) |
			X(E_PMM_RX_GGSN_GTPU_DT_EI),
		.out_state_mask = X(ST_PMM_DETACHED) | X(ST_PMM_CONNECTED),
		.name = "Idle",
		.action = st_pmm_idle,
	},
};

const struct value_string mm_state_iu_fsm_event_names[] = {
	OSMO_VALUE_STRING(E_PMM_PS_ATTACH),
	OSMO_VALUE_STRING(E_PMM_PS_CONN_RELEASE),
	OSMO_VALUE_STRING(E_PMM_PS_CONN_ESTABLISH),
	OSMO_VALUE_STRING(E_PMM_PS_DETACH),
	OSMO_VALUE_STRING(E_PMM_RA_UPDATE),
	OSMO_VALUE_STRING(E_PMM_RX_GGSN_GTPU_DT_EI),
	{ 0, NULL }
};

struct osmo_fsm mm_state_iu_fsm = {
	.name = "MM_STATE_Iu",
	.states = mm_state_iu_fsm_states,
	.num_states = ARRAY_SIZE(mm_state_iu_fsm_states),
	.event_names = mm_state_iu_fsm_event_names,
	.log_subsys = DMM,
};

static __attribute__((constructor)) void mm_state_iu_fsm_init(void)
{
	OSMO_ASSERT(osmo_fsm_register(&mm_state_iu_fsm) == 0);
}
