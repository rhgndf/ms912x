// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2026 Ho Jie Feng <hjf3108@gmail.com>
 */

#include <linux/array_size.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/types.h>
#include <linux/usb.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_rect.h>

#include "ms91xx.h"

static int ms91xx_usb_suspend(struct usb_interface *interface,
			      pm_message_t message)
{
	struct ms91xx_device *ms91xx = usb_get_intfdata(interface);
	int ret;

	ret = drm_mode_config_helper_suspend(&ms91xx->drm);
	if (ret)
		return ret;

	ms91xx_stop_io(ms91xx);
	return 0;
}

static int ms91xx_usb_resume(struct usb_interface *interface)
{
	struct ms91xx_device *ms91xx = usb_get_intfdata(interface);

	return drm_mode_config_helper_resume(&ms91xx->drm);
}

DEFINE_DRM_GEM_FOPS(ms91xx_driver_fops);

static const struct drm_driver ms91xx_drm_driver = {
	.driver_features = DRIVER_ATOMIC | DRIVER_GEM | DRIVER_MODESET,

	/* GEM hooks */
	.fops = &ms91xx_driver_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
	DRM_FBDEV_SHMEM_DRIVER_OPS,

	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = DRIVER_MAJOR,
	.minor = DRIVER_MINOR,
};

static const struct drm_mode_config_funcs ms91xx_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct drm_mode_config_helper_funcs
ms91xx_mode_config_helper_funcs = {
	.atomic_commit_tail = drm_atomic_helper_commit_tail_rpm,
};

static const struct ms91xx_mode ms91xx_mode_list[] = {
	/* Found in captures of the Windows driver and dumped from device */
	MS91XX_MODE(720,   480, 60, 0x02), /* 60.00 Hz */
	MS91XX_MODE(720,   576, 50, 0x11), /* 50.00 Hz */
	MS91XX_MODE(1280,  720, 50, 0x13), /* 50.00 Hz */
	MS91XX_MODE(1920, 1080, 50, 0x1f), /* 50.00 Hz */
	MS91XX_MODE(1920, 1080, 30, 0x22), /* 30.00 Hz */
	MS91XX_MODE(640,   480, 60, 0x40), /* 59.94 Hz */
	MS91XX_MODE(800,   600, 60, 0x42), /* 60.32 Hz */
	MS91XX_MODE(800,   600, 75, 0x44), /* 75.00 Hz */
	MS91XX_MODE(1024,  768, 60, 0x47), /* 60.00 Hz */
	MS91XX_MODE(1024,  768, 75, 0x49), /* 75.03 Hz */
	MS91XX_MODE(1152,  864, 60, 0x4c), /* 60.00 Hz */
	MS91XX_MODE(1280,  600, 60, 0x4e), /* 60.00 Hz */
	MS91XX_MODE(1280,  720, 60, 0x4f), /* 60.00 Hz */
	MS91XX_MODE(1280,  768, 60, 0x54), /* 59.87 Hz */
	MS91XX_MODE(1280,  768, 75, 0x56), /* 74.89 Hz */
	MS91XX_MODE(1280,  800, 60, 0x57), /* 59.81 Hz */
	MS91XX_MODE(1280,  960, 60, 0x5b), /* 60.00 Hz */
	MS91XX_MODE(1280, 1024, 60, 0x60), /* 60.02 Hz */
	MS91XX_MODE(1280, 1024, 75, 0x61), /* 75.02 Hz */
	MS91XX_MODE(1360,  768, 60, 0x64), /* 60.02 Hz */
	MS91XX_MODE(1366,  768, 60, 0x66), /* 59.79 Hz */
	MS91XX_MODE(1400, 1050, 60, 0x67), /* 59.98 Hz */
	MS91XX_MODE(1440,  900, 60, 0x6b), /* 59.89 Hz */
	MS91XX_MODE(1600, 1200, 60, 0x73), /* 60.00 Hz */
	MS91XX_MODE(1680, 1050, 60, 0x78), /* 59.95 Hz */
	MS91XX_MODE(1920, 1080, 60, 0x81), /* 60.00 Hz */
};

