/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

#include <netinet/in.h>
#include <netinet/sctp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "common/utils/alg/find.h"
#include "common/utils/alg/foreach.h"
#include "RRC/NR/nr_rrc_proto.h"
#include "T.h"
#include "as_message.h"
#include "assertions.h"
#include "common/ran_context.h"
#include "common/utils/T/T.h"
#include "rrc_gNB_UE_context.h"
#include "rrc_gNB_du.h"
#include "e1ap_messages_types.h"
#include "intertask_interface.h"
#include "nr_rrc_defs.h"
#include "openair2/F1AP/f1ap_ids.h"
#include "rrc_messages_types.h"
#include "tree.h"
#include "e1ap_interface_management.h"
#include "rrc_gNB_NGAP.h"
#include "rrc_cell_management.h"
#include "rrc_gNB_cuup_reloc.h"

static int cuup_compare(const nr_rrc_cuup_container_t *a, const nr_rrc_cuup_container_t *b)
{
  if (a->assoc_id > b->assoc_id)
    return 1;
  if (a->assoc_id == b->assoc_id)
    return 0;
  return -1; /* a->assoc_id < b->assoc_id */
}

/* Tree management functions.
 *
 * Note the key: gNB-CU-UPs are held by SCTP association, not by gNB-CU-UP ID.
 * The association is what every other layer works with -- a UE is bound to one
 * (f1_ue_data_t::e1_assoc_id), E1 messages are sent on one, and an incoming E1
 * message is attributed to one. The gNB-CU-UP ID only lives inside the stored
 * E1 Setup Request, so looking a gNB-CU-UP up by ID means walking the tree; see
 * rrc_get_cuup_id_by_assoc() and rrc_select_other_cuup_for_ue() below, the only
 * two places that need it, both off the data path. */
RB_GENERATE/*_STATIC*/(rrc_cuup_tree, nr_rrc_cuup_container_t, entries, cuup_compare);

static const nr_rrc_cuup_container_t *select_cuup_slice(const struct rrc_cuup_tree *t,
                                                        const gNB_RRC_UE_t *ue,
                                                        int sst,
                                                        int sd,
                                                        sctp_assoc_t exclude_assoc)
{
  nr_rrc_cuup_container_t *second_best_match = NULL; /* if no NSSAI matches exactly */
  nr_rrc_cuup_container_t *cuup = NULL;
  RB_FOREACH(cuup, rrc_cuup_tree, (struct rrc_cuup_tree *)t) {
    if (exclude_assoc != 0 && cuup->assoc_id == exclude_assoc)
      continue; /* caller wants a CU-UP other than this one (relocation) */
    e1ap_setup_req_t *sr = cuup->setup_req;
    for (int p = 0; p < sr->supported_plmns; ++p) {
      /* actually we should also check that the PLMN selected by the UE matches */
      for (int s = 0; s < sr->plmn[p].supported_slices; ++s) {
        e1ap_nssai_t *nssai = &sr->plmn[p].slice[s];
        if (nssai->sst == sst && nssai->sd == sd) {
          LOG_UE_EVENT(ue, "selecting CU-UP ID %ld based on exact NSSAI match (%d:0x%06x)\n", sr->gNB_cu_up_id, sst, sd);
          return cuup; /* exact match */
        } else if (nssai->sst == sst && second_best_match == NULL) {
          LOG_UE_EVENT(ue, "second best match: CU-UP ID %ld matches SST %d\n", sr->gNB_cu_up_id, sst);
          second_best_match = cuup; /* only the SST matches -> "good enough" */
        }
      }
    }
  }
  return second_best_match;
}

static const nr_rrc_cuup_container_t *select_cuup_round_robin(size_t n_t,
                                                              const struct rrc_cuup_tree *t,
                                                              const gNB_RRC_UE_t *ue,
                                                              sctp_assoc_t exclude_assoc)
{
  /* pick the CU-UP following a "round-robin" fashion: select CU-UP M = RRC UE
   * ID % N with N number of CU-UPs */
  int m = (ue->rrc_ue_id - 1) % n_t;
  nr_rrc_cuup_container_t *cuup = NULL;
  RB_FOREACH(cuup, rrc_cuup_tree, (struct rrc_cuup_tree *)t) {
    if (exclude_assoc != 0 && cuup->assoc_id == exclude_assoc)
      continue;
    if (m == 0) {
      LOG_W(RRC, "round-robin match: select CU-UP ID %ld (no NSSAI match)\n", cuup->setup_req->gNB_cu_up_id);
      return cuup;
    }
    m--;
  }
  /* this should not happen: no CU-UP available? */
  return NULL;
}

