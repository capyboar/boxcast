#include "media.h"
#include "jpeg_encoder.h"
#include "log.h"
#include "util.h"
#include "x11_capture.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>

static int pend_push(bc_media *m, uint8_t *frame, int len);

#define BC_TILE 256
#define BC_TILE_HDR 10
#define BC_MOTION_QUALITY 60
#define BC_SHARPEN_MS 200
#define BC_MOTION_AREA_PCT 15

struct bc_media {
	bc_config cfg;
	bc_capture *cap;
	bc_jpeg *jpeg;
	bc_audio *audio;
	bc_tile_fn tile_cb;
	bc_pcm_fn pcm_cb;
	void *tile_user;
	pthread_t vthread;
	volatile int running;
	volatile int force_full;
	uint32_t audio_ts;
	uint8_t *tile;
	uint8_t *prev;
	uint8_t *needs_sharpen;
	int64_t *tile_motion_ms;
	int tiles_x;
	int tiles_y;
	int tile_count;
	int motion_frames;
	int64_t last_large_ms;
	int width;
	int height;
	/* Tiles of the frame being built; held back so the last one can carry FRAME_END. */
	uint8_t **pend;
	int *pend_len;
	int pend_n;
	int pend_cap;
	bool pend_oom;
};

static void on_pcm(const uint8_t *data, int len, void *user)
{
	bc_media *m = user;
	if (!m->running || !m->pcm_cb)
		return;
	m->pcm_cb(data, len, m->tile_user);
}

static void put_u16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
}

static bool tile_unchanged(bc_media *m, const bc_rect *r, const uint8_t *bgra)
{
	int y;
	if (!m->prev)
		return false;
	for (y = 0; y < r->h; y++) {
		const uint8_t *a = bgra + (size_t)y * (size_t)r->w * 4;
		const uint8_t *b = m->prev + ((size_t)(r->y + y) * (size_t)m->width + (size_t)r->x) * 4;
		if (memcmp(a, b, (size_t)r->w * 4) != 0)
			return false;
	}
	return true;
}

static void tile_store(bc_media *m, const bc_rect *r, const uint8_t *bgra)
{
	int y;
	if (!m->prev)
		return;
	for (y = 0; y < r->h; y++) {
		uint8_t *b = m->prev + ((size_t)(r->y + y) * (size_t)m->width + (size_t)r->x) * 4;
		memcpy(b, bgra + (size_t)y * (size_t)r->w * 4, (size_t)r->w * 4);
	}
}

static int tile_index(const bc_media *m, const bc_rect *r)
{
	int tx = r->x / BC_TILE;
	int ty = r->y / BC_TILE;
	if (tx < 0 || ty < 0 || tx >= m->tiles_x || ty >= m->tiles_y)
		return -1;
	return ty * m->tiles_x + tx;
}

static int emit_tile(bc_media *m, const bc_rect *r, bool force, int samp, int quality, bool mark_sharpen)
{
	uint8_t *jpeg = NULL;
	int jlen = 0;
	uint8_t *frame;
	int flen;
	int idx;
	if (bc_capture_snapshot_rect(m->cap, r, m->tile) < 0)
		return -1;
	if (!force && tile_unchanged(m, r, m->tile))
		return 0;
	if (bc_jpeg_encode_bgra_ex(m->jpeg, m->tile, r->w, r->h, samp, quality, &jpeg, &jlen) < 0 || jlen <= 0)
		return -1;
	flen = BC_TILE_HDR + jlen;
	frame = malloc((size_t)flen);
	if (!frame)
		return -1;
	frame[0] = 1;
	frame[1] = 0;
	put_u16(frame + 2, (unsigned)r->x);
	put_u16(frame + 4, (unsigned)r->y);
	put_u16(frame + 6, (unsigned)r->w);
	put_u16(frame + 8, (unsigned)r->h);
	memcpy(frame + BC_TILE_HDR, jpeg, (size_t)jlen);
	if (pend_push(m, frame, flen) < 0)
		free(frame);
	tile_store(m, r, m->tile);
	idx = tile_index(m, r);
	if (idx >= 0 && m->needs_sharpen) {
		if (mark_sharpen) {
			m->needs_sharpen[idx] = 1;
			m->tile_motion_ms[idx] = bc_now_ms();
		} else {
			m->needs_sharpen[idx] = 0;
			m->tile_motion_ms[idx] = 0;
		}
	}
	return 1;
}


#define BC_FRAME_END 1

