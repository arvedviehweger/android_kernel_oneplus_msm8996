/*
 * LiveDisplay panel features for dsi-staging (SDE/DRM).
 *
 * Port of the 4.4 fbdev mdss_livedisplay (CyanogenMod/LineageOS) to DRM.
 * The panel commands are read from the cm,mdss-livedisplay-* properties
 * of the panel node, in the usual 7 byte header DSI command format:
 *
 *   cm,mdss-livedisplay-hbm-on-cmd / -hbm-off-cmd
 *   cm,mdss-livedisplay-srgb-on-cmd / -srgb-off-cmd
 *   cm,mdss-livedisplay-dci-p3-on-cmd / -dci-p3-off-cmd
 *   cm,mdss-livedisplay-cabc-cmd (last payload byte = CABC value)
 *   cm,mdss-livedisplay-cabc-{ui,image,video}-value
 *   cm,mdss-livedisplay-command-state ("dsi_lp_mode"/"dsi_hs_mode")
 *
 * The sysfs nodes sit on the DSI connector, /sys/class/drm/card0-DSI-1/:
 *
 *   hbm     0 = off, > 0 = on. LineageOS hardware/oneplus writes "5"/"0"
 *           (HBM levels of newer OnePlus panels); the S6E3FA3/5 only know
 *           on/off, the written level is kept and read back.
 *   srgb    0/1, enabling it turns dci_p3 off
 *   dci_p3  0/1, enabling it turns srgb off
 *   cabc    0 = off, 1 = UI, 2 = still image, 3 = video
 *
 * The state is sent when written while the panel is on and sent again
 * after every panel enable.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 */

#define pr_fmt(fmt) "dsi-livedisplay: %s: " fmt, __func__

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <drm/drm_connector.h>

#include "dsi_display.h"
#include "dsi_panel.h"
#include "dsi_clk.h"
#include "dsi_parser.h"
#include "dsi_panel_livedisplay.h"
#include "sde_connector.h"

enum {
	LD_HBM_OFF,
	LD_HBM_ON,
	LD_SRGB_OFF,
	LD_SRGB_ON,
	LD_DCI_P3_OFF,
	LD_DCI_P3_ON,
	LD_CABC,
	LD_CMD_MAX,
};

static const char * const ld_cmd_prop[LD_CMD_MAX] = {
	[LD_HBM_OFF]	= "cm,mdss-livedisplay-hbm-off-cmd",
	[LD_HBM_ON]	= "cm,mdss-livedisplay-hbm-on-cmd",
	[LD_SRGB_OFF]	= "cm,mdss-livedisplay-srgb-off-cmd",
	[LD_SRGB_ON]	= "cm,mdss-livedisplay-srgb-on-cmd",
	[LD_DCI_P3_OFF]	= "cm,mdss-livedisplay-dci-p3-off-cmd",
	[LD_DCI_P3_ON]	= "cm,mdss-livedisplay-dci-p3-on-cmd",
	[LD_CABC]	= "cm,mdss-livedisplay-cabc-cmd",
};

enum {
	LD_CABC_OFF,
	LD_CABC_UI,
	LD_CABC_IMAGE,
	LD_CABC_VIDEO,
	LD_CABC_MAX,
};

static const char * const ld_cabc_prop[LD_CABC_MAX] = {
	[LD_CABC_UI]	= "cm,mdss-livedisplay-cabc-ui-value",
	[LD_CABC_IMAGE]	= "cm,mdss-livedisplay-cabc-image-value",
	[LD_CABC_VIDEO]	= "cm,mdss-livedisplay-cabc-video-value",
};

struct dsi_panel_livedisplay {
	struct dsi_panel_cmd_set cmds[LD_CMD_MAX];
	/* -1: no value for this CABC level */
	int cabc_value[LD_CABC_MAX];

	u32 hbm;
	bool srgb;
	bool dci_p3;
	u32 cabc;
};

static bool ld_has(struct dsi_panel_livedisplay *ld, int cmd)
{
	return ld->cmds[cmd].count > 0;
}

