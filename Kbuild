# SPDX-License-Identifier: GPL-2.0-only
LINUXINCLUDE := $(SOCINCLUDE) $(LINUXINCLUDE)

ifeq ($(CONFIG_MSM_VIDC_ANDROID), m)
obj-m := msm_video/
else
obj-m := video/
endif
