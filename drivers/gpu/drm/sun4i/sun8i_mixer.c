// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2017 Icenowy Zheng <icenowy@aosc.io>
 *
 * Based on sun4i_backend.c, which is:
 *   Copyright (C) 2015 Free Electrons
 *   Copyright (C) 2015 NextThing Co
 */

#include <linux/component.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reset.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "sun4i_drv.h"
#include "sun8i_csc.h"
#include "sun8i_mixer.h"
#include "sun8i_shadow.h"
#include "sun8i_ui_layer.h"
#include "sun8i_vi_layer.h"
#include "sun50i_planes.h"
#include "sunxi_engine.h"

struct de2_fmt_info {
	u32	drm_fmt;
	u32	de2_fmt;
};

static const struct sun8i_shadow_region sun8i_global_regions[] = {
	{ SUN8I_MIXER_GLOBAL_CTL, 1 },
	{ SUN8I_MIXER_GLOBAL_SIZE, 1 },
	{ }
};

static const struct sun8i_shadow_region sun8i_blender_regions[] = {
	{ 0x000, 17 },
	{ 0x080, 32 },
	{ 0x100, 1 },
	{ }
};

/*
 * DE2 has no blender CSC control at 0x100 and its blender block wraps
 * around at 0x100, so writing it would clobber the pipe control register.
 */
static const struct sun8i_shadow_region sun8i_de2_blender_regions[] = {
	{ 0x000, 17 },
	{ 0x080, 32 },
	{ }
};

static const struct de2_fmt_info de2_formats[] = {
	{
		.drm_fmt = DRM_FORMAT_ARGB8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_ARGB8888,
	},
	{
		.drm_fmt = DRM_FORMAT_ABGR8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_ABGR8888,
	},
	{
		.drm_fmt = DRM_FORMAT_RGBA8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGBA8888,
	},
	{
		.drm_fmt = DRM_FORMAT_BGRA8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGRA8888,
	},
	{
		.drm_fmt = DRM_FORMAT_XRGB8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_XRGB8888,
	},
	{
		.drm_fmt = DRM_FORMAT_XBGR8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_XBGR8888,
	},
	{
		.drm_fmt = DRM_FORMAT_RGBX8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGBX8888,
	},
	{
		.drm_fmt = DRM_FORMAT_BGRX8888,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGRX8888,
	},
	{
		.drm_fmt = DRM_FORMAT_RGB888,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGB888,
	},
	{
		.drm_fmt = DRM_FORMAT_BGR888,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGR888,
	},
	{
		.drm_fmt = DRM_FORMAT_RGB565,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGB565,
	},
	{
		.drm_fmt = DRM_FORMAT_BGR565,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGR565,
	},
	{
		.drm_fmt = DRM_FORMAT_ARGB4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_ARGB4444,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_XRGB4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_ARGB4444,
	},
	{
		.drm_fmt = DRM_FORMAT_ABGR4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_ABGR4444,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_XBGR4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_ABGR4444,
	},
	{
		.drm_fmt = DRM_FORMAT_RGBA4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGBA4444,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_RGBX4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGBA4444,
	},
	{
		.drm_fmt = DRM_FORMAT_BGRA4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGRA4444,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_BGRX4444,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGRA4444,
	},
	{
		.drm_fmt = DRM_FORMAT_ARGB1555,
		.de2_fmt = SUN8I_MIXER_FBFMT_ARGB1555,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_XRGB1555,
		.de2_fmt = SUN8I_MIXER_FBFMT_ARGB1555,
	},
	{
		.drm_fmt = DRM_FORMAT_ABGR1555,
		.de2_fmt = SUN8I_MIXER_FBFMT_ABGR1555,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_XBGR1555,
		.de2_fmt = SUN8I_MIXER_FBFMT_ABGR1555,
	},
	{
		.drm_fmt = DRM_FORMAT_RGBA5551,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGBA5551,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_RGBX5551,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGBA5551,
	},
	{
		.drm_fmt = DRM_FORMAT_BGRA5551,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGRA5551,
	},
	{
		/* for DE2 VI layer which ignores alpha */
		.drm_fmt = DRM_FORMAT_BGRX5551,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGRA5551,
	},
	{
		.drm_fmt = DRM_FORMAT_ARGB2101010,
		.de2_fmt = SUN8I_MIXER_FBFMT_ARGB2101010,
	},
	{
		.drm_fmt = DRM_FORMAT_ABGR2101010,
		.de2_fmt = SUN8I_MIXER_FBFMT_ABGR2101010,
	},
	{
		.drm_fmt = DRM_FORMAT_RGBA1010102,
		.de2_fmt = SUN8I_MIXER_FBFMT_RGBA1010102,
	},
	{
		.drm_fmt = DRM_FORMAT_BGRA1010102,
		.de2_fmt = SUN8I_MIXER_FBFMT_BGRA1010102,
	},
	{
		.drm_fmt = DRM_FORMAT_UYVY,
		.de2_fmt = SUN8I_MIXER_FBFMT_UYVY,
	},
	{
		.drm_fmt = DRM_FORMAT_VYUY,
		.de2_fmt = SUN8I_MIXER_FBFMT_VYUY,
	},
	{
		.drm_fmt = DRM_FORMAT_YUYV,
		.de2_fmt = SUN8I_MIXER_FBFMT_YUYV,
	},
	{
		.drm_fmt = DRM_FORMAT_YVYU,
		.de2_fmt = SUN8I_MIXER_FBFMT_YVYU,
	},
	{
		.drm_fmt = DRM_FORMAT_NV16,
		.de2_fmt = SUN8I_MIXER_FBFMT_NV16,
	},
	{
		.drm_fmt = DRM_FORMAT_NV61,
		.de2_fmt = SUN8I_MIXER_FBFMT_NV61,
	},
	{
		.drm_fmt = DRM_FORMAT_NV12,
		.de2_fmt = SUN8I_MIXER_FBFMT_NV12,
	},
	{
		.drm_fmt = DRM_FORMAT_NV21,
		.de2_fmt = SUN8I_MIXER_FBFMT_NV21,
	},
	{
		.drm_fmt = DRM_FORMAT_YUV422,
		.de2_fmt = SUN8I_MIXER_FBFMT_YUV422,
	},
	{
		.drm_fmt = DRM_FORMAT_YUV420,
		.de2_fmt = SUN8I_MIXER_FBFMT_YUV420,
	},
	{
		.drm_fmt = DRM_FORMAT_YUV411,
		.de2_fmt = SUN8I_MIXER_FBFMT_YUV411,
	},
	{
		.drm_fmt = DRM_FORMAT_YVU422,
		.de2_fmt = SUN8I_MIXER_FBFMT_YUV422,
	},
	{
		.drm_fmt = DRM_FORMAT_YVU420,
		.de2_fmt = SUN8I_MIXER_FBFMT_YUV420,
	},
	{
		.drm_fmt = DRM_FORMAT_YVU411,
		.de2_fmt = SUN8I_MIXER_FBFMT_YUV411,
	},
	{
		.drm_fmt = DRM_FORMAT_P010,
		.de2_fmt = SUN8I_MIXER_FBFMT_P010_YUV,
	},
	{
		.drm_fmt = DRM_FORMAT_P210,
		.de2_fmt = SUN8I_MIXER_FBFMT_P210_YUV,
	},
};

