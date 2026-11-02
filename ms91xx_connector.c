// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2026 Ho Jie Feng <hjf3108@gmail.com>
 */

#include <linux/array_size.h>
#include <linux/types.h>

#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_edid.h>
#include <drm/drm_encoder.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_print.h>

#include "ms91xx.h"

static int ms91xx_get_connector_type(struct ms91xx_device *ms91xx)
{
	int port_type;

	port_type = ms91xx_read_byte(ms91xx, MS91XX_REG_VIDEO_PORT);
	if (port_type < 0) {
		drm_warn(&ms91xx->drm,
			 "failed to read video port type: %d\n", port_type);
		ms91xx->port_type = MS91XX_VIDEO_PORT_UNKNOWN;
		return DRM_MODE_CONNECTOR_Unknown;
	}

	ms91xx->port_type = port_type;

	switch (ms91xx->port_type) {
	case MS91XX_VIDEO_PORT_CVBS:
		return DRM_MODE_CONNECTOR_Composite;
	case MS91XX_VIDEO_PORT_VGA:
		return DRM_MODE_CONNECTOR_VGA;
	case MS91XX_VIDEO_PORT_YPBPR:
		return DRM_MODE_CONNECTOR_Component;
	/*
	 * Combo VGA+HDMI device seems to report this as connector type
	 * Since there doesn't seem to be any S-Video devices out there,
	 * set this to HDMI instead.
	 */
	case MS91XX_VIDEO_PORT_SVIDEO:
	case MS91XX_VIDEO_PORT_HDMI:
		return DRM_MODE_CONNECTOR_HDMIA;
	case MS91XX_VIDEO_PORT_DIGITAL:
		return DRM_MODE_CONNECTOR_DPI;
	case MS91XX_VIDEO_PORT_CVBS_SVIDEO:
		return DRM_MODE_CONNECTOR_9PinDIN;
	default:
		drm_warn(&ms91xx->drm,
			 "unknown video port type: %d\n", port_type);
		ms91xx->port_type = MS91XX_VIDEO_PORT_UNKNOWN;
		return DRM_MODE_CONNECTOR_Unknown;
	}
}

static int
ms91xx_get_encoder_type(enum ms91xx_video_port port_type)
{
	switch (port_type) {
	case MS91XX_VIDEO_PORT_VGA:
		return DRM_MODE_ENCODER_DAC;
	case MS91XX_VIDEO_PORT_CVBS:
	case MS91XX_VIDEO_PORT_YPBPR:
	case MS91XX_VIDEO_PORT_CVBS_SVIDEO:
		return DRM_MODE_ENCODER_TVDAC;
	/* See above comment */
	case MS91XX_VIDEO_PORT_SVIDEO:
	case MS91XX_VIDEO_PORT_HDMI:
		return DRM_MODE_ENCODER_TMDS;
	case MS91XX_VIDEO_PORT_DIGITAL:
		return DRM_MODE_ENCODER_DPI;
	case MS91XX_VIDEO_PORT_UNKNOWN:
	default:
		return DRM_MODE_ENCODER_NONE;
	}
}

static int ms91xx_read_edid(void *data, u8 *buf, unsigned int block, size_t len)
{
	struct ms91xx_device *ms91xx = data;
	int offset = block * EDID_LENGTH;
	unsigned int i;
	int ret;

	for (i = 0; i < len; i++) {
		u16 address = MS91XX_REG_EDID_BASE + offset + i;

		ret = ms91xx_read_byte(ms91xx, address);
		if (ret < 0)
			return ret;
		buf[i] = ret;
	}
	return 0;
}

