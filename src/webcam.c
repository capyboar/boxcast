#include "webcam.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <turbojpeg.h>
#include <unistd.h>

struct bc_webcam {
	char device[256];
	int width;
	int height;
	int fd;
	bool enabled;
	bool warned;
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

static void webcam_close_fd(bc_webcam *cam)
{
	if (cam->fd >= 0) {
		close(cam->fd);
		cam->fd = -1;
	}
}

static int webcam_open(bc_webcam *cam)
{
	struct v4l2_format fmt;
	if (cam->fd >= 0)
		return 0;
	if (!cam->device[0])
		return -1;
	cam->fd = open(cam->device, O_WRONLY);
	if (cam->fd < 0) {
		if (!cam->warned) {
			bc_log_warn("webcam device %s unavailable: %s", cam->device, strerror(errno));
			cam->warned = true;
		}
		return -1;
	}
	memset(&fmt, 0, sizeof fmt);
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	fmt.fmt.pix.width = (unsigned)cam->width;
	fmt.fmt.pix.height = (unsigned)cam->height;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	fmt.fmt.pix.bytesperline = (unsigned)cam->width * 2;
	fmt.fmt.pix.sizeimage = (unsigned)cam->width * (unsigned)cam->height * 2;
	if (ioctl(cam->fd, VIDIOC_S_FMT, &fmt) < 0) {
		bc_log_warn("webcam VIDIOC_S_FMT failed on %s: %s", cam->device, strerror(errno));
		webcam_close_fd(cam);
		return -1;
	}
	if (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV ||
	    (int)fmt.fmt.pix.width != cam->width ||
	    (int)fmt.fmt.pix.height != cam->height) {
		bc_log_warn("webcam %s rejected %dx%d YUYV", cam->device, cam->width, cam->height);
		webcam_close_fd(cam);
		return -1;
	}
	bc_log_info("webcam output %s %dx%d YUYV", cam->device, cam->width, cam->height);
	return 0;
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
	if (webcam_open(cam) < 0)
		cam->enabled = false;
}

int bc_webcam_push_jpeg(bc_webcam *cam, const uint8_t *jpeg, int len)
{
	int w = 0, h = 0, subsamp = 0, cs = 0;
	int off = 0;
	if (!cam || !cam->enabled || !jpeg || len < 4)
		return -1;
	if (cam->fd < 0 && webcam_open(cam) < 0) {
		cam->enabled = false;
		return -1;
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
	while (off < cam->yuyv_len) {
		ssize_t n = write(cam->fd, cam->yuyv + off, (size_t)(cam->yuyv_len - off));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			bc_log_warn("webcam write failed: %s", strerror(errno));
			bc_webcam_close(cam);
			return -1;
		}
		if (n == 0)
			break;
		off += (int)n;
	}
	return off == cam->yuyv_len ? 0 : -1;
}
