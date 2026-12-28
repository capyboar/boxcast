#include "webcam.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <turbojpeg.h>
#include <unistd.h>

#define WEBCAM_RETRY_MS 1000

enum webcam_fmt {
	WEBCAM_FMT_NONE = 0,
	WEBCAM_FMT_YUYV,
	WEBCAM_FMT_MJPEG,
};

struct bc_webcam {
	char device[256];
	int width;
	int height;
	int fd;
	bool enabled;
	bool warned;
	enum webcam_fmt mode;
	int out_w;
	int out_h;
	int64_t next_retry_ms;
	tjhandle tj;
	uint8_t *rgb;
	int rgb_w;
	int rgb_h;
	uint8_t *yuyv;
	int yuyv_len;
};

static int clamp8(int v)
{
	if (v < 0)
		return 0;
	if (v > 255)
		return 255;
	return v;
}

static void rgb_to_yuyv(const uint8_t *rgb, int src_w, int src_h, uint8_t *dst,
			int dst_w, int dst_h)
{
	int y;
	for (y = 0; y < dst_h; y++) {
		int sy = src_h == dst_h ? y : (y * src_h) / dst_h;
		const uint8_t *row = rgb + (size_t)sy * (size_t)src_w * 3;
		uint8_t *out = dst + (size_t)y * (size_t)dst_w * 2;
		int x;
		for (x = 0; x < dst_w; x += 2) {
			int sx0 = src_w == dst_w ? x : (x * src_w) / dst_w;
			int sx1 = src_w == dst_w ? x + 1 : ((x + 1) * src_w) / dst_w;
			const uint8_t *p0 = row + sx0 * 3;
			const uint8_t *p1 = row + sx1 * 3;
			int r0 = p0[0], g0 = p0[1], b0 = p0[2];
			int r1 = p1[0], g1 = p1[1], b1 = p1[2];
			int y0 = clamp8((77 * r0 + 150 * g0 + 29 * b0) >> 8);
			int y1 = clamp8((77 * r1 + 150 * g1 + 29 * b1) >> 8);
			int u = clamp8(((-43 * r0 - 85 * g0 + 128 * b0) >> 8) + 128);
			int v = clamp8(((128 * r0 - 107 * g0 - 21 * b0) >> 8) + 128);
			out[0] = (uint8_t)y0;
			out[1] = (uint8_t)u;
			out[2] = (uint8_t)y1;
			out[3] = (uint8_t)v;
			out += 4;
		}
	}
}

static void fourcc_str(uint32_t f, char out[5])
{
	int i;
	for (i = 0; i < 4; i++) {
		unsigned char c = (unsigned char)((f >> (8 * i)) & 0xff);
		out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
	}
	out[4] = '\0';
}

static void webcam_close_fd(bc_webcam *cam)
{
	if (cam->fd >= 0) {
		close(cam->fd);
		cam->fd = -1;
	}
	cam->mode = WEBCAM_FMT_NONE;
}

static void webcam_defer_retry(bc_webcam *cam)
{
	cam->next_retry_ms = bc_now_ms() + WEBCAM_RETRY_MS;
}

/* Try VIDIOC_S_FMT for pixfmt at w x h. Returns 0 on ioctl success. */
static int webcam_set_fmt(bc_webcam *cam, uint32_t pixfmt, int w, int h,
			  struct v4l2_format *fmt)
{
	memset(fmt, 0, sizeof *fmt);
	fmt->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	fmt->fmt.pix.width = (unsigned)w;
	fmt->fmt.pix.height = (unsigned)h;
	fmt->fmt.pix.pixelformat = pixfmt;
	fmt->fmt.pix.field = V4L2_FIELD_NONE;
	if (pixfmt == V4L2_PIX_FMT_YUYV) {
		fmt->fmt.pix.bytesperline = (unsigned)w * 2;
		fmt->fmt.pix.sizeimage = (unsigned)w * (unsigned)h * 2;
	} else {
		fmt->fmt.pix.sizeimage = (unsigned)w * (unsigned)h * 2;
	}
	return ioctl(cam->fd, VIDIOC_S_FMT, fmt);
}