/** @brief Pick a CU-UP for this UE: exact NSSAI match, then same SST, then
 * round-robin, then the first one. A non-zero exclude_assoc is never returned,
 * which is what an inter-CU-UP relocation needs to find a *different* CU-UP.
 * Selection only; the caller decides whether to bind the UE to the result. */
static const nr_rrc_cuup_container_t *select_cuup(const gNB_RRC_INST *rrc,
                                                  const gNB_RRC_UE_t *ue,
                                                  int sst,
                                                  int sd,
                                                  sctp_assoc_t exclude_assoc)
{
  if (RB_EMPTY(&rrc->cuups))
    return NULL;

  const nr_rrc_cuup_container_t *selected = NULL;
  if (sst != 0) /* only do if there is slice information */
    selected = select_cuup_slice(&rrc->cuups, ue, sst, sd, exclude_assoc);
  if (selected == NULL) /* nothing found yet */
    selected = select_cuup_round_robin(rrc->num_cuups, &rrc->cuups, ue, exclude_assoc);
  if (selected == NULL && exclude_assoc == 0)
    selected = RB_ROOT(&rrc->cuups);
  return selected;
}

bool is_cuup_associated(gNB_RRC_INST *rrc)
{
  nr_rrc_cuup_container_t *cuup = NULL;
  RB_FOREACH(cuup, rrc_cuup_tree, &rrc->cuups) {
    return true;
  }
  LOG_W(NR_RRC, "no CU-UP associated to CU-CP\n");
  return false;
}

bool ue_associated_to_cuup(const gNB_RRC_UE_t *ue)
{
  f1_ue_data_t ue_data = cu_get_f1_ue_data(ue->rrc_ue_id);
  return ue_data.e1_assoc_id != 0;
}

sctp_assoc_t get_existing_cuup_for_ue(const gNB_RRC_UE_t *ue)
{
  f1_ue_data_t ue_data = cu_get_f1_ue_data(ue->rrc_ue_id);
  AssertFatal(ue_data.e1_assoc_id != 0, "UE %d should be associated to CU-UP, but is not\n", ue->rrc_ue_id);
  LOG_D(RRC, "UE %d using CU-UP assoc_id %d\n", ue->rrc_ue_id, ue_data.e1_assoc_id);
  return ue_data.e1_assoc_id;
}

sctp_assoc_t get_new_cuup_for_ue(const gNB_RRC_INST *rrc, const gNB_RRC_UE_t *ue, int sst, int sd)
{
  /* check if there is already a UE associated */
  f1_ue_data_t ue_data = cu_get_f1_ue_data(ue->rrc_ue_id);
  if (ue_data.e1_assoc_id != 0) {
    LOG_I(RRC, "UE %d using CU-UP assoc_id %d\n", ue->rrc_ue_id, ue_data.e1_assoc_id);
    return ue_data.e1_assoc_id;
  }

  /* it is zero -> no CUUP for this UE yet, get the (only) CU-UP that is
   * connected */
  if (RB_EMPTY(&rrc->cuups)) {
    LOG_W(RRC, "no CU-UPs connected: UE %d cannot have a DRB\n", ue->rrc_ue_id);
    return 0; /* no CUUP connected */
  }

  const nr_rrc_cuup_container_t *selected = select_cuup(rrc, ue, sst, sd, 0);
  AssertFatal(selected != NULL, "logic error: could not select CU-UP, is one connected?\n");

  /* update the association for the UE so it will be picked up later */
  ue_data.e1_assoc_id = selected->assoc_id;
  bool success = cu_update_f1_ue_data(ue->rrc_ue_id, &ue_data);
  DevAssert(success);
  LOG_I(RRC, "UE %d associating to CU-UP assoc_id %d out of %ld CU-UPs\n", ue->rrc_ue_id, ue_data.e1_assoc_id, rrc->num_cuups);

  return ue_data.e1_assoc_id;
}

/* CU-CP Functions */

