// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/soc/qcom/llcc-qcom.h>
#include <soc/qcom/mpam_msc.h>
#include <soc/qcom/mpam_notifier.h>
#include <soc/qcom/mpam_slc.h>

#include "msm_vidc_internal.h"
#include "msm_vidc_mpam.h"
#include "venus_hfi.h"
#include "msm_vidc_core.h"
#include "msm_vidc_platform.h"
#include "msm_vidc_debug.h"
#include "msm_vidc_driver.h"
#include "hfi_packet.h"
#include "hfi_command.h"
#include "msm_vidc_state.h"
#include "resources.h"

#define VIDC_MPAM_PRE_ACK_TIMEOUT_MS 100
#define VIDC_MPAM_VIDEO_DEC_CLIENT_NAME "video_dec"

static int vidc_mpam_notifier_cb(struct notifier_block *nb,
	unsigned long event, void *data);

/*
 * Keep the MPAM notifier block local to this file. Some older chipset trees do
 * not build msm_vidc_mpam.c, so msm_vidc_core.h must not depend on it.
 */
static struct notifier_block vidc_mpam_nb = {
	.notifier_call = vidc_mpam_notifier_cb,
};

static void vidc_mpam_reset_state(struct msm_vidc_core *core)
{
	if (core->mpam.pre_waiting) {
		d_vpr_h("%s: reset state completes PRE wait pkt %u\n",
			__func__, core->mpam.wait_pkt_id);
		complete(&core->mpam.pre_done);
	}
	core->mpam.pre_waiting = false;
	core->mpam.wait_pkt_id = 0;
	core->mpam.action = MSM_VIDC_MPAM_ACTION_NONE;
}

/*
 * Temporary video_dec workaround:
 * - MPAM notifier provides gear only, not SCID or slice size
 * - runtime MPAM callback updates viddec/SCID5 only
 * - target size is derived locally from video_dec available_gear mapping
 */
static const u32 viddec_gear_to_size[] = {
	0,
	524288,
	1048576,
	1572864,
	2097152,
	2621440,
	3145728,
	3670016,
	4194304,
	4718592,
	5242880,
	5767168,
	6291456,
	6815744,
};

static struct subcache_info *vidc_mpam_get_system_level_subcache_by_ucid(
	struct msm_vidc_core *core, u32 llcc_ucid)
{
	struct subcache_info *sinfo = NULL;

	venus_hfi_for_each_subcache(core, sinfo) {
		if (!sinfo->subcache)
			continue;

		if (sinfo->session_level)
			continue;

		if (sinfo->llcc_ucid == llcc_ucid)
			return sinfo;
	}

	return NULL;
}

static struct subcache_info *vidc_mpam_get_active_system_level_subcache_by_ucid(
	struct msm_vidc_core *core, u32 llcc_ucid)
{
	struct subcache_info *sinfo = NULL;

	venus_hfi_for_each_subcache(core, sinfo) {
		if (!sinfo->subcache)
			continue;

		if (sinfo->session_level)
			continue;

		if (!sinfo->isactive)
			continue;

		if (sinfo->llcc_ucid == llcc_ucid)
			return sinfo;
	}

	return NULL;
}

static int vidc_mpam_get_viddec_size_for_gear(u32 gear, u32 *slice_size)
{
	if (!slice_size)
		return -EINVAL;

	if (gear >= ARRAY_SIZE(viddec_gear_to_size))
		return -EINVAL;

	*slice_size = viddec_gear_to_size[gear];
	return 0;
}

static int vidc_mpam_get_viddec_query(struct qcom_mpam_msc *msc,
	struct msc_query *query)
{
	struct qcom_slc_capability *slc_capability;
	struct slc_client_capability *slc_client_cap;
	u32 client_id;

	if (!msc || !query)
		return -EINVAL;

	if (msc->qcom_msc_id.qcom_msc_type != SLC || !msc->msc_capability)
		return -EINVAL;

	slc_capability = (struct qcom_slc_capability *)msc->msc_capability;
	if (!slc_capability->slc_client_cap)
		return -EINVAL;