#define MS91XX_POWER_ON_DELAY_MS	100

static bool ms91xx_can_program_timings(const struct ms91xx_device *ms91xx)
{
	return ms91xx->chip &&
	       (ms91xx->port_type == MS91XX_VIDEO_PORT_HDMI ||
		ms91xx->port_type == MS91XX_VIDEO_PORT_VGA ||
		ms91xx->port_type == MS91XX_VIDEO_PORT_DIGITAL);
}

static const struct ms91xx_mode *
ms91xx_get_mode(struct ms91xx_device *ms91xx,
		const struct drm_display_mode *mode, bool programmable)
{
	unsigned int i;
	int width = mode->hdisplay;
	int height = mode->vdisplay;
	int hz = drm_mode_vrefresh(mode);

	for (i = 0; i < ms91xx->num_custom_modes; i++) {
		const struct ms91xx_custom_mode *custom = &ms91xx->custom_modes[i];

		if (programmable) {
			if (custom->display_mode.clock == mode->clock &&
			    drm_mode_match(&custom->display_mode, mode,
					   DRM_MODE_MATCH_TIMINGS |
					   DRM_MODE_MATCH_FLAGS |
					   DRM_MODE_MATCH_3D_FLAGS))
				return &custom->mode;
		} else if (!((custom->display_mode.flags ^ mode->flags) &
			     DRM_MODE_FLAG_INTERLACE) &&
			   custom->mode.width == width &&
			   custom->mode.height == height && custom->mode.hz == hz) {
			return &custom->mode;
		}
	}

	if (programmable || (mode->flags & DRM_MODE_FLAG_INTERLACE))
		return NULL;

	for (i = 0; i < ARRAY_SIZE(ms91xx_mode_list); i++) {
		if (ms91xx_mode_list[i].width == width &&
		    ms91xx_mode_list[i].height == height &&
		    ms91xx_mode_list[i].hz == hz) {
			return &ms91xx_mode_list[i];
		}
	}
	return NULL;
}

static enum drm_mode_status
ms91xx_select_mode(struct ms91xx_device *ms91xx,
		    const struct drm_display_mode *mode,
		    const struct ms91xx_mode **firmware_mode)
{
	bool programmable = ms91xx_can_program_timings(ms91xx);

	*firmware_mode = ms91xx_get_mode(ms91xx, mode, programmable);
	if (*firmware_mode)
		return MODE_OK;

	return programmable ? ms91xx_programmable_mode_valid(mode) : MODE_BAD;
}

static int ms91xx_plane_atomic_check(struct drm_plane *plane,
				     struct drm_atomic_commit *state)
{
	struct drm_plane_state *old_plane_state;
	struct drm_plane_state *new_plane_state;
	struct drm_crtc_state *crtc_state = NULL;

	old_plane_state = drm_atomic_get_old_plane_state(state, plane);
	new_plane_state = drm_atomic_get_new_plane_state(state, plane);
	if (new_plane_state->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state,
							   new_plane_state->crtc);

	/*
	 * A mode set does change how the device interprets the framebuffer
	 * so ask for a full plane update for the first frame after one.
	 */
	new_plane_state->ignore_damage_clips =
		old_plane_state->fb != new_plane_state->fb ||
		(crtc_state && drm_atomic_crtc_needs_modeset(crtc_state));

	return drm_atomic_helper_check_plane_state(new_plane_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING, false, false);
}

static void ms91xx_clear_rect(struct drm_rect *rect)
{
	rect->x1 = INT_MAX;
	rect->y1 = INT_MAX;
	rect->x2 = 0;
	rect->y2 = 0;
}