static int webcam_open(bc_webcam *cam)
{
	struct v4l2_format fmt;
	struct v4l2_format cur;
	int yuyv_errno = 0;
	int mjpg_errno = 0;
	uint32_t got = 0;
	char fcc[5];

	if (cam->fd >= 0)
		return 0;
	if (!cam->device[0])
		return -1;
	if (bc_now_ms() < cam->next_retry_ms)
		return -1;
	cam->fd = open(cam->device, O_WRONLY);
	if (cam->fd < 0) {
		if (!cam->warned) {
			bc_log_warn("webcam device %s unavailable: %s", cam->device, strerror(errno));
			cam->warned = true;
		}
		webcam_defer_retry(cam);
		return -1;
	}

	/* Prefer packed YUYV at the configured size. */
	if (webcam_set_fmt(cam, V4L2_PIX_FMT_YUYV, cam->width, cam->height, &fmt) < 0) {
		yuyv_errno = errno;
	} else if (fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV &&
		   (int)fmt.fmt.pix.width == cam->width &&
		   (int)fmt.fmt.pix.height == cam->height) {
		cam->mode = WEBCAM_FMT_YUYV;
		cam->out_w = cam->width;
		cam->out_h = cam->height;
		cam->next_retry_ms = 0;
		bc_log_info("webcam %s opened (%dx%d YUYV)", cam->device, cam->width, cam->height);
		return 0;
	} else {
		got = fmt.fmt.pix.pixelformat;
	}

	/*
	 * Another client (for example a reader that opened the loopback device
	 * first) may have locked the format to MJPEG. The incoming frames are
	 * already JPEG, so write them through unchanged.
	 */
	if (webcam_set_fmt(cam, V4L2_PIX_FMT_MJPEG, cam->width, cam->height, &fmt) == 0 &&
	    fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_MJPEG) {
		cam->mode = WEBCAM_FMT_MJPEG;
		cam->out_w = (int)fmt.fmt.pix.width;
		cam->out_h = (int)fmt.fmt.pix.height;
		cam->next_retry_ms = 0;
		bc_log_info("webcam %s opened (%dx%d MJPG passthrough)", cam->device,
			    cam->out_w, cam->out_h);
		return 0;
	}
	mjpg_errno = errno;
	if (fmt.fmt.pix.pixelformat)
		got = fmt.fmt.pix.pixelformat;

	/* The device may be locked to other dimensions: adopt the locked size. */
	memset(&cur, 0, sizeof cur);
	cur.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (ioctl(cam->fd, VIDIOC_G_FMT, &cur) == 0 && cur.fmt.pix.width && cur.fmt.pix.height &&
	    ((int)cur.fmt.pix.width != cam->width || (int)cur.fmt.pix.height != cam->height)) {
		if (webcam_set_fmt(cam, V4L2_PIX_FMT_MJPEG, (int)cur.fmt.pix.width,
				   (int)cur.fmt.pix.height, &fmt) == 0 &&
		    fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_MJPEG) {
			cam->mode = WEBCAM_FMT_MJPEG;
			cam->out_w = (int)fmt.fmt.pix.width;
			cam->out_h = (int)fmt.fmt.pix.height;
			cam->next_retry_ms = 0;
			bc_log_info("webcam %s opened (%dx%d MJPG passthrough)", cam->device,
				    cam->out_w, cam->out_h);
			return 0;
		}
		mjpg_errno = errno;
		if (fmt.fmt.pix.pixelformat)
			got = fmt.fmt.pix.pixelformat;
	} else if (cur.fmt.pix.pixelformat) {
		got = cur.fmt.pix.pixelformat;
	}

	fourcc_str(got, fcc);
	bc_log_warn("webcam %s rejected %dx%d YUYV (%s) and MJPG (%s); device format %s %ux%u",
		    cam->device, cam->width, cam->height,
		    yuyv_errno ? strerror(yuyv_errno) : "format mismatch",
		    mjpg_errno ? strerror(mjpg_errno) : "format mismatch",
		    fcc, cur.fmt.pix.width, cur.fmt.pix.height);
	webcam_close_fd(cam);
	webcam_defer_retry(cam);
	return -1;
}