/**
 * @brief Trigger E1AP Setup Failure on CU-CP
*/
static void e1ap_setup_failure(sctp_assoc_t assoc_id, uint64_t transac_id, e1ap_cause_t cause)
{
  MessageDef *msg_p = itti_alloc_new_message(TASK_RRC_GNB, 0, E1AP_SETUP_FAIL);
  msg_p->ittiMsgHeader.originInstance = assoc_id;
  e1ap_setup_fail_t *setup_fail = &E1AP_SETUP_FAIL(msg_p);
  setup_fail->transac_id = transac_id;
  setup_fail->cause = cause;
  LOG_I(NR_RRC, "Triggering E1AP Setup Failure for transac_id %ld, assoc_id %ld\n",
        transac_id,
        msg_p->ittiMsgHeader.originInstance);
  itti_send_msg_to_task(TASK_CUCP_E1, 0 /*unused by callee*/, msg_p);
}

static bool has_assoc_id(const void *vval, const void *vit)
{
  sctp_assoc_t val = *(sctp_assoc_t *)vval;
  sctp_assoc_t it = *(sctp_assoc_t *)vit;
  return val == it;
}

/* @brief Remove RRC UE contexts of UE without E1 connection.
 *
 * 38.463 sec 8.2.3. says that "[E1 Setup] procedure also re-initialises the
 * E1AP UE-related contexts (if any) and erases all related signalling
 * connections in the two nodes like a Reset procedure would do.". If the CU-UP
 * reconnects, it's previous UE contexts are here, but not associated. To
 * fulfil the above, we simply free all UE contexts that don't have a CU-UP,
 * and send a F1 Reset message to the corresponding DU(s), following the fact
 * that (38.473 sec 8.2.1.2.1) "a failure at the gNB-CU [...] has resulted in
 * the loss of some or all transaction reference information[...] a RESET
 * message shall be sent to the gNB-DU.". This might be overarching in that UEs
 * that are in the process of connecting or that are on another DU might be
 * affected by that reset procedure as well; we suppose they will connect later
 * again. */
static void remove_unassociated_e1_connections(gNB_RRC_INST *rrc)
{
  seq_arr_t affected_du;
  seq_arr_init(&affected_du, sizeof(sctp_assoc_t));
  seq_arr_t ue_context_to_remove;
  seq_arr_init(&ue_context_to_remove, sizeof(rrc_gNB_ue_context_t *));

  rrc_gNB_ue_context_t *ue_context_p = NULL;
  RB_FOREACH(ue_context_p, rrc_nr_ue_tree_s, &rrc->rrc_ue_head) {
    gNB_RRC_UE_t *UE = &ue_context_p->ue_context;
    uint32_t ue_id = UE->rrc_ue_id;
    if (ue_associated_to_cuup(UE))
      continue;
    f1_ue_data_t ue_data = cu_get_f1_ue_data(ue_id);
    elm_arr_t ret = find_if(&affected_du, &ue_data.du_assoc_id, has_assoc_id);
    if (!ret.found)
      seq_arr_push_back(&affected_du, &ue_data.du_assoc_id, sizeof(ue_data.du_assoc_id));

    /* remove UE context: we store the pointer, so pass pointer to ue_context_p */
    seq_arr_push_back(&ue_context_to_remove, &ue_context_p, sizeof(ue_context_p));
    LOG_I(NR_RRC, "remove E1-unassociated UE context ID %d\n", ue_id);
  }

  for (int i = 0; i < seq_arr_size(&ue_context_to_remove); ++i) {
    /* we retrieve a pointer (=iterator) to the UE context pointer
     * (ue_context_p), so dereference once */
    rrc_gNB_ue_context_t *p = *(rrc_gNB_ue_context_t **)seq_arr_at(&ue_context_to_remove, i);
    ngap_cause_t cause = {.type = NGAP_CAUSE_RADIO_NETWORK, .value = NGAP_CAUSE_RADIO_NETWORK_RADIO_CONNECTION_WITH_UE_LOST};
    rrc_gNB_send_NGAP_UE_CONTEXT_RELEASE_REQ(0, p, cause);
    rrc_remove_ue(rrc, p);
  }
  seq_arr_free(&ue_context_to_remove, NULL);

  for (int i = 0; i < seq_arr_size(&affected_du); ++i) {
    void *it = seq_arr_at(&affected_du, i);
    sctp_assoc_t du_assoc_id = *(sctp_assoc_t *)it;
    LOG_W(NR_RRC, "trigger F1 reset on DU %d due to E1 connection loss\n", du_assoc_id);
    trigger_f1_reset(rrc, du_assoc_id);
  }
  seq_arr_free(&affected_du, NULL);
}