static int ms91xx_add_cea_modes(struct drm_connector *connector,
				const u8 *vics, size_t num_vics)
{
	struct drm_display_mode *mode;
	unsigned int i;
	int count = 0;

	drm_edid_connector_update(connector, NULL);

	for (i = 0; i < num_vics; i++) {
		mode = drm_display_mode_from_cea_vic(connector->dev, vics[i]);
		if (!mode)
			continue;

		if (!count)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static int ms91xx_add_cvbs_svideo_modes(struct drm_connector *connector)
{
	static const u8 vics[] = {
		2,  /* 720x480p60 */
		17, /* 720x576p50 */
	};

	return ms91xx_add_cea_modes(connector, vics, ARRAY_SIZE(vics));
}

static int ms91xx_add_ypbpr_modes(struct drm_connector *connector)
{
	static const u8 vics[] = {
		4,  /* 1280x720p60 */
		16, /* 1920x1080p60 */
		2,  /* 720x480p60 */
		17, /* 720x576p50 */
	};

	return ms91xx_add_cea_modes(connector, vics, ARRAY_SIZE(vics));
}

static int
ms91xx_add_default_hdmi_vga_modes(struct drm_connector *connector)
{
	struct drm_mode_config *mode_config = &connector->dev->mode_config;
	int count;

	drm_edid_connector_update(connector, NULL);
	count = drm_add_modes_noedid(connector, mode_config->max_width,
				     mode_config->max_height);
	if (count)
		drm_set_preferred_mode(connector, 1024, 768);

	return count;
}

static int ms91xx_add_custom_mode(struct drm_connector *connector)
{
	struct ms91xx_device *ms91xx = to_ms91xx(connector->dev);
	struct drm_display_mode *mode;
	unsigned int i;
	int count = 0;

	for (i = 0; i < ms91xx->num_custom_modes; i++) {
		mode = drm_mode_duplicate(
			connector->dev,
			&ms91xx->custom_modes[i].display_mode);
		if (!mode)
			continue;

		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static int ms91xx_connector_get_modes(struct drm_connector *connector)
{
	struct ms91xx_device *ms91xx = to_ms91xx(connector->dev);
	const struct drm_edid *edid;
	int ret = ms91xx_add_custom_mode(connector);

	if (ms91xx->port_type == MS91XX_VIDEO_PORT_CVBS ||
	    ms91xx->port_type == MS91XX_VIDEO_PORT_CVBS_SVIDEO ||
	    ms91xx->port_type == MS91XX_VIDEO_PORT_UNKNOWN)
		return ret + ms91xx_add_cvbs_svideo_modes(connector);

	if (ms91xx->port_type == MS91XX_VIDEO_PORT_YPBPR)
		return ret + ms91xx_add_ypbpr_modes(connector);

	edid = drm_edid_read_custom(connector, ms91xx_read_edid, ms91xx);
	if (!edid)
		return ret + ms91xx_add_default_hdmi_vga_modes(connector);

	if (drm_edid_connector_update(connector, edid) >= 0)
		ret += drm_edid_connector_add_modes(connector);
	drm_edid_free(edid);
	return ret;
}

static enum drm_connector_status ms91xx_detect(struct drm_connector *connector,
					       bool force)
{
	struct ms91xx_device *ms91xx = to_ms91xx(connector->dev);
	int status = ms91xx_read_byte(ms91xx, MS91XX_REG_DISPLAY_STATUS);

	if (status < 0)
		return connector_status_unknown;

	return status == 1 ? connector_status_connected :
			     connector_status_disconnected;
}

static const struct drm_encoder_funcs ms91xx_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static const struct drm_connector_helper_funcs ms91xx_connector_helper_funcs = {
	.get_modes = ms91xx_connector_get_modes,
};

static const struct drm_connector_funcs ms91xx_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.detect = ms91xx_detect,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

int ms91xx_connector_init(struct ms91xx_device *ms91xx)
{
	int ret;
	int connector_type;
	int encoder_type;

	connector_type = ms91xx_get_connector_type(ms91xx);
	encoder_type = ms91xx_get_encoder_type(ms91xx->port_type);

	ret = drm_encoder_init(&ms91xx->drm, &ms91xx->encoder,
			       &ms91xx_encoder_funcs, encoder_type, NULL);
	if (ret)
		return ret;
	ms91xx->encoder.possible_crtcs = drm_crtc_mask(&ms91xx->crtc);

	drm_connector_helper_add(&ms91xx->connector,
				 &ms91xx_connector_helper_funcs);
	ret = drm_connector_init(&ms91xx->drm, &ms91xx->connector,
				 &ms91xx_connector_funcs, connector_type);
	if (ret)
		return ret;

	ms91xx->connector.polled =
		DRM_CONNECTOR_POLL_CONNECT | DRM_CONNECTOR_POLL_DISCONNECT;
	ms91xx->connector.interlace_allowed = true;

	return drm_connector_attach_encoder(&ms91xx->connector,
					    &ms91xx->encoder);
}
