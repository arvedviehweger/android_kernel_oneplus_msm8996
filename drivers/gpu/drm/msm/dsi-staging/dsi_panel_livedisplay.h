/*
 * LiveDisplay panel features for dsi-staging (SDE/DRM).
 *
 * Port of the 4.4 fbdev mdss_livedisplay to DRM: the panel commands come
 * from the same cm,mdss-livedisplay-* properties, the sysfs nodes sit on
 * the DSI connector (/sys/class/drm/card0-DSI-1/).
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 */

#ifndef _DSI_PANEL_LIVEDISPLAY_H_
#define _DSI_PANEL_LIVEDISPLAY_H_

#include <drm/drm_connector.h>

struct dsi_panel;

#ifdef CONFIG_DRM_MSM_DSI_LIVEDISPLAY
int dsi_panel_livedisplay_parse(struct dsi_panel *panel);
void dsi_panel_livedisplay_free(struct dsi_panel *panel);
int dsi_panel_livedisplay_restore(struct dsi_panel *panel);
int dsi_display_livedisplay_register(struct drm_connector *connector,
		void *display);
void dsi_display_livedisplay_unregister(struct drm_connector *connector,
		void *display);
#else
static inline int dsi_panel_livedisplay_parse(struct dsi_panel *panel)
{
	return 0;
}
static inline void dsi_panel_livedisplay_free(struct dsi_panel *panel)
{
}
static inline int dsi_panel_livedisplay_restore(struct dsi_panel *panel)
{
	return 0;
}
static inline int dsi_display_livedisplay_register(
		struct drm_connector *connector, void *display)
{
	return 0;
}
static inline void dsi_display_livedisplay_unregister(
		struct drm_connector *connector, void *display)
{
}
#endif

#endif /* _DSI_PANEL_LIVEDISPLAY_H_ */