static int pend_push(bc_media *m, uint8_t *frame, int len)
{
	if (m->pend_n == m->pend_cap) {
		int nc = m->pend_cap ? m->pend_cap * 2 : 64;
		uint8_t **np = realloc(m->pend, (size_t)nc * sizeof *np);
		int *nl;
		if (!np) {
			m->pend_oom = true;
			return -1;
		}
		m->pend = np;
		nl = realloc(m->pend_len, (size_t)nc * sizeof *nl);
		if (!nl) {
			m->pend_oom = true;
			return -1;
		}
		m->pend_len = nl;
		m->pend_cap = nc;
	}
	m->pend[m->pend_n] = frame;
	m->pend_len[m->pend_n] = len;
	m->pend_n++;
	return 0;
}

/* Start a logical frame: one coherent snapshot for every tile emitted until frame_end. */
static void frame_begin(bc_media *m)
{
	if (bc_capture_snapshot(m->cap) < 0)
		bc_log_warn("screen snapshot failed");
}

/* Send the held tiles of this frame; the last one carries FRAME_END in byte 1. */
static void frame_end(bc_media *m)
{
	int i;
	if (m->pend_n > 0) {
		m->pend[m->pend_n - 1][1] |= BC_FRAME_END;
		for (i = 0; i < m->pend_n; i++) {
			if (m->tile_cb)
				m->tile_cb(m->pend[i], m->pend_len[i], m->tile_user);
			free(m->pend[i]);
		}
	}
	m->pend_n = 0;
	m->pend_oom = false;
}

static int emit_rect_tiles(bc_media *m, const bc_rect *area, bool force, int samp, int quality, bool mark_sharpen)
{
	int x0 = area->x & ~(BC_TILE - 1);
	int y0 = area->y & ~(BC_TILE - 1);
	int x1 = area->x + area->w;
	int y1 = area->y + area->h;
	int y, x;
	int sent = 0;
	for (y = y0; y < y1; y += BC_TILE) {
		for (x = x0; x < x1; x += BC_TILE) {
			bc_rect t;
			int rc;
			if (!m->running)
				return sent;
			t.x = x;
			t.y = y;
			t.w = BC_TILE;
			t.h = BC_TILE;
			if (t.x + t.w > m->width)
				t.w = m->width - t.x;
			if (t.y + t.h > m->height)
				t.h = m->height - t.y;
			if (t.w <= 0 || t.h <= 0)
				continue;
			rc = emit_tile(m, &t, force, samp, quality, mark_sharpen);
			if (rc < 0)
				return -1;
			sent += rc;
		}
	}
	return sent;
}

static int dirty_area(const bc_rect *dirty, int n)
{
	int i, area = 0;
	for (i = 0; i < n; i++)
		area += dirty[i].w * dirty[i].h;
	return area;
}

static bool any_sharpen(const bc_media *m)
{
	int i;
	if (!m->needs_sharpen)
		return false;
	for (i = 0; i < m->tile_count; i++) {
		if (m->needs_sharpen[i])
			return true;
	}
	return false;
}

static int sharpen_wait_ms(const bc_media *m, int64_t now)
{
	int i;
	int wait = -1;
	if (!m->needs_sharpen)
		return -1;
	for (i = 0; i < m->tile_count; i++) {
		int left;
		if (!m->needs_sharpen[i])
			continue;
		left = BC_SHARPEN_MS - (int)(now - m->tile_motion_ms[i]);
		if (left < 1)
			left = 1;
		if (wait < 0 || left < wait)
			wait = left;
	}
	return wait;
}

static int emit_sharpen(bc_media *m, int64_t now)
{
	int i, sent = 0;
	int quality = m->cfg.quality > 0 ? m->cfg.quality : 88;
	for (i = 0; i < m->tile_count; i++) {
		bc_rect t;
		int rc;
		if (!m->needs_sharpen[i])
			continue;
		if (now - m->tile_motion_ms[i] < BC_SHARPEN_MS)
			continue;
		t.x = (i % m->tiles_x) * BC_TILE;
		t.y = (i / m->tiles_x) * BC_TILE;
		t.w = BC_TILE;
		t.h = BC_TILE;
		if (t.x + t.w > m->width)
			t.w = m->width - t.x;
		if (t.y + t.h > m->height)
			t.h = m->height - t.y;
		rc = emit_tile(m, &t, true, TJSAMP_444, quality, false);
		if (rc < 0)
			return -1;
		sent += rc;
	}
	return sent;
}