int sun8i_mixer_drm_format_to_hw(u32 format, u32 *hw_format)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(de2_formats); ++i)
		if (de2_formats[i].drm_fmt == format) {
			*hw_format = de2_formats[i].de2_fmt;
			return 0;
		}

	return -EINVAL;
}

/*
 * Copy staged registers to the hardware. Not all of them are double
 * buffered, so this is safe only in the start delay period or while the
 * engine is disabled.
 */
static void sun8i_mixer_write_regs(struct sun8i_mixer *mixer)
{
	sun8i_shadow_flush(mixer->shadow);

	/* Latch double buffered registers at the start of the next frame. */
	if (mixer->cfg->de_type != SUN8I_MIXER_DE33)
		writel(SUN8I_MIXER_GLOBAL_DBUFF_ENABLE,
		       mixer->base + SUN8I_MIXER_GLOBAL_DBUFF);
}

static void sun8i_mixer_commit(struct sunxi_engine *engine,
			       struct drm_crtc *crtc,
			       struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state,
									  crtc);
	struct sun8i_mixer *mixer = engine_to_sun8i_mixer(engine);
	struct drm_plane_state *plane_state;
	struct drm_plane *plane;
	u32 route = 0, pipe_en = 0;

	DRM_DEBUG_DRIVER("Committing changes\n");

	drm_for_each_plane(plane, state->dev) {
		struct sun8i_layer *layer = plane_to_sun8i_layer(plane);
		int w, h, x, y, zpos;
		bool enable;

		if (!(plane->possible_crtcs & drm_crtc_mask(crtc)))
			continue;

		plane_state = drm_atomic_get_new_plane_state(state, plane);
		if (!plane_state)
			plane_state = plane->state;

		enable = plane_state->crtc && plane_state->visible;
		zpos = plane_state->normalized_zpos;
		x = plane_state->dst.x1;
		y = plane_state->dst.y1;
		w = drm_rect_width(&plane_state->dst);
		h = drm_rect_height(&plane_state->dst);

		DRM_DEBUG_DRIVER("  plane %d: chan=%d ovl=%d en=%d zpos=%d x=%d y=%d w=%d h=%d\n",
				 plane->base.id, layer->index, layer->overlay,
				 enable, zpos, x, y, w, h);

		if (!enable)
			continue;

		/* Route layer to pipe based on zpos */
		route |= layer->index << SUN8I_MIXER_BLEND_ROUTE_PIPE_SHIFT(zpos);
		pipe_en |= SUN8I_MIXER_BLEND_PIPE_CTL_EN(zpos);

		sun8i_shadow_write(mixer->blender_shadow,
				   SUN8I_MIXER_BLEND_ATTR_COORD(zpos),
				   SUN8I_MIXER_COORD(x, y));
		sun8i_shadow_write(mixer->blender_shadow,
				   SUN8I_MIXER_BLEND_ATTR_INSIZE(zpos),
				   SUN8I_MIXER_SIZE(w, h));
	}

	sun8i_shadow_write(mixer->blender_shadow,
			   SUN8I_MIXER_BLEND_ROUTE, route);
	sun8i_shadow_write(mixer->blender_shadow,
			   SUN8I_MIXER_BLEND_PIPE_CTL,
			   pipe_en | SUN8I_MIXER_BLEND_PIPE_CTL_FC_EN(0));

	/*
	 * Hardware state is not known and no frame is shown yet which could
	 * be disturbed. With the register command queue, the whole state
	 * goes through it like any other update. It must be the only one
	 * which writes registers.
	 */
	if (drm_atomic_crtc_needs_modeset(crtc_state)) {
		sun8i_shadow_invalidate(mixer->shadow);
		if (mixer->cfg->de_type != SUN8I_MIXER_DE33)
			sun8i_mixer_write_regs(mixer);
	}
}