/**
 * @brief E1AP Setup Request processing on CU-CP
*/
int rrc_gNB_process_e1_setup_req(sctp_assoc_t assoc_id, const e1ap_setup_req_t *req)
{
  AssertFatal(req->supported_plmns <= PLMN_LIST_MAX_SIZE, "Supported PLMNs is more than PLMN_LIST_MAX_SIZE\n");
  gNB_RRC_INST *rrc = RC.nrrrc[0];

  nr_rrc_cuup_container_t *c = NULL;
  RB_FOREACH(c, rrc_cuup_tree, &rrc->cuups) {
    if (req->gNB_cu_up_id == c->setup_req->gNB_cu_up_id) {
      LOG_E(NR_RRC,
            "Connecting CU-UP ID %ld name %s (assoc_id %d) has same ID as existing CU-UP ID %ld name %s (assoc_id %d)\n",
            req->gNB_cu_up_id,
            req->gNB_cu_up_name,
            assoc_id,
            c->setup_req->gNB_cu_up_id,
            c->setup_req->gNB_cu_up_name,
            c->assoc_id);
      e1ap_cause_t cause = { .type = E1AP_CAUSE_RADIO_NETWORK, .value = E1AP_RADIO_CAUSE_UNKNOWN_ALREADY_ALLOCATED_GNB_CU_UP_UE_E1AP_ID};
      e1ap_setup_failure(assoc_id, req->transac_id, cause);
      return -1;
    }
  }

  for (int i = 0; i < req->supported_plmns; i++) {
    const PLMN_ID_t *id = &req->plmn[i].id;
    if (rrc->configuration.plmn[i].mcc != id->mcc || rrc->configuration.plmn[i].mnc != id->mnc) {
      LOG_E(NR_RRC,
            "PLMNs received from CUUP (mcc:%d, mnc:%d) did not match with PLMNs in RRC (mcc:%d, mnc:%d)\n",
            id->mcc,
            id->mnc,
            rrc->configuration.plmn[i].mcc,
            rrc->configuration.plmn[i].mnc);
      e1ap_cause_t cause = { .type = E1AP_CAUSE_RADIO_NETWORK, .value = E1AP_RADIO_CAUSE_OTHER};
      e1ap_setup_failure(assoc_id, req->transac_id, cause);
      return -1;
    }
  }

  LOG_I(NR_RRC, "Accepting new CU-UP ID %ld name %s (assoc_id %d)\n", req->gNB_cu_up_id, req->gNB_cu_up_name, assoc_id);
  nr_rrc_cuup_container_t *cuup = malloc_or_fail(sizeof(*cuup));
  cuup->setup_req = malloc_or_fail(sizeof(*cuup->setup_req));
  *cuup->setup_req = cp_e1ap_cuup_setup_request(req);
  cuup->assoc_id = assoc_id;
  RB_INSERT(rrc_cuup_tree, &rrc->cuups, cuup);
  rrc->num_cuups++;

  /* A CU-UP that lost E1 and came back (restart of the association, or a
   * checkpoint/restore of its container) still holds the bearer contexts of
   * the UEs it served: rebind those UEs to the new association. */
  rrc_gNB_ue_context_t *ue_p = NULL;
  RB_FOREACH (ue_p, rrc_nr_ue_tree_s, &rrc->rrc_ue_head) {
    gNB_RRC_UE_t *UE = &ue_p->ue_context;
    if (!UE->cuup_lost || UE->lost_cuup_id != req->gNB_cu_up_id)
      continue;
    f1_ue_data_t ue_data = cu_get_f1_ue_data(UE->rrc_ue_id);
    if (ue_data.e1_assoc_id != 0)
      continue;
    ue_data.e1_assoc_id = assoc_id;
    bool ok = cu_update_f1_ue_data(UE->rrc_ue_id, &ue_data);
    DevAssert(ok);
    UE->cuup_lost = false;
    LOG_I(NR_RRC, "UE %d: rebound to returning CU-UP ID %ld (assoc_id %d)\n", UE->rrc_ue_id, req->gNB_cu_up_id, assoc_id);
  }

  remove_unassociated_e1_connections(rrc);

  MessageDef *msg_p = itti_alloc_new_message(TASK_RRC_GNB, 0, E1AP_SETUP_RESP);
  msg_p->ittiMsgHeader.originInstance = assoc_id;
  e1ap_setup_resp_t *resp = &E1AP_SETUP_RESP(msg_p);
  resp->transac_id = req->transac_id;
  itti_send_msg_to_task(TASK_CUCP_E1, 0, msg_p);

  return 0;
}