bc_webcam *bc_webcam_create(const bc_config *cfg)
{
	bc_webcam *cam = calloc(1, sizeof *cam);
	if (!cam)
		return NULL;
	cam->fd = -1;
	cam->width = cfg->webcam_width > 0 ? cfg->webcam_width : 1280;
	cam->height = cfg->webcam_height > 0 ? cfg->webcam_height : 720;
	if (cam->width & 1)
		cam->width--;
	if (cam->width < 2)
		cam->width = 2;
	if (cam->height < 2)
		cam->height = 2;
	snprintf(cam->device, sizeof cam->device, "%s", cfg->webcam_device);
	cam->yuyv_len = cam->width * cam->height * 2;
	cam->yuyv = malloc((size_t)cam->yuyv_len);
	cam->tj = tjInitDecompress();
	if (!cam->yuyv || !cam->tj) {
		bc_webcam_destroy(cam);
		return NULL;
	}
	if (cam->device[0])
		bc_log_info("webcam device configured: %s (%dx%d, on demand)",
			    cam->device, cam->width, cam->height);
	return cam;
}

void bc_webcam_close(bc_webcam *cam)
{
	if (!cam)
		return;
	cam->enabled = false;
	webcam_close_fd(cam);
}

void bc_webcam_destroy(bc_webcam *cam)
{
	if (!cam)
		return;
	bc_webcam_close(cam);
	if (cam->tj)
		tjDestroy(cam->tj);
	free(cam->rgb);
	free(cam->yuyv);
	free(cam);
}

void bc_webcam_set_enabled(bc_webcam *cam, bool on)
{
	if (!cam)
		return;
	if (!on) {
		bc_webcam_close(cam);
		return;
	}
	if (!cam->device[0])
		return;
	cam->enabled = true;
	cam->warned = false;
	cam->next_retry_ms = 0;
	/* Failure is not fatal: frames keep retrying (with backoff) in push. */
	(void)webcam_open(cam);
}

static int webcam_write_all(bc_webcam *cam, const uint8_t *buf, int len)
{
	int off = 0;
	while (off < len) {
		ssize_t n = write(cam->fd, buf + off, (size_t)(len - off));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return -1;
			bc_log_warn("webcam write failed: %s", strerror(errno));
			webcam_close_fd(cam);
			webcam_defer_retry(cam);
			return -1;
		}
		if (n == 0) {
			bc_log_warn("webcam write returned 0");
			webcam_close_fd(cam);
			webcam_defer_retry(cam);
			return -1;
		}
		off += (int)n;
	}
	return 0;
}

int bc_webcam_push_jpeg(bc_webcam *cam, const uint8_t *jpeg, int len)
{
	int w = 0, h = 0, subsamp = 0, cs = 0;
	if (!cam || !cam->enabled || !jpeg || len < 4)
		return -1;
	if (cam->fd < 0 && webcam_open(cam) < 0)
		return -1;

	if (cam->mode == WEBCAM_FMT_MJPEG) {
		if (len <= 2 || jpeg[0] != 0xff || jpeg[1] != 0xd8)
			return -1;
		return webcam_write_all(cam, jpeg, len);
	}

	if (tjDecompressHeader3(cam->tj, jpeg, (unsigned long)len, &w, &h, &subsamp, &cs) < 0) {
		bc_log_warn("webcam JPEG header failed: %s", tjGetErrorStr());
		return -1;
	}
	if (w < 2 || h < 2 || w > 4096 || h > 4096)
		return -1;
	if (w != cam->rgb_w || h != cam->rgb_h) {
		uint8_t *rgb = realloc(cam->rgb, (size_t)w * (size_t)h * 3);
		if (!rgb)
			return -1;
		cam->rgb = rgb;
		cam->rgb_w = w;
		cam->rgb_h = h;
	}
	if (tjDecompress2(cam->tj, jpeg, (unsigned long)len, cam->rgb, w, 0, h,
			  TJPF_RGB, TJFLAG_FASTDCT) < 0) {
		bc_log_warn("webcam JPEG decode failed: %s", tjGetErrorStr());
		return -1;
	}
	rgb_to_yuyv(cam->rgb, w, h, cam->yuyv, cam->width, cam->height);
	return webcam_write_all(cam, cam->yuyv, cam->yuyv_len);
}