int dsi_panel_livedisplay_parse(struct dsi_panel *panel)
{
	struct dsi_parser_utils *utils = &panel->utils;
	struct dsi_panel_livedisplay *ld;
	enum dsi_cmd_set_state state = DSI_CMD_SET_STATE_LP;
	const char *str;
	bool any = false;
	u32 val;
	int i, rc;

	ld = kzalloc(sizeof(*ld), GFP_KERNEL);
	if (!ld)
		return -ENOMEM;

	str = utils->get_property(utils->data,
			"cm,mdss-livedisplay-command-state", NULL);
	if (str && !strcmp(str, "dsi_hs_mode"))
		state = DSI_CMD_SET_STATE_HS;

	for (i = 0; i < LD_CMD_MAX; i++) {
		const char *data;
		int len = 0;

		data = utils->get_property(utils->data, ld_cmd_prop[i], &len);
		if (!data || len <= 0)
			continue;

		rc = dsi_panel_parse_raw_cmd_set(&ld->cmds[i], data, len);
		if (rc) {
			pr_err("[%s] bad %s, rc=%d\n", panel->name,
					ld_cmd_prop[i], rc);
			continue;
		}
		ld->cmds[i].state = state;
		any = true;
	}

	ld->cabc_value[LD_CABC_OFF] = 0;
	for (i = LD_CABC_UI; i < LD_CABC_MAX; i++)
		ld->cabc_value[i] = utils->read_u32(utils->data,
				ld_cabc_prop[i], &val) ? -1 : (val & 0xff);

	/* The CABC value replaces the last payload byte of the last packet */
	if (ld_has(ld, LD_CABC)) {
		struct dsi_cmd_desc *last =
			&ld->cmds[LD_CABC].cmds[ld->cmds[LD_CABC].count - 1];

		if (!last->msg.tx_len) {
			pr_err("[%s] empty CABC command\n", panel->name);
			dsi_panel_free_cmd_set(&ld->cmds[LD_CABC]);
		}
	}

	if (!any) {
		kfree(ld);
		return 0;
	}

	panel->livedisplay = ld;
	pr_info("[%s] hbm=%d srgb=%d dci_p3=%d cabc=%d\n", panel->name,
			ld_has(ld, LD_HBM_ON), ld_has(ld, LD_SRGB_ON),
			ld_has(ld, LD_DCI_P3_ON), ld_has(ld, LD_CABC));
	return 0;
}

void dsi_panel_livedisplay_free(struct dsi_panel *panel)
{
	struct dsi_panel_livedisplay *ld = panel->livedisplay;
	int i;

	if (!ld)
		return;

	for (i = 0; i < LD_CMD_MAX; i++)
		dsi_panel_free_cmd_set(&ld->cmds[i]);

	kfree(ld);
	panel->livedisplay = NULL;
}

/* Called with panel_lock held and the DSI clocks on */
static int ld_send(struct dsi_panel *panel, int cmd)
{
	struct dsi_panel_livedisplay *ld = panel->livedisplay;

	if (!ld_has(ld, cmd))
		return 0;

	if (cmd == LD_CABC) {
		struct dsi_panel_cmd_set *set = &ld->cmds[LD_CABC];
		struct dsi_cmd_desc *last = &set->cmds[set->count - 1];
		u8 *payload = (u8 *)last->msg.tx_buf;

		payload[last->msg.tx_len - 1] = ld->cabc_value[ld->cabc];
	}

	return dsi_panel_tx_cmds(panel, &ld->cmds[cmd]);
}

/* Order as on 4.4: HBM, sRGB, DCI-P3, CABC */
static int ld_send_all(struct dsi_panel *panel, bool restore)
{
	struct dsi_panel_livedisplay *ld = panel->livedisplay;
	int rc;

	rc = ld_send(panel, ld->hbm ? LD_HBM_ON : LD_HBM_OFF);

	/* After a panel reset the gamut is native, no need for the off cmds */
	if (!rc && (ld->srgb || !restore))
		rc = ld_send(panel, ld->srgb ? LD_SRGB_ON : LD_SRGB_OFF);
	if (!rc && (ld->dci_p3 || !restore))
		rc = ld_send(panel, ld->dci_p3 ? LD_DCI_P3_ON : LD_DCI_P3_OFF);

	if (!rc && (ld->cabc || !restore))
		rc = ld_send(panel, LD_CABC);

	return rc;
}

