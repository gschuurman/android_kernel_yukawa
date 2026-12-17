// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * OSD2/OSD3 overlay planes for the Amlogic G12A/G12B/SM1 VPU.
 *
 * Based on the OSD1 primary plane (meson_plane.c) and on Neil Armstrong's
 * OSD2 cursor plane prototype ("drm/meson: add cursor plane using OSD2",
 * 2021, tested on A311D).
 *
 * Data path on G12A (OSD1 unchanged when no overlay plane is enabled):
 *
 *   OSD1 -> OSD blend DIN0 -> blend0 ----------\
 *   OSD3 -> OSD blend DIN2 --\                  blend2 -> DOUT0 -> VPP OSD1 slot
 *                             blend1 ----------/
 *   OSD2 -> OSD blend DIN3 --/
 *
 * blend2 stacks the blend1 output over the blend0 output, so the overlay
 * planes are always above the primary plane. Inside blend1, DIN3 is stacked
 * over DIN2. Areas of a blender canvas not covered by a plane get the blender
 * dummy pixel, which has alpha 0. Only the DOUT0 path gets the colour
 * conversion the panel needs: overlays sent out through DOUT1 to the VPP OSD2
 * slot show up purple.
 *
 * The blender mixes the planes after their RGB->YUV conversion. Its
 * premultiplied mode adds the full YUV offset of the source on top of the
 * destination, so premultiplied inputs turn translucent areas purple. The
 * plane inputs are therefore blended as non-premultiplied and blend2 takes
 * both blend0 and blend1 outputs as premultiplied (which they are), checked
 * on the panel. Translucent pixels of premultiplied buffers then get their
 * alpha applied twice, so they come out slightly darker but keep their hue.
 *
 * The VIU_OSD_BLEND_DINx_SCOPE registers are indexed by the OSD number, not
 * by the blender input the OSD is routed to (as in the Amlogic vendor driver
 * and Neil's prototype).
 *
 * The overlay planes do not scale, rotate or decode AFBC (the hardware has
 * scalers and MALI AFBC surfaces for OSD2/OSD3; not implemented here).
 *
 * Copyright (C) 2026 Glenn Schuurman
 */

#include <linux/bitfield.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_device.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>

#include "meson_osd_plane.h"
#include "meson_registers.h"
#include "meson_viu.h"

/* Blender input selector value for "no OSD" (as the vendor driver uses) */
#define OSD_BLEND_REORDER_NONE	4

/* Line buffer limit of the OSD2/OSD3 path, conservative */
#define MESON_OSD_OVERLAY_MAX_WIDTH	1920

struct meson_osd_overlay_desc {
	const char *name;
	unsigned int osd;	/* 2 or 3: value for the blender reorder field */
	unsigned int din;	/* OSD blend input the layer is routed to */
	unsigned int zpos;
	u32 ctrl_stat;
	u32 ctrl_stat2;
	u32 blk0_cfg[5];
	u32 scope_h;
	u32 scope_v;
};

/* Ordered bottom to top: the planes are registered in this order. */
static const struct meson_osd_overlay_desc meson_osd_overlays[] = {
	{
		.name = "meson_osd3_plane",
		.osd = 3,
		.din = 2,
		.zpos = 2,
		.ctrl_stat = VIU_OSD3_CTRL_STAT,
		.ctrl_stat2 = VIU_OSD3_CTRL_STAT2,
		.blk0_cfg = { VIU_OSD3_BLK0_CFG_W0, VIU_OSD3_BLK0_CFG_W1,
			      VIU_OSD3_BLK0_CFG_W2, VIU_OSD3_BLK0_CFG_W3,
			      VIU_OSD3_BLK0_CFG_W4 },
		.scope_h = VIU_OSD_BLEND_DIN2_SCOPE_H,
		.scope_v = VIU_OSD_BLEND_DIN2_SCOPE_V,
	},
	{
		.name = "meson_osd2_plane",
		.osd = 2,
		.din = 3,
		.zpos = 3,
		.ctrl_stat = VIU_OSD2_CTRL_STAT,
		.ctrl_stat2 = VIU_OSD2_CTRL_STAT2,
		.blk0_cfg = { VIU_OSD2_BLK0_CFG_W0, VIU_OSD2_BLK0_CFG_W1,
			      VIU_OSD2_BLK0_CFG_W2, VIU_OSD2_BLK0_CFG_W3,
			      VIU_OSD2_BLK0_CFG_W4 },
		.scope_h = VIU_OSD_BLEND_DIN1_SCOPE_H,
		.scope_v = VIU_OSD_BLEND_DIN1_SCOPE_V,
	},
};

struct meson_osd_plane {
	struct drm_plane base;
	struct meson_drm *priv;
	const struct meson_osd_overlay_desc *desc;
	struct meson_osd_overlay_state *st;
};
#define to_meson_osd_plane(x) container_of(x, struct meson_osd_plane, base)

/*
 * VIU_OSD_BLEND_CTRL value used when only OSD1 is enabled: exactly what
 * meson_viu_init() programs, so OSD1 behaves as before.
 */
static u32 meson_osd_blend_ctrl_osd1_only(void)
{
	return (u32)VIU_OSD_BLEND_REORDER(0, 1) |
	       (u32)VIU_OSD_BLEND_REORDER(1, 0) |
	       (u32)VIU_OSD_BLEND_REORDER(2, 0) |
	       (u32)VIU_OSD_BLEND_REORDER(3, 0) |
	       (u32)VIU_OSD_BLEND_DIN_EN(1) |
	       (u32)VIU_OSD_BLEND1_DIN3_BYPASS_TO_DOUT1 |
	       (u32)VIU_OSD_BLEND1_DOUT_BYPASS_TO_BLEND2 |
	       (u32)VIU_OSD_BLEND_DIN0_BYPASS_TO_DOUT0 |
	       (u32)VIU_OSD_BLEND_BLEN2_PREMULT_EN(1) |
	       (u32)VIU_OSD_BLEND_HOLD_LINES(4);
}

/*
 * Program the OSD blender and the VPP OSD2 slot for the overlays that are
 * active. Called from the vsync interrupt, or directly when the CRTC is
 * going down.
 */
static void meson_osd_blend_apply(struct meson_drm *priv)
{
	u32 din_en = BIT(0), ctrl;
	u32 reorder[4] = { 1, OSD_BLEND_REORDER_NONE, OSD_BLEND_REORDER_NONE,
			   OSD_BLEND_REORDER_NONE };
	bool any = false;
	unsigned int i;

	for (i = 0; i < priv->num_osd_overlays; i++) {
		const struct meson_osd_overlay_desc *desc =
			priv->osd_overlay_desc[i];
		struct meson_osd_overlay_state *st = &priv->viu.osd_ovl[i];

		if (!st->active)
			continue;
		any = true;
		din_en |= BIT(desc->din);
		reorder[desc->din] = desc->osd;
	}

	if (!any) {
		writel_relaxed(meson_osd_blend_ctrl_osd1_only(),
			       priv->io_base + _REG(VIU_OSD_BLEND_CTRL));
		writel_relaxed(OSD_BLEND_PATH_SEL_ENABLE,
			       priv->io_base + _REG(OSD2_BLEND_SRC_CTRL));
		return;
	}

	/* OSD1 through blend0, the overlays through blend1, both into blend2 */
	ctrl = (u32)VIU_OSD_BLEND_REORDER(0, reorder[0]) |
	       (u32)VIU_OSD_BLEND_REORDER(1, reorder[1]) |
	       (u32)VIU_OSD_BLEND_REORDER(2, reorder[2]) |
	       (u32)VIU_OSD_BLEND_REORDER(3, reorder[3]) |
	       (u32)VIU_OSD_BLEND_DIN_EN(din_en) |
	       (u32)VIU_OSD_BLEND_BLEN2_PREMULT_EN(3) |
	       (u32)VIU_OSD_BLEND_HOLD_LINES(4);
	writel_relaxed(ctrl, priv->io_base + _REG(VIU_OSD_BLEND_CTRL));

	writel_relaxed(priv->viu.osd_ovl_blend1_size,
		       priv->io_base + _REG(VIU_OSD_BLEND_BLEND1_SIZE));

	/* everything leaves through DOUT0: the VPP OSD2 slot stays off */
	writel_relaxed(OSD_BLEND_PATH_SEL_ENABLE,
		       priv->io_base + _REG(OSD2_BLEND_SRC_CTRL));
}

static void meson_osd_overlay_hw_disable(struct meson_drm *priv,
					 unsigned int i)
{
	const struct meson_osd_overlay_desc *desc = priv->osd_overlay_desc[i];

	writel_bits_relaxed(OSD_ENABLE | OSD_BLK0_ENABLE, 0,
			    priv->io_base + _REG(desc->ctrl_stat));
}

/* Called from the vsync interrupt (meson_crtc_irq) */
void meson_osd_overlays_irq(struct meson_drm *priv)
{
	bool changed = false;
	unsigned long flags;
	unsigned int i, j;

	spin_lock_irqsave(&priv->drm->event_lock, flags);

	for (i = 0; i < priv->num_osd_overlays; i++) {
		const struct meson_osd_overlay_desc *desc =
			priv->osd_overlay_desc[i];
		struct meson_osd_overlay_state *st = &priv->viu.osd_ovl[i];

		if (!st->commit)
			continue;
		st->commit = false;

		if (!st->enabled) {
			if (st->active) {
				meson_osd_overlay_hw_disable(priv, i);
				st->active = false;
				changed = true;
			}
			continue;
		}

		meson_canvas_config(priv->canvas, priv->canvas_id_osd_ovl[i],
				    st->addr, st->stride, st->height,
				    MESON_CANVAS_WRAP_NONE,
				    MESON_CANVAS_BLKMODE_LINEAR, 0);

		writel_relaxed(st->ctrl_stat2,
			       priv->io_base + _REG(desc->ctrl_stat2));
		for (j = 0; j < 5; j++)
			writel_relaxed(st->blk0_cfg[j],
				       priv->io_base + _REG(desc->blk0_cfg[j]));
		writel_relaxed(st->scope_h, priv->io_base + _REG(desc->scope_h));
		writel_relaxed(st->scope_v, priv->io_base + _REG(desc->scope_v));
		writel_relaxed(st->ctrl_stat,
			       priv->io_base + _REG(desc->ctrl_stat));

		if (!st->active)
			changed = true;
		st->active = true;
	}

	if (changed)
		meson_osd_blend_apply(priv);

	spin_unlock_irqrestore(&priv->drm->event_lock, flags);
}

/* The CRTC is being disabled: turn the overlays off right away. */
void meson_osd_overlays_crtc_disable(struct meson_drm *priv)
{
	bool changed = false;
	unsigned int i;

	for (i = 0; i < priv->num_osd_overlays; i++) {
		struct meson_osd_overlay_state *st = &priv->viu.osd_ovl[i];

		if (st->active) {
			meson_osd_overlay_hw_disable(priv, i);
			changed = true;
		}
		st->active = false;
		st->enabled = false;
		st->commit = false;
	}

	if (changed)
		meson_osd_blend_apply(priv);
}

/* The CRTC is being enabled with @mode */
void meson_osd_overlays_crtc_enable(struct meson_drm *priv,
				    const struct drm_display_mode *mode)
{
	if (!priv->num_osd_overlays)
		return;

	/* blend1 is a full-screen canvas; the VPP OSD2 slot covers it all */
	priv->viu.osd_ovl_blend1_size = mode->vdisplay << 16 | mode->hdisplay;
	writel_relaxed(0 << 16 | (mode->hdisplay - 1),
		       priv->io_base + _REG(VPP_OSD2_BLD_H_SCOPE));
	writel_relaxed(0 << 16 | (mode->vdisplay - 1),
		       priv->io_base + _REG(VPP_OSD2_BLD_V_SCOPE));
}

void meson_osd_overlays_flush(struct meson_drm *priv)
{
	unsigned int i;

	for (i = 0; i < priv->num_osd_overlays; i++)
		priv->viu.osd_ovl[i].commit = true;
}

static int meson_osd_plane_atomic_check(struct drm_plane *plane,
					struct drm_atomic_state *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct meson_osd_plane *mp = to_meson_osd_plane(plane);
	struct drm_framebuffer *fb = new_state->fb;
	struct drm_crtc_state *crtc_state;
	struct drm_gem_dma_object *gem;
	int ret;

	if (!new_state->crtc || !fb)
		return 0;

	crtc_state = drm_atomic_get_crtc_state(state, new_state->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);

	ret = drm_atomic_helper_check_plane_state(new_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  true, true);
	if (ret || !new_state->visible)
		return ret;

	if (crtc_state->mode.flags & DRM_MODE_FLAG_INTERLACE) {
		drm_dbg_kms(plane->dev, "%s: no interlaced output support\n",
			    mp->desc->name);
		return -EINVAL;
	}

	if (drm_rect_width(&new_state->dst) > MESON_OSD_OVERLAY_MAX_WIDTH)
		return -EINVAL;

	/* The canvas works in units of 8 bytes */
	gem = drm_fb_dma_get_gem_obj(fb, 0);
	if ((fb->pitches[0] & 7) || ((gem->dma_addr + fb->offsets[0]) & 7))
		return -EINVAL;

	return 0;
}

static void meson_osd_plane_atomic_update(struct drm_plane *plane,
					  struct drm_atomic_state *state)
{
	struct meson_osd_plane *mp = to_meson_osd_plane(plane);
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct meson_drm *priv = mp->priv;
	struct meson_osd_overlay_state *st = mp->st;
	struct drm_framebuffer *fb = new_state->fb;
	struct drm_rect *src = &new_state->src;
	struct drm_rect *dst = &new_state->dst;
	unsigned int index = mp - priv->osd_overlay_planes_mem;
	struct drm_gem_dma_object *gem;
	u32 blk0_w0, ctrl_stat2;
	bool replace_alpha;
	unsigned long flags;

	if (!new_state->visible) {
		spin_lock_irqsave(&priv->drm->event_lock, flags);
		st->enabled = false;
		spin_unlock_irqrestore(&priv->drm->event_lock, flags);
		return;
	}

	blk0_w0 = priv->canvas_id_osd_ovl[index] << OSD_CANVAS_SEL |
		  OSD_ENDIANNESS_LE;

	switch (fb->format->format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
		blk0_w0 |= OSD_BLK_MODE_32 | OSD_COLOR_MATRIX_32_ARGB;
		break;
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		blk0_w0 |= OSD_BLK_MODE_32 | OSD_COLOR_MATRIX_32_ABGR;
		break;
	case DRM_FORMAT_RGB888:
		blk0_w0 |= OSD_BLK_MODE_24 | OSD_COLOR_MATRIX_24_RGB;
		break;
	case DRM_FORMAT_RGB565:
		blk0_w0 |= OSD_BLK_MODE_16 | OSD_COLOR_MATRIX_16_RGB565;
		break;
	}

	/* Use the pixel alpha only for formats that have one, unless told not to */
	replace_alpha = !fb->format->has_alpha ||
			new_state->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE;

	ctrl_stat2 = readl_relaxed(priv->io_base +
				   _REG(mp->desc->ctrl_stat2));
	if (replace_alpha)
		ctrl_stat2 |= OSD_REPLACE_EN;
	else
		ctrl_stat2 &= ~OSD_REPLACE_EN;

	gem = drm_fb_dma_get_gem_obj(fb, 0);

	spin_lock_irqsave(&priv->drm->event_lock, flags);

	/* Enable OSD and BLK0, global alpha 1.0 */
	st->ctrl_stat = OSD_ENABLE | (0x100 << OSD_GLOBAL_ALPHA_SHIFT) |
			OSD_BLK0_ENABLE;
	st->ctrl_stat2 = ctrl_stat2;
	st->blk0_cfg[0] = blk0_w0;

	/* (end << 16 | start), end inclusive */
	st->blk0_cfg[1] = ((src->x2 >> 16) - 1) << 16 | (src->x1 >> 16);
	st->blk0_cfg[2] = ((src->y2 >> 16) - 1) << 16 | (src->y1 >> 16);
	st->blk0_cfg[3] = (dst->x2 - 1) << 16 | dst->x1;
	st->blk0_cfg[4] = (dst->y2 - 1) << 16 | dst->y1;
	st->scope_h = (dst->x2 - 1) << 16 | dst->x1;
	st->scope_v = (dst->y2 - 1) << 16 | dst->y1;

	st->addr = gem->dma_addr + fb->offsets[0];
	st->stride = fb->pitches[0];
	st->height = fb->height;
	st->enabled = true;

	spin_unlock_irqrestore(&priv->drm->event_lock, flags);
}

static void meson_osd_plane_atomic_disable(struct drm_plane *plane,
					   struct drm_atomic_state *state)
{
	struct meson_osd_plane *mp = to_meson_osd_plane(plane);
	struct meson_drm *priv = mp->priv;
	unsigned long flags;

	/*
	 * Turned off at the next vsync (meson_osd_overlays_irq), or right away
	 * by meson_osd_overlays_crtc_disable() when the CRTC goes down.
	 */
	spin_lock_irqsave(&priv->drm->event_lock, flags);
	mp->st->enabled = false;
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);
}