	for (client_id = 0; client_id < slc_capability->num_clients; client_id++) {
		slc_client_cap = &slc_capability->slc_client_cap[client_id];

		if (!slc_client_cap->enabled || !slc_client_cap->client_name)
			continue;

		if (strcmp(slc_client_cap->client_name,
			VIDC_MPAM_VIDEO_DEC_CLIENT_NAME))
			continue;

		if (slc_client_cap->client_info.num_part_id != 1) {
			d_vpr_h("%s: unsupported %s part count %u\n", __func__,
				VIDC_MPAM_VIDEO_DEC_CLIENT_NAME,
				slc_client_cap->client_info.num_part_id);
			return -EINVAL;
		}

		query->qcom_msc_id = msc->qcom_msc_id;
		query->client_id = client_id;
		query->part_id = 0;
		return 0;
	}

	d_vpr_h("%s: %s client not found\n", __func__,
		VIDC_MPAM_VIDEO_DEC_CLIENT_NAME);
	return -EINVAL;
}

static int vidc_mpam_get_current_viddec_gear(struct qcom_mpam_msc *msc,
	u32 *gear)
{
	struct msc_query query = {0};
	struct qcom_slc_gear_val gear_config = {0};
	int rc;

	if (!msc || !gear)
		return -EINVAL;

	rc = vidc_mpam_get_viddec_query(msc, &query);
	if (rc)
		return rc;

	rc = msc_system_get_partition(SLC, &query, &gear_config);
	if (rc) {
		d_vpr_h("%s: get current viddec gear failed rc %d\n",
			__func__, rc);
		return rc;
	}

	*gear = gear_config.gear_val;
	return 0;
}

static bool vidc_mpam_runtime_send_allowed(struct msm_vidc_core *core)
{
	if (!core)
		return false;

	if (is_core_state(core, MSM_VIDC_CORE_DEINIT) ||
	    is_core_state(core, MSM_VIDC_CORE_ERROR) ||
	    is_core_state(core, MSM_VIDC_CORE_INIT_WAIT))
		return false;

	if (is_core_sub_state(core, CORE_SUBSTATE_PAGE_FAULT) ||
	    is_core_sub_state(core, CORE_SUBSTATE_CPU_WATCHDOG) ||
	    is_core_sub_state(core, CORE_SUBSTATE_VIDEO_UNRESPONSIVE))
		return false;

	return true;
}

static int vidc_mpam_update_viddec_local_size_locked(
	struct msm_vidc_core *core, u32 target_gear)
{
	struct subcache_info *sinfo;
	u32 target_size = 0;
	u32 old_size = 0;
	int rc;

	lockdep_assert_held(&core->lock);

	sinfo = vidc_mpam_get_system_level_subcache_by_ucid(core, LLCC_VIDDEC);
	if (!sinfo) {
		d_vpr_e("%s: viddec subcache not found\n", __func__);
		return -EINVAL;
	}

	rc = vidc_mpam_get_viddec_size_for_gear(target_gear, &target_size);
	if (rc) {
		d_vpr_e("%s: invalid target gear %u for viddec\n",
			__func__, target_gear);
		return rc;
	}

	old_size = sinfo->subcache->slice_size;
	sinfo->subcache->slice_size = target_size;

	d_vpr_h("%s: update local viddec size scid %u size %u->%u gear %u\n",
		__func__, sinfo->subcache->slice_id, old_size, target_size,
		target_gear);

	return 0;
}

static int vidc_mpam_build_and_send_runtime_viddec_packet(
	struct msm_vidc_core *core, u32 target_gear, u32 pkt_flags)
{
	struct subcache_info *sinfo;
	struct hfi_buffer buf;
	u32 target_size = 0;
	u32 old_size = 0;
	int rc;

	lockdep_assert_held(&core->lock);

	sinfo = vidc_mpam_get_active_system_level_subcache_by_ucid(core, LLCC_VIDDEC);
	if (!sinfo) {
		d_vpr_e("%s: viddec subcache not found\n", __func__);
		return -EINVAL;
	}

	rc = vidc_mpam_get_viddec_size_for_gear(target_gear, &target_size);
	if (rc) {
		d_vpr_e("%s: invalid target gear %u for viddec\n",
			__func__, target_gear);
		return rc;
	}

	rc = hfi_create_header(core->packet, core->packet_size,
		0, core->header_id++);
	if (rc)
		return rc;