static void ms91xx_merge_rects(struct drm_rect *dest, struct drm_rect *r1,
			       struct drm_rect *r2)
{
	dest->x1 = min(r1->x1, r2->x1);
	dest->y1 = min(r1->y1, r2->y1);
	dest->x2 = max(r1->x2, r2->x2);
	dest->y2 = max(r1->y2, r2->y2);
}

static void ms91xx_plane_atomic_update(struct drm_plane *plane,
				       struct drm_atomic_commit *state)
{
	struct drm_plane_state *old_plane_state;
	struct drm_plane_state *new_plane_state;
	struct drm_crtc_state *new_crtc_state;
	struct drm_shadow_plane_state *shadow_plane_state;
	struct ms91xx_device *ms91xx = to_ms91xx(plane->dev);
	struct drm_rect current_rect, rect, src;

	old_plane_state = drm_atomic_get_old_plane_state(state, plane);
	new_plane_state = drm_atomic_get_new_plane_state(state, plane);

	if (!new_plane_state->fb)
		return;
	new_crtc_state = drm_atomic_get_new_crtc_state(state,
						       new_plane_state->crtc);
	shadow_plane_state = to_drm_shadow_plane_state(new_plane_state);

	/* Damage from the previous mode may not fit the new framebuffer. */
	if (drm_atomic_crtc_needs_modeset(new_crtc_state))
		ms91xx_clear_rect(&ms91xx->update_rect);

	/* The device accepts only one rectangle per vblank. */
	if (drm_atomic_helper_damage_merged(old_plane_state, new_plane_state,
					    &current_rect)) {
		drm_rect_fp_to_int(&src, &new_plane_state->src);
		if (!drm_rect_intersect(&current_rect, &src))
			return;

		/*
		 * The device double buffers, so we need to send the update
		 * rects of the last two frames.
		 */
		ms91xx_merge_rects(&rect, &current_rect, &ms91xx->update_rect);
		drm_rect_intersect(&rect, &src);
		if (ms91xx_fb_send_rect(new_plane_state->fb,
				       &shadow_plane_state->data[0],
				       &shadow_plane_state->fmtcnv_state,
				       &rect, &src)) {
			/* In case of error, merge the rects to update later */
			ms91xx->update_rect = rect;
		} else {
			ms91xx->update_rect = current_rect;
		}
	}
}

static const struct drm_plane_helper_funcs ms91xx_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = ms91xx_plane_atomic_check,
	.atomic_update = ms91xx_plane_atomic_update,
};

static const struct drm_plane_funcs ms91xx_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static void ms91xx_crtc_atomic_enable(struct drm_crtc *crtc,
				      struct drm_atomic_commit *state)
{
	const struct drm_crtc_state *old_crtc_state =
		drm_atomic_get_old_crtc_state(state, crtc);
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	const struct drm_display_mode *mode = &crtc_state->mode;
	struct drm_device *dev = crtc->dev;
	struct ms91xx_device *ms91xx = to_ms91xx(dev);
	const struct ms91xx_mode *ms_mode;
	int ret;

	ms91xx_stop_io(ms91xx);

	if (ms91xx_select_mode(ms91xx, mode, &ms_mode) != MODE_OK) {
		drm_dbg(dev, "unsupported mode passed to CRTC enable\n");
		return;
	}

	/* Powering on again may asynchronously restore the firmware default mode. */
	if (!old_crtc_state->active) {
		ret = ms91xx_power_on(ms91xx);
		if (ret) {
			drm_dbg(dev, "failed to power on display: %d\n", ret);
			return;
		}

		msleep(MS91XX_POWER_ON_DELAY_MS);
	}

	if (ms_mode) {
		ret = ms91xx_set_resolution(ms91xx, ms_mode, NULL);
	} else {
		const struct ms91xx_mode custom = {
			.width = mode->hdisplay,
			.height = mode->vdisplay,
			.mode = MS91XX_MODE_PROGRAMMABLE,
		};

		ret = ms91xx_set_resolution(ms91xx, &custom, mode);
	}
	if (ret)
		drm_dbg(dev, "failed to set display mode: %d\n", ret);
}

