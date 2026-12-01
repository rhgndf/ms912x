/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2026 Ho Jie Feng <hjf3108@gmail.com>
 * Copyright (C) 2023 MacroSilicon Technology Co., Ltd.
 */

#ifndef MS91XX_H
#define MS91XX_H

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/compiler_attributes.h>
#include <linux/completion.h>
#include <linux/container_of.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/types.h>
#include <linux/usb.h>

#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_encoder.h>
#include <drm/drm_modes.h>
#include <drm/drm_plane.h>
#include <drm/drm_rect.h>

struct drm_format_conv_state;
struct drm_framebuffer;
struct iosys_map;

#define DRIVER_NAME "ms91xx"
#define DRIVER_DESC "MacroSilicon USB to VGA/HDMI"

#define DRIVER_MAJOR 1
#define DRIVER_MINOR 0

#define MS91XX_BULK_OUT_ENDPOINT	4
#define MS91XX_NUM_URBS		8
#define MS91XX_URB_BUF_SIZE	SZ_128K

#define MS91XX_REQ_TYPE_WRITE_6_BYTES	0xa6
#define MS91XX_REQ_TYPE_READ_BYTE	0xb5
#define MS91XX_REQ_TYPE_WRITE_BYTE	0xb6
#define MS91XX_REQ_TYPE_READ_FLASH	0xf5

#define MS91XX_REG_VIDEO_PORT		0x0031
#define MS91XX_REG_DISPLAY_STATUS	0x0032
#define MS91XX_REG_EDID_BASE		0xc000

#define MS91XX_REG_MODE_SEQUENCE_0	0x0030
#define MS91XX_REG_MODE_SEQUENCE_1	0x0033
#define MS91XX_REG_MODE_SEQUENCE_2	0xc620

/* Live timing registers, separate from the custom timing records in flash. */
#define MS912X_REG_TIMING_POLARITY	0xc621
#define MS912X_REG_TIMING_VALUES	0xc622
#define MS912X_REG_TIMING_GENERATOR	0xc636
#define MS912X_REG_OUTPUT_SIZE		0xc464
#define MS913X_REG_TIMING_GENERATOR	0x10c1
#define MS913X_REG_TIMING_POLARITY	0x10d1
#define MS913X_REG_TIMING_VALUES	0x10d2
#define MS913X_REG_OUTPUT_SIZE		0x1319

#define MS91XX_MODE_PROGRAMMABLE	0x00

#define MS91XX_CMD_RESOLUTION		0x01
#define MS91XX_CMD_MODE			0x02
#define MS91XX_CMD_UNKNOWN1		0x03
#define MS91XX_CMD_UNKNOWN2		0x04
#define MS91XX_CMD_OUTPUT_ENABLE	0x05
#define MS91XX_CMD_POWER		0x07

#define MS913X_REG_CHIP_ID			0xff00
#define MS912X_REG_CHIP_ID			0xf000
#define MS913X_CHIP_ID_SIGNATURE_MSB		0x13
#define MS912X_CHIP_ID_SIGNATURE_MSB		0x16
#define MS91XX_CHIP_ID_SIGNATURE_LSB		0x0a
#define MS913X_CUSTOM_TIMING_BASE		0xfc50
#define MS912X_CUSTOM_TIMING_BASE		0x1c00
#define MS91XX_CUSTOM_TIMING_OFFSET		0x10
#define MS91XX_CUSTOM_TIMING_STRIDE		0x20

#define MS91XX_TIMING_PROGRESSIVE		BIT(0)
#define MS91XX_TIMING_POSITIVE_HSYNC		BIT(1)
#define MS91XX_TIMING_POSITIVE_VSYNC		BIT(2)

enum ms91xx_video_port {
	MS91XX_VIDEO_PORT_CVBS = 0,
	MS91XX_VIDEO_PORT_SVIDEO = 1,
	MS91XX_VIDEO_PORT_VGA = 2,
	MS91XX_VIDEO_PORT_YPBPR = 3,
	MS91XX_VIDEO_PORT_CVBS_SVIDEO = 4,
	MS91XX_VIDEO_PORT_HDMI = 5,
	MS91XX_VIDEO_PORT_DIGITAL = 6,
	MS91XX_VIDEO_PORT_UNKNOWN = 0xff,
};