static void *video_thread(void *arg)
{
	bc_media *m = arg;
	int fps = m->cfg.fps > 0 ? m->cfg.fps : 30;
	int frame_ms = 1000 / fps;
	int quality = m->cfg.quality > 0 ? m->cfg.quality : 88;
	if (frame_ms < 1)
		frame_ms = 1;

	while (m->running) {
		bc_rect dirty[BC_MAX_DIRTY];
		int n, i;
		int sent = 0;
		bool force;
		bool motion;
		int64_t t0, now;
		int waited;
		int timeout;
		int screen_area;
		int area;

		now = bc_now_ms();
		timeout = sharpen_wait_ms(m, now);
		if (!bc_capture_has_damage(m->cap))
			timeout = frame_ms;
		/* Bound the idle wait so a missed wakeup cannot pin pthread_join. */
		if (timeout < 0 || timeout > 200)
			timeout = 200;
		waited = bc_capture_wait(m->cap, timeout);
		if (!m->running)
			break;

		now = bc_now_ms();
		if (waited <= 0 && !m->force_full) {
			if (any_sharpen(m)) {
				int sharp;
				frame_begin(m);
				sharp = emit_sharpen(m, now);
				frame_end(m);
				if (sharp > 0)
					bc_log_debug("sharpened %d tiles 4:4:4 q=%d", sharp, quality);
			}
			if (bc_capture_has_damage(m->cap))
				continue;
		}

		if (waited > 0 || m->force_full || !bc_capture_has_damage(m->cap)) {
			/* Brief coalesce window so a burst of damage becomes fewer tiles. */
			if (bc_capture_has_damage(m->cap))
				bc_capture_wait(m->cap, 8);
			if (!m->running)
				break;

			force = m->force_full != 0;
			m->force_full = 0;
			n = bc_capture_take_dirty(m->cap, dirty, BC_MAX_DIRTY,
						  force || !bc_capture_has_damage(m->cap));
			if (n <= 0) {
				if (any_sharpen(m)) {
					int sharp;
					frame_begin(m);
					sharp = emit_sharpen(m, bc_now_ms());
					frame_end(m);
					if (sharp > 0)
						bc_log_debug("sharpened %d tiles 4:4:4 q=%d", sharp, quality);
				}
				continue;
			}
			screen_area = m->width * m->height;
			area = dirty_area(dirty, n);
			motion = !force && screen_area > 0 &&
				 (area * 100 >= screen_area * BC_MOTION_AREA_PCT ||
				  (m->motion_frames > 0 && area * 100 >= screen_area * 8 &&
				   now - m->last_large_ms < 120));
			if (motion) {
				m->motion_frames++;
				m->last_large_ms = now;
			} else if (!force) {
				m->motion_frames = 0;
			}
			t0 = bc_now_ms();
			frame_begin(m);
			for (i = 0; i < n; i++) {
				int rc;
				if (motion)
					rc = emit_rect_tiles(m, &dirty[i], force, TJSAMP_420, BC_MOTION_QUALITY, true);
				else
					rc = emit_rect_tiles(m, &dirty[i], force, TJSAMP_444, quality, false);
				if (rc < 0) {
					bc_log_warn("tile encode failed");
					break;
				}
				sent += rc;
			}
			frame_end(m);
			if (sent > 0)
				bc_log_debug("sent %d jpeg tiles %s", sent, motion ? "4:2:0" : "4:4:4");
			{
				int elapsed = (int)(bc_now_ms() - t0);
				if (elapsed < frame_ms)
					bc_sleep_ms(frame_ms - elapsed);
			}
		}

		if (any_sharpen(m)) {
			int sharp;
			frame_begin(m);
			sharp = emit_sharpen(m, bc_now_ms());
			frame_end(m);
			if (sharp > 0)
				bc_log_debug("sharpened %d tiles 4:4:4 q=%d", sharp, quality);
		}
	}
	return NULL;
}

bc_media *bc_media_create(const bc_config *cfg)
{
	bc_media *m = calloc(1, sizeof *m);
	if (!m)
		return NULL;
	m->cfg = *cfg;
	m->audio = bc_audio_create(cfg->pulse_monitor, cfg->mic_sink, cfg->silent_rms);
	return m;
}

void bc_media_destroy(bc_media *m)
{
	if (!m)
		return;
	bc_media_stop(m);
	bc_audio_destroy(m->audio);
	free(m);
}

