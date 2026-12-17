/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OSD2/OSD3 overlay planes for the Amlogic G12A/G12B/SM1 VPU.
 */

#ifndef __MESON_OSD_PLANE_H
#define __MESON_OSD_PLANE_H

#include "meson_drv.h"

struct drm_display_mode;

int meson_osd_overlays_create(struct meson_drm *priv, unsigned int count);
void meson_osd_overlays_free_canvas(struct meson_drm *priv);
void meson_osd_overlays_irq(struct meson_drm *priv);
void meson_osd_overlays_flush(struct meson_drm *priv);
void meson_osd_overlays_crtc_enable(struct meson_drm *priv,
				    const struct drm_display_mode *mode);
void meson_osd_overlays_crtc_disable(struct meson_drm *priv);

#endif /* __MESON_OSD_PLANE_H */