static const struct drm_plane_helper_funcs meson_osd_plane_helper_funcs = {
	.atomic_check	= meson_osd_plane_atomic_check,
	.atomic_update	= meson_osd_plane_atomic_update,
	.atomic_disable	= meson_osd_plane_atomic_disable,
};

static const struct drm_plane_funcs meson_osd_plane_funcs = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.destroy		= drm_plane_cleanup,
	.reset			= drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_plane_destroy_state,
};

static const u32 meson_osd_overlay_formats[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_RGB888,
	DRM_FORMAT_RGB565,
};

static const u64 meson_osd_overlay_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

/* Create up to @count (0..2) overlay planes: OSD2, then OSD3 */
int meson_osd_overlays_create(struct meson_drm *priv, unsigned int count)
{
	unsigned int first, i;
	int ret;

	priv->num_osd_overlays = 0;

	if (!meson_vpu_is_compatible(priv, VPU_COMPATIBLE_G12A) || !count)
		return 0;

	count = min_t(unsigned int, count, ARRAY_SIZE(meson_osd_overlays));
	/* OSD2 is the last table entry; with one overlay use only OSD2 */
	first = ARRAY_SIZE(meson_osd_overlays) - count;

	priv->osd_overlay_planes_mem =
		devm_kcalloc(priv->drm->dev, count,
			     sizeof(*priv->osd_overlay_planes_mem), GFP_KERNEL);
	if (!priv->osd_overlay_planes_mem)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct meson_osd_plane *mp = &priv->osd_overlay_planes_mem[i];
		const struct meson_osd_overlay_desc *desc =
			&meson_osd_overlays[first + i];

		ret = meson_canvas_alloc(priv->canvas,
					 &priv->canvas_id_osd_ovl[i]);
		if (ret)
			goto err_canvas;

		mp->priv = priv;
		mp->desc = desc;
		mp->st = &priv->viu.osd_ovl[i];
		priv->osd_overlay_desc[i] = desc;

		ret = drm_universal_plane_init(priv->drm, &mp->base, 0xFF,
					       &meson_osd_plane_funcs,
					       meson_osd_overlay_formats,
					       ARRAY_SIZE(meson_osd_overlay_formats),
					       meson_osd_overlay_modifiers,
					       DRM_PLANE_TYPE_OVERLAY,
					       desc->name);
		if (ret) {
			meson_canvas_free(priv->canvas,
					  priv->canvas_id_osd_ovl[i]);
			goto err_canvas;
		}

		drm_plane_helper_add(&mp->base, &meson_osd_plane_helper_funcs);
		drm_plane_create_zpos_immutable_property(&mp->base, desc->zpos);
		drm_plane_create_blend_mode_property(&mp->base,
					BIT(DRM_MODE_BLEND_PIXEL_NONE) |
					BIT(DRM_MODE_BLEND_PREMULTI) |
					BIT(DRM_MODE_BLEND_COVERAGE));

		priv->num_osd_overlays++;
	}

	return 0;

err_canvas:
	while (i--)
		meson_canvas_free(priv->canvas, priv->canvas_id_osd_ovl[i]);
	priv->num_osd_overlays = 0;
	return ret;
}

void meson_osd_overlays_free_canvas(struct meson_drm *priv)
{
	unsigned int i;

	for (i = 0; i < priv->num_osd_overlays; i++)
		meson_canvas_free(priv->canvas, priv->canvas_id_osd_ovl[i]);
}