/*
 * Make the staged registers take effect at the next vblank. Called with
 * the DRM event lock held.
 */
static void sun8i_mixer_arm(struct sunxi_engine *engine, bool in_start_delay)
{
	struct sun8i_mixer *mixer = engine_to_sun8i_mixer(engine);

	if (!sun8i_shadow_dirty(mixer->shadow))
		return;

	mixer->update_pending = true;
	mixer->update_flushed = false;
	mixer->update_late = false;

	/*
	 * The register command queue takes the update at the start of the
	 * next frame, without help of the vblank interrupt. Hand it over
	 * right away, unless scanout is in the start delay period. In that
	 * case the frame before the one this update belongs to did not start
	 * yet. Right after that period the queue is busy for a few lines
	 * with the previous update and must be left alone too.
	 */
	if (mixer->cfg->de_type == SUN8I_MIXER_DE33 && !in_start_delay &&
	    sun8i_shadow_done(mixer->shadow)) {
		sun8i_shadow_flush(mixer->shadow);
		mixer->update_flushed = true;
	}
}

/*
 * Called from the vblank interrupt with the DRM event lock held. Returns
 * true if no armed update is left.
 */
static bool sun8i_mixer_vblank(struct sunxi_engine *engine, bool in_time)
{
	struct sun8i_mixer *mixer = engine_to_sun8i_mixer(engine);

	if (!mixer->update_pending)
		return true;

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33 &&
	    !mixer->update_flushed) {
		/*
		 * The queue is still busy with the previous update. Try
		 * again at the next vblank, once.
		 */
		if (!sun8i_shadow_done(mixer->shadow) && !mixer->update_late) {
			mixer->update_late = true;
			return false;
		}

		sun8i_shadow_flush(mixer->shadow);
		mixer->update_flushed = true;
	}

	/*
	 * The update must reach the hardware before registers are latched at
	 * the end of the start delay period. If the interrupt was served too
	 * late for that, it is still fine if the queue wrote the update at
	 * the start of the frame. Otherwise the queue does that at the start
	 * of the following frame and without it, not all registers are double
	 * buffered, so try again at the next vblank. Give up after one
	 * attempt, a late update is better than none.
	 */
	if (!in_time && !mixer->update_late &&
	    !(mixer->update_flushed && sun8i_shadow_done(mixer->shadow))) {
		mixer->update_late = true;
		return false;
	}

	if (!mixer->update_flushed)
		sun8i_mixer_write_regs(mixer);

	mixer->update_pending = false;

	return true;
}

static struct drm_plane **sun8i_layers_init(struct drm_device *drm,
					    struct sunxi_engine *engine)
{
	struct drm_plane **planes;
	struct sun8i_mixer *mixer = engine_to_sun8i_mixer(engine);
	int plane_cnt = mixer->cfg->ui_num + mixer->cfg->vi_num;
	enum drm_plane_type type;
	int i;

