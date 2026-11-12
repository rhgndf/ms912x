// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2026 Ho Jie Feng <hjf3108@gmail.com>
 */

#include <asm/byteorder.h>
#include <linux/align.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/dma-direction.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/iosys-map.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/usb.h>

#include <drm/drm_drv.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_rect.h>

#include "ms91xx.h"

#define MS91XX_BULK_TIMEOUT_MS	5000

static void ms91xx_reset(struct ms91xx_device *ms91xx, int error)
{
	if (atomic_xchg(&ms91xx->needs_reset, 1))
		return;

	drm_err(&ms91xx->drm, "USB transfer failed: %d, resetting adapter\n",
		error);
	usb_queue_reset_device(ms91xx->intf);
}

static void ms91xx_urb_complete(struct urb *urb)
{
	struct ms91xx_transfer *transfer = urb->context;

	switch (urb->status) {
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
		break;
	case 0:
		if (urb->actual_length == urb->transfer_buffer_length)
			break;
		fallthrough;
	default:
		ms91xx_reset(transfer->ms91xx, urb->status ?: -EIO);
		break;
	}

	complete(&transfer->done);
}

static struct ms91xx_transfer *
ms91xx_get_next_urb(struct ms91xx_device *ms91xx)
{
	struct ms91xx_transfer *transfer =
		&ms91xx->transfers[ms91xx->next_transfer];

	if (atomic_read(&ms91xx->needs_reset))
		return ERR_PTR(-EIO);

	if (!wait_for_completion_timeout(&transfer->done,
					 msecs_to_jiffies(MS91XX_BULK_TIMEOUT_MS))) {
		ms91xx_reset(ms91xx, -ETIMEDOUT);
		return ERR_PTR(-ETIMEDOUT);
	}

	if (atomic_read(&ms91xx->needs_reset)) {
		complete(&transfer->done);
		return ERR_PTR(-EIO);
	}

	ms91xx->next_transfer =
		(ms91xx->next_transfer + 1) % MS91XX_NUM_URBS;

	return transfer;
}

static int ms91xx_submit_urb(struct ms91xx_transfer *transfer, size_t len)
{
	int ret;

	transfer->urb->transfer_buffer_length = len;
	ret = usb_submit_urb(transfer->urb, GFP_KERNEL);
	if (ret) {
		ms91xx_reset(transfer->ms91xx, ret);
		complete(&transfer->done);
	}

	return ret;
}

void ms91xx_stop_io(struct ms91xx_device *ms91xx)
{
	unsigned int i;

	for (i = 0; i < MS91XX_NUM_URBS; i++)
		usb_kill_urb(ms91xx->transfers[i].urb);
}

void ms91xx_free_urbs(struct ms91xx_device *ms91xx)
{
	unsigned int i;

	for (i = 0; i < MS91XX_NUM_URBS; i++) {
		usb_kill_urb(ms91xx->transfers[i].urb);
		usb_free_urb(ms91xx->transfers[i].urb);
		ms91xx->transfers[i].urb = NULL;
	}
}

int ms91xx_alloc_urbs(struct ms91xx_device *ms91xx)
{
	struct usb_device *udev = interface_to_usbdev(ms91xx->intf);
	struct ms91xx_transfer *transfer;
	struct urb *urb;
	void *buf;
	unsigned int i;

	ms91xx->next_transfer = 0;
	atomic_set(&ms91xx->needs_reset, 0);

	for (i = 0; i < MS91XX_NUM_URBS; i++) {
		transfer = &ms91xx->transfers[i];
		transfer->ms91xx = ms91xx;
		init_completion(&transfer->done);
		complete(&transfer->done);

		urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!urb)
			goto err_free_urbs;
		transfer->urb = urb;

		buf = kmalloc(MS91XX_URB_BUF_SIZE, GFP_KERNEL);
		if (!buf)
			goto err_free_urbs;

		usb_fill_bulk_urb(urb, udev, ms91xx->bulk_pipe, buf,
				  MS91XX_URB_BUF_SIZE, ms91xx_urb_complete,
				  transfer);
		urb->transfer_flags |= URB_FREE_BUFFER;
	}

	return 0;

err_free_urbs:
	ms91xx_free_urbs(ms91xx);
	return -ENOMEM;
}

static inline unsigned int ms91xx_rgb_to_y(unsigned int r, unsigned int g,
					   unsigned int b)
{
	const unsigned int luma = (16 << 16) + 16763 * r + 32904 * g + 6391 * b;

	return luma >> 16;
}

static inline unsigned int ms91xx_rgb_to_u(unsigned int r, unsigned int g,
					   unsigned int b)
{
	const unsigned int u = (128 << 16) - 9676 * r - 18996 * g + 28672 * b;

	return u >> 16;
}

static inline unsigned int ms91xx_rgb_to_v(unsigned int r, unsigned int g,
					   unsigned int b)
{
	const unsigned int v = (128 << 16) + 28672 * r - 24009 * g - 4663 * b;

	return v >> 16;
}