struct ms91xx_transfer {
	struct ms91xx_device *ms91xx;
	struct urb *urb;
	struct completion done;
};

struct ms91xx_mode {
	int width;
	int height;
	int hz;
	int mode;
};

struct ms91xx_custom_mode {
	struct ms91xx_mode mode;
	struct drm_display_mode display_mode;
};

struct ms91xx_chip;

#define MS91XX_PIXFMT_RGB888		0x11
#define MS91XX_PIXFMT_UYVY		0x22
#define MS91XX_BYTE_SELECT_UYVY		0x00

#define MS91XX_MODE(w, h, z, m)                                               \
	{                                                                      \
		.width = w, .height = h, .hz = z, .mode = m                    \
	}

struct ms91xx_device {
	struct drm_device drm;
	struct usb_interface *intf;
	unsigned int bulk_pipe;
	enum ms91xx_video_port port_type;
	const struct ms91xx_chip *chip;
	/* Serializes HID control request/response sequences */
	struct mutex ctrl_lock;

	struct drm_plane plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;

	struct ms91xx_custom_mode custom_modes[2];
	unsigned int num_custom_modes;

	struct drm_rect update_rect;

	unsigned int next_transfer;
	struct ms91xx_transfer transfers[MS91XX_NUM_URBS];
	atomic_t needs_reset;
};

struct ms91xx_request {
	u8 type;
	__be16 addr;
	u8 data[5];
} __packed;

struct ms91xx_write_request {
	u8 type;
	u8 addr;
	u8 data[6];
} __packed;

struct ms91xx_resolution_request {
	__be16 width;
	__be16 height;
	u8 pixel_format;
	u8 byte_select;
} __packed;

struct ms91xx_mode_request {
	u8 mode;
	u8 pixel_format;
	__be16 width;
	__be16 height;
} __packed;

struct ms91xx_frame_update_header {
	__be16 marker;
	u8 position[3]; /* x:y, packed 12-bit big-endian values */
	u8 dimensions[3]; /* width:height, packed 12-bit big-endian values */
} __packed;

struct ms91xx_flash_read_request {
	u8 type;
	u8 addr[3];
	u8 reserved[4];
} __packed;

struct ms91xx_custom_timing_record {
	u8 vic;
	u8 polarity;
	__le16 htotal;
	__le16 vtotal;
	__le16 hactive;
	__le16 vactive;
	__le16 pixclk;
	__le16 vfreq;
	__le16 hoffset;
	__le16 voffset;
	__le16 hsyncwidth;
	__le16 vsyncwidth;
} __packed;

#define MS91XX_MAX_WIDTH 1920
#define MS91XX_MAX_HEIGHT 1200

#define to_ms91xx(x) container_of(x, struct ms91xx_device, drm)

int ms91xx_read_byte(struct ms91xx_device *ms91xx, u16 address);
int ms91xx_detect_chip(struct ms91xx_device *ms91xx);
int ms91xx_read_custom_timing(struct ms91xx_device *ms91xx);
int ms91xx_connector_init(struct ms91xx_device *ms91xx);
enum drm_mode_status
ms91xx_programmable_mode_valid(const struct drm_display_mode *mode);
int ms91xx_set_resolution(struct ms91xx_device *ms91xx,
			  const struct ms91xx_mode *mode,
			  const struct drm_display_mode *timing);

int ms91xx_power_on(struct ms91xx_device *ms91xx);
int ms91xx_power_off(struct ms91xx_device *ms91xx);

int ms91xx_fb_send_rect(struct drm_framebuffer *fb, const struct iosys_map *map,
			struct drm_format_conv_state *fmtcnv_state,
			const struct drm_rect *rect, const struct drm_rect *src);

void ms91xx_stop_io(struct ms91xx_device *ms91xx);
void ms91xx_free_urbs(struct ms91xx_device *ms91xx);
int ms91xx_alloc_urbs(struct ms91xx_device *ms91xx);
#endif