	planes = devm_kzalloc_objs(drm->dev, *planes, plane_cnt + 1);
	if (!planes)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < mixer->cfg->vi_num; i++) {
		struct sun8i_layer *layer;

		if (i == 0 && !mixer->cfg->ui_num)
			type = DRM_PLANE_TYPE_PRIMARY;
		else
			type = DRM_PLANE_TYPE_OVERLAY;

		layer = sun8i_vi_layer_init_one(drm, type, i, i, plane_cnt,
						&mixer->cfg->lay_cfg,
						mixer->shadow, mixer->base,
						mixer->reg_offset);
		if (IS_ERR(layer)) {
			dev_err(drm->dev,
				"Couldn't initialize overlay plane\n");
			return ERR_CAST(layer);
		}

		planes[i] = &layer->plane;
	}

	for (i = 0; i < mixer->cfg->ui_num; i++) {
		unsigned int index = mixer->cfg->vi_num + i;
		struct sun8i_layer *layer;

		if (i == 0)
			type = DRM_PLANE_TYPE_PRIMARY;
		else
			type = DRM_PLANE_TYPE_OVERLAY;

		layer = sun8i_ui_layer_init_one(drm, type, index, index,
						plane_cnt,
						&mixer->cfg->lay_cfg,
						mixer->shadow, mixer->base,
						mixer->reg_offset);
		if (IS_ERR(layer)) {
			dev_err(drm->dev, "Couldn't initialize %s plane\n",
				i ? "overlay" : "primary");
			return ERR_CAST(layer);
		}

		planes[index] = &layer->plane;
	}

	return planes;
}

static struct drm_plane **sun50i_layers_init(struct drm_device *drm,
					     struct sunxi_engine *engine)
{
	struct sun8i_mixer *mixer = engine_to_sun8i_mixer(engine);
	struct drm_plane **planes;
	int i;

	planes = sun50i_planes_setup(mixer->planes_dev, drm,
				     engine->id, mixer->shadow);
	if (IS_ERR(planes))
		return planes;

	for (i = 0; planes[i]; i++)
		sun8i_shadow_write(mixer->blender_shadow,
				   SUN8I_MIXER_BLEND_MODE(i),
				   SUN8I_MIXER_BLEND_MODE_DEF);

	return planes;
}

static void sun8i_mixer_mode_set(struct sunxi_engine *engine,
				 const struct drm_display_mode *mode)
{
	struct sun8i_mixer *mixer = engine_to_sun8i_mixer(engine);
	u32 size, val;
	bool interlaced;

	interlaced = !!(mode->flags & DRM_MODE_FLAG_INTERLACE);
	size = SUN8I_MIXER_SIZE(mode->hdisplay, mode->vdisplay);

	DRM_DEBUG_DRIVER("Updating global size W: %u H: %u\n",
			 mode->hdisplay, mode->vdisplay);

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33)
		writel(size, mixer->top + SUN50I_MIXER_GLOBAL_SIZE);
	else
		sun8i_shadow_write(mixer->global_shadow, SUN8I_MIXER_GLOBAL_SIZE,
				   size);

	sun8i_shadow_write(mixer->blender_shadow,
			   SUN8I_MIXER_BLEND_OUTSIZE, size);

	if (interlaced)
		val = SUN8I_MIXER_BLEND_OUTCTL_INTERLACED;
	else
		val = 0;

	sun8i_shadow_write(mixer->blender_shadow,
			   SUN8I_MIXER_BLEND_OUTCTL, val);

	DRM_DEBUG_DRIVER("Switching display mixer interlaced mode %s\n",
			 interlaced ? "on" : "off");
}

static const struct sunxi_engine_ops sun8i_engine_ops = {
	.commit		= sun8i_mixer_commit,
	.arm		= sun8i_mixer_arm,
	.vblank		= sun8i_mixer_vblank,
	.layers_init	= sun8i_layers_init,
	.mode_set	= sun8i_mixer_mode_set,
};

static const struct sunxi_engine_ops sun50i_engine_ops = {
	.commit		= sun8i_mixer_commit,
	.arm		= sun8i_mixer_arm,
	.vblank		= sun8i_mixer_vblank,
	.layers_init	= sun50i_layers_init,
	.mode_set	= sun8i_mixer_mode_set,
};

