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
#include <pthread.h>
#include <stdatomic.h>

#define WEBCAM_RETRY_MS 1000

static int webcam_decode_write(bc_webcam *cam, const uint8_t *jpeg, int len);
static void *webcam_worker(void *arg);

/*
 * The V4L2 output device (a v4l2loopback node) is opened and set to packed
 * YUYV at the configured size as soon as the webcam object is created, and the
 * file descriptor stays open for the whole lifetime of the process. While a
 * writer holds the loopback device, its format cannot be changed, so a reader
 * (for example an application that opens the camera before any browser sends
 * frames) cannot lock it to another pixel format such as MJPEG.
 *
 * When the browser camera is off, or a session ends, one black frame is
 * written so the last picture does not stay frozen for readers, but the
 * device is not closed. If the device cannot be opened or locked at startup,
 * bc_webcam_maintain() retries once per second.
 */

struct bc_webcam {
	char device[256];
	int width;
	int height;
	int fd;
	atomic_bool enabled;
	bool warned;
	bool locked;
	int64_t next_retry_ms;
	tjhandle tj;
	uint8_t *rgb;
	int rgb_w;
	int rgb_h;
	uint8_t *yuyv;
	int yuyv_len;
	uint8_t *black;
	pthread_mutex_t mu;
	pthread_mutex_t dev_mu;
	pthread_cond_t cv;
	pthread_t worker;
	bool worker_on;
	bool stop;
	bool black_pending;
	uint8_t *pending;
	int pending_len;
	int pending_cap;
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
	pthread_mutex_init(&cam->mu, NULL);
	pthread_mutex_init(&cam->dev_mu, NULL);
	pthread_cond_init(&cam->cv, NULL);
	}
	cam->locked = false;
}

static void webcam_defer_retry(bc_webcam *cam)
{
	cam->next_retry_ms = bc_now_ms() + WEBCAM_RETRY_MS;
}

static int webcam_write_all(bc_webcam *cam, const uint8_t *buf, int len);

/* Write one black frame (limited-range black: Y=16, U=V=128). */
static void webcam_write_black(bc_webcam *cam)
{
	if (cam->fd < 0 || !cam->locked || !cam->black)
		return;
	(void)webcam_write_all(cam, cam->black, cam->yuyv_len);
}

/*
 * Open the device and lock it to width x height YUYV. Returns 0 when locked.
 * On failure the fd is closed and the next attempt is deferred by 1 s.
 */
static int webcam_lock(bc_webcam *cam)
{
	struct v4l2_format fmt;
	struct v4l2_format cur;

	if (cam->fd >= 0 && cam->locked)
		return 0;
	if (!cam->device[0])
		return -1;
	if (bc_now_ms() < cam->next_retry_ms)
		return -1;
	webcam_close_fd(cam);
	cam->fd = open(cam->device, O_WRONLY);
	if (cam->fd < 0) {
		if (!cam->warned) {
			bc_log_warn("webcam device %s unavailable: %s", cam->device, strerror(errno));
			cam->warned = true;
		}
		webcam_defer_retry(cam);
		return -1;
	}

	memset(&fmt, 0, sizeof fmt);
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	fmt.fmt.pix.width = (unsigned)cam->width;
	fmt.fmt.pix.height = (unsigned)cam->height;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	fmt.fmt.pix.bytesperline = (unsigned)cam->width * 2;
	fmt.fmt.pix.sizeimage = (unsigned)cam->yuyv_len;
	if (ioctl(cam->fd, VIDIOC_S_FMT, &fmt) < 0 ||
	    fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV ||
	    (int)fmt.fmt.pix.width != cam->width ||
	    (int)fmt.fmt.pix.height != cam->height) {
		int s_errno = errno;
		char fcc[5];
		memset(&cur, 0, sizeof cur);
		cur.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		(void)ioctl(cam->fd, VIDIOC_G_FMT, &cur);
		fourcc_str(cur.fmt.pix.pixelformat ? cur.fmt.pix.pixelformat : fmt.fmt.pix.pixelformat, fcc);
		if (!cam->warned) {
			bc_log_warn("webcam %s could not lock %dx%d YUYV (%s); device format %s %ux%u; retrying",
				    cam->device, cam->width, cam->height,
				    strerror(s_errno), fcc, cur.fmt.pix.width, cur.fmt.pix.height);
			cam->warned = true;
		}
		webcam_close_fd(cam);
		webcam_defer_retry(cam);
		return -1;
	}

	cam->locked = true;
	cam->warned = false;
	cam->next_retry_ms = 0;
	bc_log_info("webcam %s locked (%dx%d YUYV)", cam->device, cam->width, cam->height);
	/* Push one frame so the loopback device has a defined picture and format. */
	webcam_write_black(cam);
	return cam->locked ? 0 : -1;
}


static void *webcam_worker(void *arg)
{
	bc_webcam *cam = arg;

	pthread_mutex_lock(&cam->mu);
	while (!cam->stop) {
		uint8_t *jpeg = NULL;
		int len = 0;
		bool black = false;

		while (!cam->stop && !cam->pending && !cam->black_pending)
			pthread_cond_wait(&cam->cv, &cam->mu);
		if (cam->stop)
			break;
		if (cam->black_pending) {
			cam->black_pending = false;
			black = true;
		} else {
			jpeg = cam->pending;
			len = cam->pending_len;
			cam->pending = NULL;
			cam->pending_len = 0;
			cam->pending_cap = 0;
		}
		if (black) {
			pthread_mutex_unlock(&cam->mu);
			pthread_mutex_lock(&cam->dev_mu);
			if (cam->locked)
				webcam_write_black(cam);
			pthread_mutex_unlock(&cam->dev_mu);
			pthread_mutex_lock(&cam->mu);
			continue;
		}
		/* Decode outside nothing shared with the socket thread except the
		 * device fd, which is only written by this worker, maintain, and disable.
		 * Drop the queue lock while decoding so MIC0 is not blocked behind it,
		 * then take it again for the device write. */
		pthread_mutex_unlock(&cam->mu);
		if (jpeg)
			(void)webcam_decode_write(cam, jpeg, len);
		free(jpeg);
		pthread_mutex_lock(&cam->mu);
	}
	pthread_mutex_unlock(&cam->mu);
	return NULL;
}