static void ms91xx_xrgb_to_yuv422_line(u8 *transfer_buffer,
				       const struct iosys_map *xrgb_buffer,
				       size_t offset, size_t width,
				       __le32 *temp_buffer)
{
	unsigned int i, dst_offset = 0;
	unsigned int pixel1, pixel2;
	unsigned int r1, g1, b1, r2, g2, b2;
	unsigned int v, y1, u, y2;

	iosys_map_memcpy_from(temp_buffer, xrgb_buffer, offset, width * 4);
	for (i = 0; i < width; i += 2) {
		pixel1 = le32_to_cpup(&temp_buffer[i]);
		pixel2 = le32_to_cpup(&temp_buffer[i + 1]);

		r1 = (pixel1 >> 16) & 0xff;
		g1 = (pixel1 >> 8) & 0xff;
		b1 = pixel1 & 0xff;
		r2 = (pixel2 >> 16) & 0xff;
		g2 = (pixel2 >> 8) & 0xff;
		b2 = pixel2 & 0xff;

		y1 = ms91xx_rgb_to_y(r1, g1, b1);
		y2 = ms91xx_rgb_to_y(r2, g2, b2);

		v = (ms91xx_rgb_to_v(r1, g1, b1) +
		     ms91xx_rgb_to_v(r2, g2, b2)) /
		    2;
		u = (ms91xx_rgb_to_u(r1, g1, b1) +
		     ms91xx_rgb_to_u(r2, g2, b2)) /
		    2;

		transfer_buffer[dst_offset++] = u;
		transfer_buffer[dst_offset++] = y1;
		transfer_buffer[dst_offset++] = v;
		transfer_buffer[dst_offset++] = y2;
	}
}

static const u8 ms91xx_end_of_buffer[] = { 0xff, 0xc0, 0x00, 0x00,
				    0x00, 0x00, 0x00, 0x00 };

int ms91xx_fb_send_rect(struct drm_framebuffer *fb, const struct iosys_map *map,
			struct drm_format_conv_state *fmtcnv_state,
			struct drm_rect *rect)
{
	struct ms91xx_device *ms91xx = to_ms91xx(fb->dev);
	struct ms91xx_frame_update_header *header;
	struct ms91xx_transfer *transfer;
	struct iosys_map fb_map;
	__le32 *temp_buffer;
	size_t len, trailer_len;
	u32 position, dimensions;
	int idx, ret, x, y, width;

	/* UYVY stores pixels in pairs. Expand damage to a complete pair. */
	x = rect->x1;
	width = ALIGN(min_t(int, rect->x2, fb->width) - x, 2);
	if (x + width > fb->width)
		width -= 2;
	rect->x2 = x + width;
	rect->y2 = min_t(unsigned int, rect->y2, fb->height);
	if (!drm_rect_visible(rect))
		return 0;

	if (!drm_dev_enter(&ms91xx->drm, &idx))
		return -ENODEV;

	temp_buffer = drm_format_conv_state_reserve(fmtcnv_state,
						    width * sizeof(*temp_buffer),
						    GFP_KERNEL);
	if (!temp_buffer) {
		ret = -ENOMEM;
		goto dev_exit;
	}

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		goto dev_exit;

	transfer = ms91xx_get_next_urb(ms91xx);
	if (IS_ERR(transfer)) {
		ret = PTR_ERR(transfer);
		goto end_cpu_access;
	}

	/* One rectangle remains one update, even when it spans several URBs. */
	header = transfer->urb->transfer_buffer;
	header->marker = cpu_to_be16(0xff00);
	position = ((rect->x1 & 0xfff) << 12) | (rect->y1 & 0xfff);
	dimensions = ((width & 0xfff) << 12) |
		     (drm_rect_height(rect) & 0xfff);
	put_unaligned_be24(position, header->position);
	put_unaligned_be24(dimensions, header->dimensions);
	len = sizeof(*header);

	fb_map = IOSYS_MAP_INIT_OFFSET(map, rect->y1 * fb->pitches[0]);
	for (y = rect->y1; y < rect->y2; y++) {
		for (x = rect->x1; x < rect->x2;) {
			unsigned int pixels =
				min_t(unsigned int, rect->x2 - x,
				      (MS91XX_URB_BUF_SIZE - len) / 2);

			ms91xx_xrgb_to_yuv422_line(
				transfer->urb->transfer_buffer + len,
				&fb_map, x * 4, pixels, temp_buffer);
			len += pixels * 2;
			x += pixels;
			if (len < MS91XX_URB_BUF_SIZE)
				continue;

			ret = ms91xx_submit_urb(transfer, len);
			if (ret)
				goto end_cpu_access;
			transfer = ms91xx_get_next_urb(ms91xx);
			if (IS_ERR(transfer)) {
				ret = PTR_ERR(transfer);
				goto end_cpu_access;
			}
			len = 0;
		}
		iosys_map_incr(&fb_map, fb->pitches[0]);
	}

	trailer_len = min_t(size_t, sizeof(ms91xx_end_of_buffer),
			    MS91XX_URB_BUF_SIZE - len);
	memcpy(transfer->urb->transfer_buffer + len, ms91xx_end_of_buffer,
	       trailer_len);
	ret = ms91xx_submit_urb(transfer, len + trailer_len);
	if (ret || trailer_len == sizeof(ms91xx_end_of_buffer))
		goto end_cpu_access;

	transfer = ms91xx_get_next_urb(ms91xx);
	if (IS_ERR(transfer)) {
		ret = PTR_ERR(transfer);
		goto end_cpu_access;
	}
	memcpy(transfer->urb->transfer_buffer,
	       ms91xx_end_of_buffer + trailer_len,
	       sizeof(ms91xx_end_of_buffer) - trailer_len);
	ret = ms91xx_submit_urb(transfer,
				sizeof(ms91xx_end_of_buffer) - trailer_len);

end_cpu_access:
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
dev_exit:
	drm_dev_exit(idx);
	return ret;
}