	memset(&buf, 0, sizeof(struct hfi_buffer));
	buf.type = HFI_BUFFER_SUBCACHE;
	buf.flags = HFI_BUF_HOST_FLAG_NONE;
	buf.index = sinfo->subcache->slice_id;
	buf.buffer_size = target_size;
	buf.u.subtype = msm_vidc_get_hfi_system_subcache_type(sinfo->llcc_ucid);
	old_size = sinfo->subcache->slice_size;

	d_vpr_h("%s: set runtime subcache %s ucid %u scid %u size %u->%u gear %u\n",
		__func__, sinfo->name, sinfo->llcc_ucid, sinfo->subcache->slice_id,
		old_size, target_size, target_gear);

	rc = hfi_create_packet(core->packet,
		core->packet_size,
		HFI_CMD_BUFFER,
		pkt_flags,
		HFI_PAYLOAD_STRUCTURE,
		HFI_PORT_NONE,
		core->packet_id++,
		&buf,
		sizeof(buf));
	if (rc)
		return rc;

	rc = venus_hfi_cmdq_write(core, core->packet);
	if (rc)
		return rc;

	return 0;
}

static int vidc_mpam_send_runtime_subcache_update(struct msm_vidc_core *core,
	u32 target_gear, u32 pkt_flags, u32 *response_pkt_id)
{
	u32 wait_pkt_id;
	int rc;

	lockdep_assert_held(&core->lock);

	if (response_pkt_id)
		*response_pkt_id = 0;

	/*
	 * vidc_mpam_build_and_send_runtime_viddec_packet() uses
	 * core->packet_id++ for the HFI_CMD_BUFFER packet. Capture the id
	 * before queuing so the FW ACK can be matched exactly.
	 */
	wait_pkt_id = core->packet_id;

	rc = vidc_mpam_build_and_send_runtime_viddec_packet(core, target_gear,
		pkt_flags);
	if (rc) {
		d_vpr_e("%s: runtime viddec update failed rc %d gear %u flags %#x\n",
			__func__, rc, target_gear, pkt_flags);
		return rc;
	}

	if (response_pkt_id)
		*response_pkt_id = wait_pkt_id;

	d_vpr_h("%s: runtime viddec update gear %u flags %#x wait pkt %u\n",
		__func__, target_gear, pkt_flags, wait_pkt_id);

	return 0;
}