bc_webcam *bc_webcam_create(const bc_config *cfg)
{
	bc_webcam *cam = calloc(1, sizeof *cam);
	int i;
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
	cam->black = malloc((size_t)cam->yuyv_len);
	cam->tj = tjInitDecompress();
	if (!cam->yuyv || !cam->black || !cam->tj) {
		bc_webcam_destroy(cam);
		return NULL;
	}
	for (i = 0; i < cam->yuyv_len; i += 2)
		cam->black[i] = 0x10;
	for (i = 1; i < cam->yuyv_len; i += 2)
		cam->black[i] = 0x80;
	if (pthread_create(&cam->worker, NULL, webcam_worker, cam) != 0) {
		bc_log_error("webcam worker thread failed");
		bc_webcam_destroy(cam);
		return NULL;
	}
	cam->worker_on = true;
	if (cam->device[0]) {
		bc_log_info("webcam device configured: %s (%dx%d YUYV, locked at startup)",
			    cam->device, cam->width, cam->height);
		/* Lock immediately so no reader can pick another format first. */
		pthread_mutex_lock(&cam->dev_mu);
		(void)webcam_lock(cam);
		pthread_mutex_unlock(&cam->dev_mu);
	}
	return cam;
}

void bc_webcam_maintain(bc_webcam *cam)
{
	if (!cam || !cam->device[0])
		return;
	pthread_mutex_lock(&cam->dev_mu);
	if (cam->fd < 0 || !cam->locked)
		(void)webcam_lock(cam);
	pthread_mutex_unlock(&cam->dev_mu);
}

void bc_webcam_close(bc_webcam *cam)
{
	if (!cam)
		return;
	pthread_mutex_lock(&cam->mu);
	atomic_store(&cam->enabled, false);
	free(cam->pending);
	cam->pending = NULL;
	cam->pending_len = 0;
	cam->pending_cap = 0;
	/* Keep the fd open so the YUYV lock survives; worker clears the picture. */
	cam->black_pending = true;
	pthread_cond_signal(&cam->cv);
	pthread_mutex_unlock(&cam->mu);
}

void bc_webcam_destroy(bc_webcam *cam)
{
	if (!cam)
		return;
	if (cam->worker_on) {
		pthread_mutex_lock(&cam->mu);
		cam->stop = true;
		atomic_store(&cam->enabled, false);
		pthread_cond_signal(&cam->cv);
		pthread_mutex_unlock(&cam->mu);
		pthread_join(cam->worker, NULL);
		cam->worker_on = false;
	}
	atomic_store(&cam->enabled, false);
	free(cam->pending);
	cam->pending = NULL;
	webcam_close_fd(cam);
	pthread_cond_destroy(&cam->cv);
	pthread_mutex_destroy(&cam->mu);
	pthread_mutex_destroy(&cam->dev_mu);
	if (cam->tj)
		tjDestroy(cam->tj);
	free(cam->rgb);
	free(cam->yuyv);
	free(cam->black);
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
	pthread_mutex_lock(&cam->mu);
	atomic_store(&cam->enabled, true);
	cam->black_pending = false;
	pthread_mutex_unlock(&cam->mu);
	pthread_mutex_lock(&cam->dev_mu);
	if (cam->fd < 0 || !cam->locked) {
		cam->warned = false;
		cam->next_retry_ms = 0;
		(void)webcam_lock(cam);
	}
	pthread_mutex_unlock(&cam->dev_mu);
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

static int webcam_decode_write(bc_webcam *cam, const uint8_t *jpeg, int len)
{
	int w = 0, h = 0, subsamp = 0, cs = 0;
	int rc;
	if (!cam || !jpeg || len < 4)
		return -1;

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
	pthread_mutex_lock(&cam->dev_mu);
	if (!atomic_load(&cam->enabled)) {
		pthread_mutex_unlock(&cam->dev_mu);
		return 0;
	}
	if ((cam->fd < 0 || !cam->locked) && webcam_lock(cam) < 0) {
		pthread_mutex_unlock(&cam->dev_mu);
		return -1;
	}
	rc = webcam_write_all(cam, cam->yuyv, cam->yuyv_len);
	pthread_mutex_unlock(&cam->dev_mu);
	return rc;
}

int bc_webcam_push_jpeg(bc_webcam *cam, const uint8_t *jpeg, int len)
{
	uint8_t *copy;
	if (!cam || !jpeg || len < 4)
		return -1;
	copy = malloc((size_t)len);
	if (!copy)
		return -1;
	memcpy(copy, jpeg, (size_t)len);
	pthread_mutex_lock(&cam->mu);
	if (!atomic_load(&cam->enabled) || cam->stop) {
		pthread_mutex_unlock(&cam->mu);
		free(copy);
		return -1;
	}
	free(cam->pending);
	cam->pending = copy;
	cam->pending_len = len;
	cam->pending_cap = len;
	pthread_cond_signal(&cam->cv);
	pthread_mutex_unlock(&cam->mu);
	return 0;
}