/* @brief invalidate (remove) all E1 assoc ID from UE contexts belonging to this CU-UP */
static void invalidate_cuup_connections(gNB_RRC_INST *rrc, sctp_assoc_t e1_assoc_id)
{
  /* remember which CU-UP this was, so its UEs can be rebound if it comes back */
  nr_rrc_cuup_container_t key = {.assoc_id = e1_assoc_id};
  const nr_rrc_cuup_container_t *lost = RB_FIND(rrc_cuup_tree, &rrc->cuups, &key);
  const bool have_id = lost != NULL && lost->setup_req != NULL;
  const uint64_t lost_id = have_id ? lost->setup_req->gNB_cu_up_id : 0;
  rrc_gNB_ue_context_t *ue_context_p = NULL;
  RB_FOREACH(ue_context_p, rrc_nr_ue_tree_s, &rrc->rrc_ue_head) {
    gNB_RRC_UE_t *UE = &ue_context_p->ue_context;
    uint32_t ue_id = UE->rrc_ue_id;
    /* A relocation that involves this CU-UP cannot go on. This runs before the
     * check below because the UE may be bound to the *other* CU-UP of the pair,
     * and because it may rebind the UE to a CU-UP that is still up. */
    nr_rrc_cuup_reloc_cuup_lost(rrc, UE, e1_assoc_id);
    f1_ue_data_t ue_data = cu_get_f1_ue_data(ue_id);
    if (ue_data.e1_assoc_id != e1_assoc_id)
      continue; /* UE is on another CU-UP */

    ue_data.e1_assoc_id = 0;
    bool success = cu_update_f1_ue_data(ue_id, &ue_data);
    DevAssert(success);
    UE->cuup_lost = have_id;
    UE->lost_cuup_id = lost_id;
    LOG_W(NR_RRC, "CU-UP %d of UE %d is gone (CU-UP ID %lu kept for rebinding)\n", e1_assoc_id, ue_id, lost_id);
  }
}

/**
 * @brief RRC Processing of the indication of E1 connection loss on CU-CP
*/
void rrc_gNB_process_e1_lost_connection(gNB_RRC_INST *rrc, sctp_assoc_t assoc_id)
{
  LOG_I(NR_RRC, "Received E1 connection loss indication on RRC\n");
  AssertFatal(assoc_id != 0, "illegal assoc_id == 0: should be -1 (monolithic) or >0 (split)\n");
  invalidate_cuup_connections(rrc, assoc_id);
  nr_rrc_cuup_container_t e = {.assoc_id = assoc_id};
  nr_rrc_cuup_container_t *cuup = RB_FIND(rrc_cuup_tree, &rrc->cuups, &e);
  if (cuup == NULL) {
    LOG_W(NR_RRC, "CU-UP for assoc_id %d not found!\n", assoc_id);
    return;
  }
  if (cuup->setup_req != NULL) {
    e1ap_setup_req_t *req = cuup->setup_req;
    LOG_I(NR_RRC, "releasing CU-UP %s on assoc_id %d\n", req->gNB_cu_up_name, assoc_id);
    free_e1ap_cuup_setup_request(cuup->setup_req);
    free(cuup->setup_req);
  }
  nr_rrc_cuup_container_t *removed = RB_REMOVE(rrc_cuup_tree, &rrc->cuups, cuup);
  // Free relevant CU-UP structures
  free(cuup);
  DevAssert(removed != NULL);
  rrc->num_cuups--;
}

void dump_cu_info(const gNB_RRC_INST *rrc, FILE *f){
  fprintf(f, "gNB-CU RRC instance at %u\n", rrc->node_id);
  fprintf(f, "Node name: %s\n", rrc->node_name ? rrc->node_name : "not set");
  fprintf(f, "CUCP PLMNs served:\n");
  for (int j = 0; j < rrc->configuration.num_plmn; j++) {
    fprintf(f, "  PLMN %03d.%0*d\n",
            rrc->configuration.plmn[j].mcc,
            rrc->configuration.plmn[j].mnc_digit_length,
            rrc->configuration.plmn[j].mnc);
  }
  fprintf(f, "%ld connected CUUPs \n", rrc->num_cuups);
  int i = 1;
  nr_rrc_cuup_container_t *cuup = NULL;
  RB_FOREACH(cuup, rrc_cuup_tree, &((gNB_RRC_INST *)rrc)->cuups){
    const e1ap_setup_req_t *sr = cuup->setup_req;
    fprintf(f, "[%d] CUUP ID %ld (%s) ", i++, sr->gNB_cu_up_id, sr->gNB_cu_up_name);
    if (cuup->assoc_id == -1) {
      fprintf(f, "integrated CU");
    } else {
      fprintf(f, "assoc_id %d", cuup->assoc_id);
    }
    for (int j = 0; j < sr->supported_plmns; j++){
    fprintf(f, "  PLMN supported %03d.%0*d\n",
            sr->plmn[j].id.mcc,
            sr->plmn[j].id.mnc_digit_length,
            sr->plmn[j].id.mnc);
      for (int k = 0; k < sr->plmn[j].supported_slices; k++){
        fprintf(f, " S-NSSAI SST %d and SD %d \n", sr->plmn[j].slice[k].sst, sr->plmn[j].slice[k].sd);
      }
    }
  }
}