static int sun8i_mixer_of_get_id(struct device_node *node)
{
	struct device_node *ep, *remote;
	struct of_endpoint of_ep;

	/* Output port is 1, and we want the first endpoint. */
	ep = of_graph_get_endpoint_by_regs(node, 1, -1);
	if (!ep)
		return -EINVAL;

	remote = of_graph_get_remote_endpoint(ep);
	of_node_put(ep);
	if (!remote)
		return -EINVAL;

	of_graph_parse_endpoint(remote, &of_ep);
	of_node_put(remote);
	return of_ep.id;
}

static int sun8i_mixer_init(struct sun8i_mixer *mixer)
{
	unsigned int base = sun8i_blender_base(mixer);
	int plane_cnt, i;

	mixer->blender_shadow = sun8i_shadow_add_block(mixer->shadow,
						       mixer->base + base,
						       mixer->reg_offset + base, 0x104,
						       mixer->cfg->de_type == SUN8I_MIXER_DE2 ?
						       sun8i_de2_blender_regions :
						       sun8i_blender_regions);
	if (!mixer->blender_shadow)
		return -ENOMEM;

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33) {
		writel(SUN8I_MIXER_GLOBAL_CTL_RT_EN,
		       mixer->top + SUN8I_MIXER_GLOBAL_CTL);
		writel(1, mixer->top + SUN50I_MIXER_GLOBAL_CLK);
	} else {
		mixer->global_shadow = sun8i_shadow_add_block(mixer->shadow,
							      mixer->base, 0, 0x10,
							      sun8i_global_regions);
		if (!mixer->global_shadow)
			return -ENOMEM;
		sun8i_shadow_write(mixer->global_shadow, SUN8I_MIXER_GLOBAL_CTL,
				   SUN8I_MIXER_GLOBAL_CTL_RT_EN);
	}

	/* Set background color to black */
	sun8i_shadow_write(mixer->blender_shadow,
			   SUN8I_MIXER_BLEND_BKCOLOR,
			   SUN8I_MIXER_BLEND_COLOR_BLACK);

	/*
	 * Set fill color of bottom plane to black. Generally not needed
	 * except when VI plane is at bottom (zpos = 0) and enabled.
	 */
	sun8i_shadow_write(mixer->blender_shadow,
			   SUN8I_MIXER_BLEND_PIPE_CTL,
			   SUN8I_MIXER_BLEND_PIPE_CTL_FC_EN(0));
	sun8i_shadow_write(mixer->blender_shadow,
			   SUN8I_MIXER_BLEND_ATTR_FCOLOR(0),
			   SUN8I_MIXER_BLEND_COLOR_BLACK);

	/*
	 * plane_cnt is 0 for DE33. Blend mode will be initialized in
	 * layer init function, where the number of planes is known.
	 */
	plane_cnt = mixer->cfg->vi_num + mixer->cfg->ui_num;
	for (i = 0; i < plane_cnt; i++)
		sun8i_shadow_write(mixer->blender_shadow,
				   SUN8I_MIXER_BLEND_MODE(i),
				   SUN8I_MIXER_BLEND_MODE_DEF);

	/*
	 * Enable all CSC units by default, same as in vendor driver. It
	 * would be tricky to do it without read-modify-write mechanism,
	 * which is not safe on DE2 and newer. Having it enabled all the
	 * time doesn't have negative effects.
	 */
	if (mixer->cfg->de_type == SUN8I_MIXER_DE3) {
		sun8i_de3_ccsc_init(mixer->base);
		sun8i_shadow_write(mixer->blender_shadow,
				   SUN50I_MIXER_BLEND_CSC_CTL,
				   SUN50I_MIXER_BLEND_CSC_CTL_EN(0) |
				   SUN50I_MIXER_BLEND_CSC_CTL_EN(1) |
				   SUN50I_MIXER_BLEND_CSC_CTL_EN(2) |
				   SUN50I_MIXER_BLEND_CSC_CTL_EN(3));
	}

	return 0;
}

