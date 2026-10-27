/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Display blank notifications for the OnePlus 3 drivers.
 *
 * The 4.4 drivers hook into the fbdev blank notifier. On 4.14 the msm8996
 * display can run on the SDE/DRM driver, which sends msm_drm notifications
 * instead. This header hides the difference.
 */
#ifndef _LINUX_OP_BLANK_NOTIFY_H
#define _LINUX_OP_BLANK_NOTIFY_H

#include <linux/notifier.h>

#if defined(CONFIG_DRM_MSM)
#include <linux/msm_drm_notify.h>

#define OP_BLANK_NOTIFIER		1
#define OP_EVENT_BLANK			MSM_DRM_EVENT_BLANK
#define OP_EARLY_EVENT_BLANK		MSM_DRM_EARLY_EVENT_BLANK
#define OP_BLANK_UNBLANK		MSM_DRM_BLANK_UNBLANK
#define OP_BLANK_POWERDOWN		MSM_DRM_BLANK_POWERDOWN
/* SDE has no "normal" blank (screen off, panel on) state */
#define OP_BLANK_NORMAL			(-1)

static inline int op_blank_register_client(struct notifier_block *nb)
{
	return msm_drm_register_client(nb);
}

static inline int op_blank_unregister_client(struct notifier_block *nb)
{
	return msm_drm_unregister_client(nb);
}

/* Returns the blank state of the primary panel, or NULL for other events */
static inline int *op_blank_data(void *data)
{
	struct msm_drm_notifier *evdata = data;

	if (!evdata || evdata->id != MSM_DRM_PRIMARY_DISPLAY)
		return NULL;
	return evdata->data;
}

#elif defined(CONFIG_FB)
#include <linux/fb.h>

#define OP_BLANK_NOTIFIER		1
#define OP_EVENT_BLANK			FB_EVENT_BLANK
#define OP_EARLY_EVENT_BLANK		FB_EARLY_EVENT_BLANK
#define OP_BLANK_UNBLANK		FB_BLANK_UNBLANK
#define OP_BLANK_POWERDOWN		FB_BLANK_POWERDOWN
#define OP_BLANK_NORMAL			FB_BLANK_NORMAL

static inline int op_blank_register_client(struct notifier_block *nb)
{
	return fb_register_client(nb);
}

static inline int op_blank_unregister_client(struct notifier_block *nb)
{
	return fb_unregister_client(nb);
}

static inline int *op_blank_data(void *data)
{
	struct fb_event *evdata = data;

	if (!evdata)
		return NULL;
	return evdata->data;
}
#endif

#endif /* _LINUX_OP_BLANK_NOTIFY_H */