static void ms91xx_crtc_atomic_disable(struct drm_crtc *crtc,
				       struct drm_atomic_commit *state)
{
	const struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_device *dev = crtc->dev;
	struct ms91xx_device *ms91xx = to_ms91xx(dev);
	int ret;

	ms91xx_stop_io(ms91xx);
	if (crtc_state->active)
		return;

	ret = ms91xx_power_off(ms91xx);
	if (ret && ret != -ENODEV)
		drm_dbg(dev, "failed to power off display: %d\n", ret);
}

static enum drm_mode_status
ms91xx_crtc_mode_valid(struct drm_crtc *crtc,
		       const struct drm_display_mode *mode)
{
	struct ms91xx_device *ms91xx = to_ms91xx(crtc->dev);
	const struct ms91xx_mode *ms_mode;

	return ms91xx_select_mode(ms91xx, mode, &ms_mode);
}

static const struct drm_crtc_helper_funcs ms91xx_crtc_helper_funcs = {
	.mode_valid = ms91xx_crtc_mode_valid,
	.atomic_check = drm_crtc_helper_atomic_check,
	.atomic_enable = ms91xx_crtc_atomic_enable,
	.atomic_disable = ms91xx_crtc_atomic_disable,
};

static const struct drm_crtc_funcs ms91xx_crtc_funcs = {
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static const u32 ms91xx_plane_formats[] = {
	DRM_FORMAT_XRGB8888,
};

static const u8 ms91xx_bulk_out_endpoints[] = {
	MS91XX_BULK_OUT_ENDPOINT, 0
};

static int ms91xx_usb_probe(struct usb_interface *interface,
			    const struct usb_device_id *id)
{
	int ret;
	unsigned int i;
	struct ms91xx_device *ms91xx;
	struct drm_device *dev;
	struct device *dma_dev;
	struct usb_device *usbdev;

	ms91xx = devm_drm_dev_alloc(&interface->dev, &ms91xx_drm_driver,
				    struct ms91xx_device, drm);
	if (IS_ERR(ms91xx))
		return PTR_ERR(ms91xx);

	ms91xx->intf = interface;
	ret = devm_mutex_init(&interface->dev, &ms91xx->ctrl_lock);
	if (ret)
		return ret;

	if (!usb_check_bulk_endpoints(interface, ms91xx_bulk_out_endpoints))
		return -ENXIO;

	ret = ms91xx_detect_chip(ms91xx);
	if (ret) {
		drm_warn(&ms91xx->drm, "unknown chip, using the mode table: %d\n", ret);
	} else {
		ret = ms91xx_read_custom_timing(ms91xx);
		if (ret < 0)
			drm_warn(&ms91xx->drm, "failed to read custom timing: %d\n", ret);
	}
	for (i = 0; i < ms91xx->num_custom_modes; i++) {
		const struct ms91xx_mode *mode = &ms91xx->custom_modes[i].mode;

		drm_info(&ms91xx->drm,
			 "custom mode %dx%d@%d uses mode 0x%02x\n",
			 mode->width, mode->height, mode->hz, mode->mode);
	}

	usbdev = interface_to_usbdev(interface);
	ms91xx->bulk_pipe =
		usb_sndbulkpipe(usbdev, MS91XX_BULK_OUT_ENDPOINT);
	dev = &ms91xx->drm;

	dma_dev = usb_intf_get_dma_device(interface);
	if (dma_dev) {
		drm_dev_set_dma_dev(dev, dma_dev);
		put_device(dma_dev);
	} else {
		drm_warn(dev,
			 "buffer sharing not supported\n"); /* not an error */
	}
	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;

	dev->mode_config.min_width = 0;
	dev->mode_config.max_width = MS91XX_MAX_WIDTH;
	dev->mode_config.min_height = 0;
	dev->mode_config.max_height = MS91XX_MAX_HEIGHT;
	dev->mode_config.funcs = &ms91xx_mode_config_funcs;
	dev->mode_config.helper_private = &ms91xx_mode_config_helper_funcs;

	/* This stops weird behavior in the device */
	ret = ms91xx_set_resolution(ms91xx, &ms91xx_mode_list[0], NULL);
	if (ret)
		return ret;

	/* Match the initially inactive CRTC state. */
	ret = ms91xx_power_off(ms91xx);
	if (ret)
		return ret;

	ret = ms91xx_alloc_urbs(ms91xx);
	if (ret)
		return ret;

	ret = drm_universal_plane_init(dev, &ms91xx->plane, 0,
				       &ms91xx_plane_funcs,
				       ms91xx_plane_formats,
				       ARRAY_SIZE(ms91xx_plane_formats), NULL,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		goto err_free_urbs;

	drm_plane_helper_add(&ms91xx->plane, &ms91xx_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&ms91xx->plane);
	ms91xx_clear_rect(&ms91xx->update_rect);

	ret = drm_crtc_init_with_planes(dev, &ms91xx->crtc, &ms91xx->plane,
					NULL, &ms91xx_crtc_funcs, NULL);
	if (ret)
		goto err_free_urbs;

	drm_crtc_helper_add(&ms91xx->crtc, &ms91xx_crtc_helper_funcs);

	ret = ms91xx_connector_init(ms91xx);
	if (ret)
		goto err_free_urbs;

	drm_mode_config_reset(dev);

	usb_set_intfdata(interface, ms91xx);

	drmm_kms_helper_poll_init(dev);

	ret = drm_dev_register(dev, 0);
	if (ret)
		goto err_free_urbs;

	drm_client_setup(dev, NULL);

	return 0;

err_free_urbs:
	ms91xx_free_urbs(ms91xx);
	return ret;
}

static void ms91xx_usb_disconnect(struct usb_interface *interface)
{
	struct ms91xx_device *ms91xx = usb_get_intfdata(interface);
	struct drm_device *dev = &ms91xx->drm;

	drm_dev_unplug(dev);
	drm_atomic_helper_shutdown(dev);
	ms91xx_free_urbs(ms91xx);
}

static void ms91xx_usb_shutdown(struct usb_interface *interface)
{
	struct ms91xx_device *ms91xx = usb_get_intfdata(interface);

	drm_atomic_helper_shutdown(&ms91xx->drm);
	ms91xx_stop_io(ms91xx);
}

static const struct usb_device_id id_table[] = {
	/* USB 2 */
	{ USB_DEVICE_AND_INTERFACE_INFO(0x534d, 0x6021, 0xff, 0x00, 0x00) },
	/* USB 2 Sometimes this PID will pop up */
	{ USB_DEVICE_AND_INTERFACE_INFO(0x534d, 0x0821, 0xff, 0x00, 0x00) },
	/* USB 3 */
	{ USB_DEVICE_AND_INTERFACE_INFO(0x345f, 0x9132, 0xff, 0x00, 0x00) },
	{ USB_DEVICE_AND_INTERFACE_INFO(0x345f, 0x9133, 0xff, 0x00, 0x00) },
	{ USB_DEVICE_AND_INTERFACE_INFO(0x345f, 0x9135, 0xff, 0x00, 0x00) },
	{ }
};
MODULE_DEVICE_TABLE(usb, id_table);

static struct usb_driver ms91xx_driver = {
	.name = DRIVER_NAME,
	.probe = ms91xx_usb_probe,
	.disconnect = ms91xx_usb_disconnect,
	.suspend = ms91xx_usb_suspend,
	.resume = ms91xx_usb_resume,
	.reset_resume = ms91xx_usb_resume,
	.shutdown = ms91xx_usb_shutdown,
	.id_table = id_table,
};
module_usb_driver(ms91xx_driver);
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