static int sun8i_mixer_bind(struct device *dev, struct device *master,
			      void *data)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct drm_device *drm = data;
	struct sun4i_drv *drv = drm->dev_private;
	struct sun8i_mixer *mixer;
	int i, ret;

	/*
	 * The mixer uses single 32-bit register to store memory
	 * addresses, so that it cannot deal with 64-bit memory
	 * addresses.
	 * Restrict the DMA mask so that the mixer won't be
	 * allocated some memory that is too high.
	 */
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret) {
		dev_err(dev, "Cannot do 32-bit DMA.\n");
		return ret;
	}

	mixer = devm_kzalloc_obj(dev, *mixer);
	if (!mixer)
		return -ENOMEM;
	dev_set_drvdata(dev, mixer);
	mixer->engine.node = dev->of_node;

	/*
	 * This assume we have the same DMA constraints for all our the
	 * devices in our pipeline (all the backends, but also the
	 * frontends). This sounds bad, but it has always been the case
	 * for us, and DRM doesn't do per-device allocation either, so
	 * we would need to fix DRM first...
	 *
	 * Always use the first bound backend as the DMA device. While
	 * our device trees always have all backends enabled, some in
	 * the wild may actually have the first one disabled. If both
	 * are enabled, the order in which they are bound is guaranteed
	 * since the driver adds components in order.
	 */
	if (drm_dev_dma_dev(drm) == drm->dev)
		drm_dev_set_dma_dev(drm, dev);

	/*
	 * While this function can fail, we shouldn't do anything
	 * if this happens. Some early DE2 DT entries don't provide
	 * mixer id but work nevertheless because matching between
	 * TCON and mixer is done by comparing node pointers (old
	 * way) instead comparing ids. If this function fails and
	 * id is needed, it will fail during id matching anyway.
	 */
	mixer->engine.id = sun8i_mixer_of_get_id(dev->of_node);

	mixer->cfg = of_device_get_match_data(dev);
	if (!mixer->cfg)
		return -EINVAL;

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33) {
		/*
		 * The original DE33 binding described planes as part of
		 * the mixer, which can't work with more than one mixer.
		 * It was never used by any device tree, so it's not
		 * supported.
		 */
		if (of_property_match_string(dev->of_node, "reg-names", "layers") >= 0 ||
		    !of_property_present(dev->of_node, "allwinner,planes"))
			return dev_err_probe(dev, -EINVAL,
					     "Unsupported DE33 mixer binding, please update the device tree\n");

		mixer->engine.ops = &sun50i_engine_ops;
	} else {
		mixer->engine.ops = &sun8i_engine_ops;
	}

	mixer->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(mixer->base))
		return PTR_ERR(mixer->base);

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33) {
		mixer->top = devm_platform_ioremap_resource_byname(pdev, "top");
		if (IS_ERR(mixer->top))
			return PTR_ERR(mixer->top);

		ret = sun8i_shadow_reg_offset(dev->of_node, 0,
					      &mixer->reg_offset);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Couldn't get register offset\n");
	}

	mixer->reset = devm_reset_control_get(dev, NULL);
	if (IS_ERR(mixer->reset)) {
		dev_err(dev, "Couldn't get our reset line\n");
		return PTR_ERR(mixer->reset);
	}

	ret = reset_control_deassert(mixer->reset);
	if (ret) {
		dev_err(dev, "Couldn't deassert our reset line\n");
		return ret;
	}

	mixer->bus_clk = devm_clk_get(dev, "bus");
	if (IS_ERR(mixer->bus_clk)) {
		dev_err(dev, "Couldn't get the mixer bus clock\n");
		ret = PTR_ERR(mixer->bus_clk);
		goto err_assert_reset;
	}
	clk_prepare_enable(mixer->bus_clk);

	mixer->mod_clk = devm_clk_get(dev, "mod");
	if (IS_ERR(mixer->mod_clk)) {
		dev_err(dev, "Couldn't get the mixer module clock\n");
		ret = PTR_ERR(mixer->mod_clk);
		goto err_disable_bus_clk;
	}

	/*
	 * It seems that we need to enforce that rate for whatever
	 * reason for the mixer to be functional. Make sure it's the
	 * case.
	 */
	if (mixer->cfg->mod_rate)
		clk_set_rate(mixer->mod_clk, mixer->cfg->mod_rate);

	clk_prepare_enable(mixer->mod_clk);

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33) {
		struct platform_device *planes_pdev;
		struct device_node *np;

		np = of_parse_phandle(dev->of_node, "allwinner,planes", 0);
		if (!np) {
			ret = -ENODEV;
			goto err_disable_mod_clk;
		}

		planes_pdev = of_find_device_by_node(np);
		of_node_put(np);
		if (!planes_pdev) {
			ret = -EPROBE_DEFER;
			goto err_disable_mod_clk;
		}
		mixer->planes_dev = &planes_pdev->dev;

		/* Planes driver must not unbind between the check and the link */
		scoped_guard(device, mixer->planes_dev) {
			if (!device_is_bound(mixer->planes_dev))
				ret = -EPROBE_DEFER;
			else if (!device_link_add(dev, mixer->planes_dev,
						  DL_FLAG_AUTOREMOVE_CONSUMER))
				ret = -EINVAL;
		}
		if (ret)
			goto err_put_device;
	}

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33)
		mixer->shadow = sun8i_shadow_init(dev, mixer->top +
						  SUN50I_MIXER_RCQ_CTL,
						  mixer->top +
						  SUN8I_MIXER_GLOBAL_STATUS);
	else
		mixer->shadow = sun8i_shadow_init(dev, NULL, NULL);
	if (!mixer->shadow) {
		ret = -ENOMEM;
		goto err_put_device;
	}

	list_add_tail(&mixer->engine.list, &drv->engine_list);

	/* Reset registers and disable unused sub-engines */
	if (mixer->cfg->de_type == SUN8I_MIXER_DE3) {
		for (i = 0; i < DE3_MIXER_UNIT_SIZE; i += 4)
			writel(0, mixer->base + i);

		writel(0, mixer->base + SUN50I_MIXER_FCE_EN);
		writel(0, mixer->base + SUN50I_MIXER_PEAK_EN);
		writel(0, mixer->base + SUN50I_MIXER_LCTI_EN);
		writel(0, mixer->base + SUN50I_MIXER_BLS_EN);
		writel(0, mixer->base + SUN50I_MIXER_FCC_EN);
		writel(0, mixer->base + SUN50I_MIXER_DNS_EN);
		writel(0, mixer->base + SUN50I_MIXER_DRC_EN);
		writel(0, mixer->base + SUN50I_MIXER_FMT_EN);
		writel(0, mixer->base + SUN50I_MIXER_CDC0_EN);
		writel(0, mixer->base + SUN50I_MIXER_CDC1_EN);
	} else if (mixer->cfg->de_type == SUN8I_MIXER_DE2) {
		for (i = 0; i < DE2_MIXER_UNIT_SIZE; i += 4)
			writel(0, mixer->base + i);

		writel(0, mixer->base + SUN8I_MIXER_FCE_EN);
		writel(0, mixer->base + SUN8I_MIXER_BWS_EN);
		writel(0, mixer->base + SUN8I_MIXER_LTI_EN);
		writel(0, mixer->base + SUN8I_MIXER_PEAK_EN);
		writel(0, mixer->base + SUN8I_MIXER_ASE_EN);
		writel(0, mixer->base + SUN8I_MIXER_FCC);
		writel(0, mixer->base + SUN8I_MIXER_DCSC_EN);
	}

	ret = sun8i_mixer_init(mixer);
	if (ret) {
		list_del(&mixer->engine.list);
		goto err_put_device;
	}

	return 0;