static int vidc_mpam_pre_notifier_cb(void *data)
{
	struct msm_vidc_core *core = g_core;
	struct slc_notifier_priv *payload;
	unsigned long timeout_rc;
	bool wait_for_ack = false;
	u32 response_pkt_id = 0;
	int rc = 0;

	if (!core)
		return NOTIFY_DONE;

	payload = data;
	if (!payload) {
		d_vpr_e("%s: invalid PRE payload\n", __func__);
		return NOTIFY_DONE;
	}

	core_lock(core, __func__);

	core->mpam.action = MSM_VIDC_MPAM_ACTION_NONE;
	core->mpam.pre_waiting = false;
	core->mpam.wait_pkt_id = 0;
	reinit_completion(&core->mpam.pre_done);

	if (!core->mpam.registered) {
		d_vpr_h("%s: skip PRE update after unregister curr %u target %u\n",
			__func__, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	/*
	 * Decrease must be sent in PRE and acknowledged before MPAM shrinks SLC.
	 * Increase is sent in POST after MPAM has already expanded the partition.
	 */
	if (payload->target_gear > payload->curr_gear) {
		core->mpam.action = MSM_VIDC_MPAM_ACTION_INCREASE;
		d_vpr_h("%s: PRE curr %u target %u handled in POST\n", __func__,
			payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	if (payload->target_gear == payload->curr_gear) {
		d_vpr_h("%s: PRE curr %u target %u no change\n", __func__,
			payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	d_vpr_h("%s: PRE curr %u target %u handled in PRE\n", __func__,
		payload->curr_gear, payload->target_gear);

	if (msm_vidc_syscache_disable || !is_sys_cache_present(core)) {
		d_vpr_h("%s: skip PRE update syscache disabled %u present %d curr %u target %u\n",
			__func__, msm_vidc_syscache_disable,
			is_sys_cache_present(core), payload->curr_gear,
			payload->target_gear);
		goto unlock;
	}

	if (is_core_sub_state(core, CORE_SUBSTATE_PM_SUSPEND)) {
		d_vpr_h("%s: skip PRE update in PM suspend curr %u target %u\n",
			__func__, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	if (!vidc_mpam_runtime_send_allowed(core)) {
		d_vpr_h("%s: skip PRE update state %s substate %s curr %u target %u\n",
			__func__, core_state_name(core->state), core->sub_state_name,
			payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	rc = __resume(core);
	if (rc) {
		d_vpr_e("%s: resume failed rc %d curr %u target %u\n",
			__func__, rc, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	rc = vidc_mpam_send_runtime_subcache_update(core, payload->target_gear,
		HFI_HOST_FLAGS_RESPONSE_REQUIRED |
		HFI_HOST_FLAGS_INTR_REQUIRED, &response_pkt_id);
	if (rc) {
		d_vpr_e("%s: PRE runtime update failed rc %d curr %u target %u\n",
			__func__, rc, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	/*
	 * The PRE callback must wait only for a command that is already queued.
	 * Publishing pre_waiting earlier would let an unrelated or stale ACK
	 * release this PRE notifier. ACK and timeout cleanup both use core_lock
	 * and match this exact packet id.
	 */
	core->mpam.wait_pkt_id = response_pkt_id;
	core->mpam.pre_waiting = true;
	wait_for_ack = true;

unlock:
	core_unlock(core, __func__);

	if (!wait_for_ack)
		return NOTIFY_DONE;

	d_vpr_h("%s: PRE wait start %ums current %u target %u wait pkt %u\n",
		__func__, VIDC_MPAM_PRE_ACK_TIMEOUT_MS, payload->curr_gear,
		payload->target_gear, response_pkt_id);
	timeout_rc = wait_for_completion_timeout(&core->mpam.pre_done,
		msecs_to_jiffies(VIDC_MPAM_PRE_ACK_TIMEOUT_MS));

	if (!timeout_rc) {
		u32 timeout_pkt_id = response_pkt_id;

		/*
		 * Timeout races with a late ACK. Clear only the wait state that
		 * this PRE callback published.
		 */
		core_lock(core, __func__);
		if (core->mpam.pre_waiting &&
		    core->mpam.wait_pkt_id == response_pkt_id) {
			timeout_pkt_id = core->mpam.wait_pkt_id;
			core->mpam.pre_waiting = false;
			core->mpam.wait_pkt_id = 0;
			core->mpam.action = MSM_VIDC_MPAM_ACTION_NONE;
		}
		core_unlock(core, __func__);

		d_vpr_e("%s: PRE timeout %ums current %u target %u wait pkt %u\n",
			__func__, VIDC_MPAM_PRE_ACK_TIMEOUT_MS, payload->curr_gear,
			payload->target_gear, timeout_pkt_id);
	} else {
		d_vpr_h("%s: PRE wait returned current %u target %u\n",
			__func__, payload->curr_gear, payload->target_gear);
	}

	return NOTIFY_DONE;
}

static int vidc_mpam_post_notifier_cb(void *data)
{
	struct msm_vidc_core *core = g_core;
	struct slc_notifier_priv *payload;
	enum msm_vidc_mpam_action action;
	int rc = 0;
	int update_rc = 0;

	if (!core)
		return NOTIFY_DONE;

	payload = data;

	if (!payload) {
		d_vpr_e("%s: invalid POST payload\n", __func__);
		return NOTIFY_DONE;
	}

	/*
	 * MPAM POST is called after the SLC partition switch succeeds. Keep
	 * local subcache size in sync with the completed MPAM gear so later
	 * system subcache set/resume uses the current size. PRE action is only
	 * needed to decide whether POST must also notify FW for an increase.
	 */
	core_lock(core, __func__);

	if (!core->mpam.registered) {
		d_vpr_h("%s: skip POST update after unregister curr %u target %u\n",
			__func__, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	action = core->mpam.action;

	if (msm_vidc_syscache_disable || !is_sys_cache_present(core)) {
		d_vpr_h("%s: skip POST update syscache disabled %u present %d curr %u target %u\n",
			__func__, msm_vidc_syscache_disable,
			is_sys_cache_present(core), payload->curr_gear,
			payload->target_gear);
		goto unlock;
	}

	update_rc = vidc_mpam_update_viddec_local_size_locked(core,
		payload->target_gear);
	if (update_rc)
		d_vpr_e("%s: failed to update local viddec size rc %d curr %u target %u\n",
			__func__, update_rc, payload->curr_gear, payload->target_gear);

	if (action != MSM_VIDC_MPAM_ACTION_INCREASE)
		goto unlock;

	d_vpr_h("%s: POST curr %u target %u handled in POST\n",
		__func__, payload->curr_gear, payload->target_gear);

	if (is_core_sub_state(core, CORE_SUBSTATE_PM_SUSPEND)) {
		d_vpr_h("%s: skip POST update in PM suspend curr %u target %u\n",
			__func__, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	if (!vidc_mpam_runtime_send_allowed(core)) {
		d_vpr_h("%s: skip POST update state %s substate %s curr %u target %u\n",
			__func__, core_state_name(core->state), core->sub_state_name,
			payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	rc = __resume(core);
	if (rc) {
		d_vpr_e("%s: resume failed rc %d curr %u target %u\n",
			__func__, rc, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

	rc = vidc_mpam_send_runtime_subcache_update(core, payload->target_gear,
		HFI_HOST_FLAGS_NONE, NULL);
	if (rc) {
		d_vpr_e("%s: runtime viddec update failed rc %d curr %u target %u\n",
			__func__, rc, payload->curr_gear, payload->target_gear);
		goto unlock;
	}

unlock:
	core->mpam.action = MSM_VIDC_MPAM_ACTION_NONE;
	core_unlock(core, __func__);
	return NOTIFY_DONE;
}

static int vidc_mpam_notifier_cb(struct notifier_block *nb,
	unsigned long event, void *data)
{
	struct msm_vidc_core *core = g_core;

	(void)nb;

	if (!core)
		return NOTIFY_DONE;

	if (event == MPAM_PRE_NOTIFIER)
		return vidc_mpam_pre_notifier_cb(data);

	if (event == MPAM_POST_NOTIFIER)
		return vidc_mpam_post_notifier_cb(data);

	d_vpr_e("%s: unexpected MPAM event %lu\n", __func__, event);
	return NOTIFY_DONE;
}

int msm_vidc_mpam_register(struct msm_vidc_core *core)
{
	struct qcom_mpam_msc *msc;
	u32 current_gear = 0;
	int rc;

	if (!core)
		return -EINVAL;

	if (!is_mpam_notifier_supported(core))
		return 0;

	if (core->mpam.registered)
		return 0;

	msc = qcom_msc_lookup(SLC);
	if (!msc) {
		d_vpr_h("%s: mpam msc not ready\n", __func__);
		return -ENODEV;
	}

	rc = qcom_mpam_register_notifier(msc, VIDC_MPAM_VIDEO_DEC_CLIENT_NAME,
		&vidc_mpam_nb);
	if (rc) {
		d_vpr_h("%s: notifier register failed: %d\n", __func__, rc);
		return rc;
	}

	core->mpam.msc = msc;
	core->mpam.registered = true;
	vidc_mpam_reset_state(core);

	rc = vidc_mpam_get_current_viddec_gear(msc, &current_gear);
	if (rc) {
		d_vpr_h("%s: skip initial viddec size sync rc %d\n",
			__func__, rc);
		return 0;
	}

	core_lock(core, __func__);
	rc = vidc_mpam_update_viddec_local_size_locked(core, current_gear);
	core_unlock(core, __func__);
	if (rc)
		d_vpr_e("%s: initial viddec size sync failed rc %d gear %u\n",
			__func__, rc, current_gear);
	return 0;
}

void msm_vidc_mpam_unregister(struct msm_vidc_core *core)
{
	void *msc;
	int rc;

	if (!core)
		return;

	if (!core->mpam.registered)
		return;

	msc = core->mpam.msc;
	core->mpam.registered = false;
	core->mpam.msc = NULL;
	vidc_mpam_reset_state(core);

	/*
	 * Keep notifier unregister outside core_lock. The MPAM notifier path runs
	 * under the notifier rwsem and may later try to take core_lock().
	 * Holding core_lock across unregister can deadlock with an in-flight
	 * callback that already owns the notifier rwsem.
	 */
	rc = qcom_mpam_unregister_notifier(msc, VIDC_MPAM_VIDEO_DEC_CLIENT_NAME,
		&vidc_mpam_nb);
	if (rc)
		d_vpr_h("%s: notifier unregister failed: %d\n", __func__, rc);
}