/* Called from dsi_panel_post_enable() with panel_lock held */
int dsi_panel_livedisplay_restore(struct dsi_panel *panel)
{
	if (!panel->livedisplay)
		return 0;

	return ld_send_all(panel, true);
}

static struct dsi_display *ld_display(struct device *dev)
{
	struct drm_connector *connector = dev_get_drvdata(dev);
	struct dsi_display *display = sde_connector_get_display(connector);

	if (!display || !display->panel || !display->panel->livedisplay)
		return NULL;

	return display;
}

/* Send one command set now if the panel is on, else keep it for enable */
static int ld_apply(struct dsi_display *display, int cmd)
{
	struct dsi_panel *panel = display->panel;
	int rc;

	if (!dsi_panel_initialized(panel))
		return 0;

	rc = dsi_display_clk_ctrl(display->dsi_clk_handle,
			DSI_CORE_CLK, DSI_CLK_ON);
	if (rc) {
		pr_err("[%s] failed to enable DSI core clocks, rc=%d\n",
				display->name, rc);
		return rc;
	}

	rc = ld_send(panel, cmd);
	if (rc)
		pr_err("[%s] failed to send %s, rc=%d\n", panel->name,
				ld_cmd_prop[cmd], rc);

	dsi_display_clk_ctrl(display->dsi_clk_handle,
			DSI_CORE_CLK, DSI_CLK_OFF);
	return rc;
}

static ssize_t hbm_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct dsi_display *display = ld_display(dev);

	if (!display)
		return -ENODEV;

	return scnprintf(buf, PAGE_SIZE, "%u\n", display->panel->livedisplay->hbm);
}

static ssize_t hbm_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct dsi_display *display = ld_display(dev);
	struct dsi_panel_livedisplay *ld;
	u32 val;
	int rc = 0;

	if (!display)
		return -ENODEV;
	if (kstrtou32(buf, 0, &val))
		return -EINVAL;

	ld = display->panel->livedisplay;
	if (!ld_has(ld, LD_HBM_ON))
		return -EOPNOTSUPP;

	mutex_lock(&display->panel->panel_lock);
	if (!!val != !!ld->hbm)
		rc = ld_apply(display, val ? LD_HBM_ON : LD_HBM_OFF);
	if (!rc)
		ld->hbm = val;
	mutex_unlock(&display->panel->panel_lock);

	return rc ? rc : count;
}

static ssize_t ld_gamut_show(struct device *dev, char *buf, bool dci_p3)
{
	struct dsi_display *display = ld_display(dev);
	struct dsi_panel_livedisplay *ld;

	if (!display)
		return -ENODEV;

	ld = display->panel->livedisplay;
	return scnprintf(buf, PAGE_SIZE, "%d\n", dci_p3 ? ld->dci_p3 : ld->srgb);
}

static ssize_t ld_gamut_store(struct device *dev, const char *buf,
		size_t count, bool dci_p3)
{
	struct dsi_display *display = ld_display(dev);
	struct dsi_panel_livedisplay *ld;
	bool *cur, *other;
	bool val;
	int rc = 0;

	if (!display)
		return -ENODEV;
	if (kstrtobool(buf, &val))
		return -EINVAL;

	ld = display->panel->livedisplay;
	if (!ld_has(ld, dci_p3 ? LD_DCI_P3_ON : LD_SRGB_ON))
		return -EOPNOTSUPP;

	cur = dci_p3 ? &ld->dci_p3 : &ld->srgb;
	other = dci_p3 ? &ld->srgb : &ld->dci_p3;

	mutex_lock(&display->panel->panel_lock);
	if (val != *cur) {
		/*
		 * Both modes program the same panel registers, the on
		 * sequence of one replaces the other.
		 */
		if (val)
			rc = ld_apply(display, dci_p3 ? LD_DCI_P3_ON : LD_SRGB_ON);
		else
			rc = ld_apply(display, dci_p3 ? LD_DCI_P3_OFF : LD_SRGB_OFF);
		if (!rc) {
			*cur = val;
			if (val)
				*other = false;
		}
	}
	mutex_unlock(&display->panel->panel_lock);

	return rc ? rc : count;
}

