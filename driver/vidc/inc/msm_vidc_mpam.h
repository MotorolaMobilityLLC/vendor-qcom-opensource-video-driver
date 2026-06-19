/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _H_MSM_VIDC_MPAM_H_
#define _H_MSM_VIDC_MPAM_H_

struct msm_vidc_core;

#if defined(CONFIG_MSM_VIDC_MPAM)
int msm_vidc_mpam_register(struct msm_vidc_core *core);
void msm_vidc_mpam_unregister(struct msm_vidc_core *core);
#else
static inline int msm_vidc_mpam_register(struct msm_vidc_core *core)
{
	return 0;
}

static inline void msm_vidc_mpam_unregister(struct msm_vidc_core *core)
{
}
#endif

#endif // _H_MSM_VIDC_MPAM_H_