err_put_device:
	if (mixer->cfg->de_type == SUN8I_MIXER_DE33)
		put_device(mixer->planes_dev);
err_disable_mod_clk:
	clk_disable_unprepare(mixer->mod_clk);
err_disable_bus_clk:
	clk_disable_unprepare(mixer->bus_clk);
err_assert_reset:
	reset_control_assert(mixer->reset);
	return ret;
}

static void sun8i_mixer_unbind(struct device *dev, struct device *master,
				 void *data)
{
	struct sun8i_mixer *mixer = dev_get_drvdata(dev);

	list_del(&mixer->engine.list);

	if (mixer->cfg->de_type == SUN8I_MIXER_DE33)
		put_device(mixer->planes_dev);

	clk_disable_unprepare(mixer->mod_clk);
	clk_disable_unprepare(mixer->bus_clk);
	reset_control_assert(mixer->reset);
}

static const struct component_ops sun8i_mixer_ops = {
	.bind	= sun8i_mixer_bind,
	.unbind	= sun8i_mixer_unbind,
};

static int sun8i_mixer_probe(struct platform_device *pdev)
{
	return component_add(&pdev->dev, &sun8i_mixer_ops);
}

static void sun8i_mixer_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &sun8i_mixer_ops);
}

static const struct sun8i_mixer_cfg sun8i_a83t_mixer0_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER0_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {2048},
		.scanline_rgb	= {2048, 2048, 2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.ui_num		= 3,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun8i_a83t_mixer1_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER1_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {2048},
		.scanline_rgb	= {2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.ui_num		= 1,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun8i_h3_mixer0_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER0_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {2048},
		.scanline_rgb	= {2048, 2048, 2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 432000000,
	.ui_num		= 3,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun8i_r40_mixer0_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER0_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {2048},
		.scanline_rgb	= {2048, 2048, 2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 297000000,
	.ui_num		= 3,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun8i_r40_mixer1_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER1_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {2048},
		.scanline_rgb	= {2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 297000000,
	.ui_num		= 1,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun8i_v3s_mixer_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER0_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 2,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_NONE,
		},
		.scanline_yuv	= {1024, 1024},
		.scanline_rgb	= {1024, 1024},
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 150000000,
	.vi_num		= 2,
	.ui_num		= 1,
};

static const struct sun8i_mixer_cfg sun20i_d1_mixer0_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_D1_MIXER0_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {2048},
		.scanline_rgb	= {2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 297000000,
	.ui_num		= 1,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun20i_d1_mixer1_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER1_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
		},
		.scanline_yuv	= {1024},
		.scanline_rgb	= {1024},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 297000000,
	.ui_num		= 0,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun50i_a64_mixer0_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER0_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {4096},
		.scanline_rgb	= {2048, 2048, 2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 297000000,
	.ui_num		= 3,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun50i_a64_mixer1_cfg = {
	.lay_cfg = {
		.ccsc		= CCSC_MIXER1_LAYOUT,
		.de_type	= SUN8I_MIXER_DE2,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_10,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {2048},
		.scanline_rgb	= {2048, 2048},
		.de2_fcc_alpha	= 1,
	},
	.de_type	= SUN8I_MIXER_DE2,
	.mod_rate	= 297000000,
	.ui_num		= 1,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun50i_h6_mixer0_cfg = {
	.lay_cfg = {
		.de_type	= SUN8I_MIXER_DE3,
		.vi_scaler_num	= 1,
		.scaler_type	= {
			SUN8I_SCALER_VI_ED,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
			SUN8I_SCALER_UI,
		},
		.scanline_yuv	= {4096},
		.scanline_rgb	= {2048, 2048, 2048, 2048},
		.scanline_ed	= {2048},
	},
	.de_type	= SUN8I_MIXER_DE3,
	.mod_rate	= 600000000,
	.ui_num		= 3,
	.vi_num		= 1,
};

static const struct sun8i_mixer_cfg sun50i_h616_mixer0_cfg = {
	.de_type	= SUN8I_MIXER_DE33,
	.mod_rate	= 600000000,
};

static const struct of_device_id sun8i_mixer_of_table[] = {
	{
		.compatible = "allwinner,sun8i-a83t-de2-mixer-0",
		.data = &sun8i_a83t_mixer0_cfg,
	},
	{
		.compatible = "allwinner,sun8i-a83t-de2-mixer-1",
		.data = &sun8i_a83t_mixer1_cfg,
	},
	{
		.compatible = "allwinner,sun8i-h3-de2-mixer-0",
		.data = &sun8i_h3_mixer0_cfg,
	},
	{
		.compatible = "allwinner,sun8i-r40-de2-mixer-0",
		.data = &sun8i_r40_mixer0_cfg,
	},
	{
		.compatible = "allwinner,sun8i-r40-de2-mixer-1",
		.data = &sun8i_r40_mixer1_cfg,
	},
	{
		.compatible = "allwinner,sun8i-v3s-de2-mixer",
		.data = &sun8i_v3s_mixer_cfg,
	},
	{
		.compatible = "allwinner,sun20i-d1-de2-mixer-0",
		.data = &sun20i_d1_mixer0_cfg,
	},
	{
		.compatible = "allwinner,sun20i-d1-de2-mixer-1",
		.data = &sun20i_d1_mixer1_cfg,
	},
	{
		.compatible = "allwinner,sun50i-a64-de2-mixer-0",
		.data = &sun50i_a64_mixer0_cfg,
	},
	{
		.compatible = "allwinner,sun50i-a64-de2-mixer-1",
		.data = &sun50i_a64_mixer1_cfg,
	},
	{
		.compatible = "allwinner,sun50i-h6-de3-mixer-0",
		.data = &sun50i_h6_mixer0_cfg,
	},
	{
		.compatible = "allwinner,sun50i-h616-de33-mixer-0",
		.data = &sun50i_h616_mixer0_cfg,
	},
	{ }
};
MODULE_DEVICE_TABLE(of, sun8i_mixer_of_table);

static struct platform_driver sun8i_mixer_platform_driver = {
	.probe		= sun8i_mixer_probe,
	.remove		= sun8i_mixer_remove,
	.driver		= {
		.name		= "sun8i-mixer",
		.of_match_table	= sun8i_mixer_of_table,
	},
};

static int __init sun8i_mixer_module_init(void)
{
	int ret;

	ret = platform_driver_register(&sun50i_planes_platform_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&sun8i_mixer_platform_driver);
	if (ret)
		platform_driver_unregister(&sun50i_planes_platform_driver);

	return ret;
}

static void __exit sun8i_mixer_module_exit(void)
{
	platform_driver_unregister(&sun8i_mixer_platform_driver);
	platform_driver_unregister(&sun50i_planes_platform_driver);
}

module_init(sun8i_mixer_module_init);
module_exit(sun8i_mixer_module_exit);

MODULE_AUTHOR("Icenowy Zheng <icenowy@aosc.io>");
MODULE_DESCRIPTION("Allwinner DE2 Mixer driver");
MODULE_LICENSE("GPL");