static ssize_t srgb_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return ld_gamut_show(dev, buf, false);
}

static ssize_t srgb_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	return ld_gamut_store(dev, buf, count, false);
}

static ssize_t dci_p3_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return ld_gamut_show(dev, buf, true);
}

static ssize_t dci_p3_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	return ld_gamut_store(dev, buf, count, true);
}

static ssize_t cabc_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct dsi_display *display = ld_display(dev);

	if (!display)
		return -ENODEV;

	return scnprintf(buf, PAGE_SIZE, "%u\n",
			display->panel->livedisplay->cabc);
}

static ssize_t cabc_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct dsi_display *display = ld_display(dev);
	struct dsi_panel_livedisplay *ld;
	u32 val, old;
	int rc = 0;

	if (!display)
		return -ENODEV;
	if (kstrtou32(buf, 0, &val) || val >= LD_CABC_MAX)
		return -EINVAL;

	ld = display->panel->livedisplay;
	if (!ld_has(ld, LD_CABC))
		return -EOPNOTSUPP;
	if (ld->cabc_value[val] < 0)
		return -EINVAL;

	mutex_lock(&display->panel->panel_lock);
	if (val != ld->cabc) {
		old = ld->cabc;
		ld->cabc = val;
		rc = ld_apply(display, LD_CABC);
		if (rc)
			ld->cabc = old;
	}
	mutex_unlock(&display->panel->panel_lock);

	return rc ? rc : count;
}

static DEVICE_ATTR_RW(hbm);
static DEVICE_ATTR_RW(srgb);
static DEVICE_ATTR_RW(dci_p3);
static DEVICE_ATTR_RW(cabc);

static struct attribute *ld_attrs[] = {
	&dev_attr_hbm.attr,
	&dev_attr_srgb.attr,
	&dev_attr_dci_p3.attr,
	&dev_attr_cabc.attr,
	NULL,
};

static umode_t ld_attr_visible(struct kobject *kobj,
		struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct dsi_display *display = ld_display(dev);
	struct dsi_panel_livedisplay *ld;

	if (!display)
		return 0;

	ld = display->panel->livedisplay;
	if (attr == &dev_attr_hbm.attr && !ld_has(ld, LD_HBM_ON))
		return 0;
	if (attr == &dev_attr_srgb.attr && !ld_has(ld, LD_SRGB_ON))
		return 0;
	if (attr == &dev_attr_dci_p3.attr && !ld_has(ld, LD_DCI_P3_ON))
		return 0;
	if (attr == &dev_attr_cabc.attr && !ld_has(ld, LD_CABC))
		return 0;

	return attr->mode;
}

static const struct attribute_group ld_attr_group = {
	.attrs = ld_attrs,
	.is_visible = ld_attr_visible,
};

/* Called from the SDE connector's late_register, connector->kdev exists */
int dsi_display_livedisplay_register(struct drm_connector *connector,
		void *display)
{
	struct dsi_display *dsi_display = display;
	int rc;

	if (!dsi_display || !dsi_display->panel ||
			!dsi_display->panel->livedisplay || !connector->kdev)
		return 0;

	rc = sysfs_create_group(&connector->kdev->kobj, &ld_attr_group);
	if (rc)
		pr_err("[%s] failed to create sysfs nodes, rc=%d\n",
				dsi_display->name, rc);

	return rc;
}

void dsi_display_livedisplay_unregister(struct drm_connector *connector,
		void *display)
{
	struct dsi_display *dsi_display = display;

	if (!dsi_display || !dsi_display->panel ||
			!dsi_display->panel->livedisplay || !connector->kdev)
		return;

	sysfs_remove_group(&connector->kdev->kobj, &ld_attr_group);
}