int bc_media_start(bc_media *m, bc_tile_fn tile_cb, bc_pcm_fn pcm_cb, void *user)
{
	if (!m)
		return -1;
	if (m->running)
		return 0;
	m->cap = bc_capture_open(m->cfg.display, m->cfg.width, m->cfg.height);
	if (!m->cap)
		return -1;
	m->width = bc_capture_width(m->cap);
	m->height = bc_capture_height(m->cap);
	m->jpeg = bc_jpeg_open(m->cfg.quality);
	if (!m->jpeg) {
		bc_capture_close(m->cap);
		m->cap = NULL;
		return -1;
	}
	m->tile = malloc((size_t)BC_TILE * (size_t)BC_TILE * 4);
	m->prev = calloc((size_t)m->width * (size_t)m->height * 4, 1);
	m->tiles_x = (m->width + BC_TILE - 1) / BC_TILE;
	m->tiles_y = (m->height + BC_TILE - 1) / BC_TILE;
	m->tile_count = m->tiles_x * m->tiles_y;
	m->needs_sharpen = calloc((size_t)m->tile_count, 1);
	m->tile_motion_ms = calloc((size_t)m->tile_count, sizeof(int64_t));
	m->motion_frames = 0;
	m->last_large_ms = 0;
	if (!m->tile || !m->prev || !m->needs_sharpen || !m->tile_motion_ms) {
		free(m->tile);
		free(m->prev);
		free(m->needs_sharpen);
		free(m->tile_motion_ms);
		m->tile = NULL;
		m->prev = NULL;
		m->needs_sharpen = NULL;
		m->tile_motion_ms = NULL;
		bc_jpeg_close(m->jpeg);
		bc_capture_close(m->cap);
		m->jpeg = NULL;
		m->cap = NULL;
		return -1;
	}
	m->tile_cb = tile_cb;
	m->pcm_cb = pcm_cb;
	m->tile_user = user;
	m->audio_ts = 0;
	m->force_full = 1;
	m->running = 1;
	if (pthread_create(&m->vthread, NULL, video_thread, m) != 0) {
		m->running = 0;
		free(m->tile);
		free(m->prev);
		free(m->needs_sharpen);
		free(m->tile_motion_ms);
		m->tile = NULL;
		m->prev = NULL;
		m->needs_sharpen = NULL;
		m->tile_motion_ms = NULL;
		bc_jpeg_close(m->jpeg);
		bc_capture_close(m->cap);
		m->jpeg = NULL;
		m->cap = NULL;
		return -1;
	}
	if (m->audio)
		bc_audio_start(m->audio, on_pcm, m);
	bc_log_info("media pipeline started");
	return 0;
}

void bc_media_stop(bc_media *m)
{
	bool was_running;
	if (!m)
		return;
	was_running = m->running || m->cap || m->jpeg || m->tile || m->prev;
	if (m->running) {
		m->running = 0;
		if (m->cap)
			bc_capture_wakeup(m->cap);
		pthread_join(m->vthread, NULL);
	}
	if (m->audio)
		bc_audio_stop(m->audio);
	free(m->tile);
	free(m->prev);
	free(m->needs_sharpen);
	free(m->tile_motion_ms);
	for (int pi = 0; pi < m->pend_n; pi++)
		free(m->pend[pi]);
	free(m->pend);
	free(m->pend_len);
	m->pend = NULL;
	m->pend_len = NULL;
	m->pend_n = 0;
	m->pend_cap = 0;
	m->tile = NULL;
	m->prev = NULL;
	m->needs_sharpen = NULL;
	m->tile_motion_ms = NULL;
	if (m->jpeg)
		bc_jpeg_close(m->jpeg);
	m->jpeg = NULL;
	if (m->cap)
		bc_capture_close(m->cap);
	m->cap = NULL;
	m->tile_cb = NULL;
	m->pcm_cb = NULL;
	m->tile_user = NULL;
	if (was_running)
		bc_log_info("media pipeline stopped");
}

void bc_media_force_full(bc_media *m)
{
	if (!m)
		return;
	m->force_full = 1;
	if (m->cap)
		bc_capture_wakeup(m->cap);
}

int bc_media_width(const bc_media *m)
{
	return m ? m->width : 0;
}

int bc_media_height(const bc_media *m)
{
	return m ? m->height : 0;
}

int bc_media_audio_rms(const bc_media *m)
{
	return (m && m->audio) ? bc_audio_output_rms(m->audio) : 0;
}

bool bc_media_running(const bc_media *m)
{
	return m && m->running;
}

bc_audio *bc_media_audio(bc_media *m)
{
	return m ? m->audio : NULL;
}

void bc_media_on_mic_pcm(bc_media *m, const uint8_t *pcm, int len)
{
	if (m && m->audio)
		bc_audio_play_pcm(m->audio, pcm, len);
}