nr_rrc_cuup_container_t *get_cuup_by_assoc_id(gNB_RRC_INST *rrc, sctp_assoc_t assoc_id){
  nr_rrc_cuup_container_t e = {.assoc_id = assoc_id};
  return RB_FIND(rrc_cuup_tree, &rrc->cuups, &e);
}

/** @brief Select a gNB-CU-UP for this UE other than the one it is bound to.
 *
 * @param wanted_cuup_id a specific gNB-CU-UP ID to move to, or -1 for any. A
 *        named ID costs a walk of the tree, which is keyed by SCTP association
 *        (see RB_GENERATE above); it is a configuration-level choice made once
 *        per relocation, so the walk does not matter.
 * @return the SCTP association of the chosen gNB-CU-UP -- the handle everything
 *         else uses -- or 0 when there is none. */
sctp_assoc_t rrc_select_other_cuup_for_ue(const gNB_RRC_INST *rrc, const gNB_RRC_UE_t *ue, int64_t wanted_cuup_id, int sst, int sd)
{
  f1_ue_data_t ue_data = cu_get_f1_ue_data(ue->rrc_ue_id);
  sctp_assoc_t current = ue_data.e1_assoc_id;

  if (wanted_cuup_id >= 0) {
    /* caller named a CU-UP: use it if it is connected and not the current one */
    nr_rrc_cuup_container_t *cuup = NULL;
    RB_FOREACH (cuup, rrc_cuup_tree, &((gNB_RRC_INST *)rrc)->cuups) {
      if (cuup->setup_req->gNB_cu_up_id != (uint64_t)wanted_cuup_id)
        continue;
      if (cuup->assoc_id == current) {
        LOG_W(NR_RRC, "UE %d is already served by CU-UP ID %ld\n", ue->rrc_ue_id, wanted_cuup_id);
        return 0;
      }
      return cuup->assoc_id;
    }
    LOG_W(NR_RRC, "no CU-UP with ID %ld connected\n", wanted_cuup_id);
    return 0;
  }

  const nr_rrc_cuup_container_t *selected = select_cuup(rrc, ue, sst, sd, current);
  if (selected == NULL) {
    LOG_W(NR_RRC, "UE %d: no CU-UP other than assoc_id %d is connected\n", ue->rrc_ue_id, current);
    return 0;
  }
  return selected->assoc_id;
}

/** @brief Bind the UE to a CU-UP, replacing any previous binding. Every later
 * E1 message for this UE that does not name an association explicitly goes to
 * this one. */
bool rrc_bind_cuup_to_ue(const gNB_RRC_UE_t *ue, sctp_assoc_t assoc_id)
{
  DevAssert(assoc_id != 0);
  f1_ue_data_t ue_data = cu_get_f1_ue_data(ue->rrc_ue_id);
  if (ue_data.e1_assoc_id == assoc_id)
    return true;
  LOG_I(NR_RRC, "UE %d: CU-UP binding assoc_id %d => %d\n", ue->rrc_ue_id, ue_data.e1_assoc_id, assoc_id);
  ue_data.e1_assoc_id = assoc_id;
  return cu_update_f1_ue_data(ue->rrc_ue_id, &ue_data);
}

/** @brief gNB-CU-UP ID behind an SCTP association, or -1 if unknown. Only for
 * logging and for the telnet interface: the association is the identity used
 * everywhere else. */
int64_t rrc_get_cuup_id_by_assoc(gNB_RRC_INST *rrc, sctp_assoc_t assoc_id)
{
  const nr_rrc_cuup_container_t *cuup = get_cuup_by_assoc_id(rrc, assoc_id);
  return cuup != NULL ? (int64_t)cuup->setup_req->gNB_cu_up_id : -1;
}
