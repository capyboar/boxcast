#include "session.h"
#ifdef WXCAST
#include "actions.h"
#endif
#include "log.h"
#include "media.h"
#include "util.h"
#include "webcam.h"
#include "x11_clipboard.h"
#include "x11_input.h"

#include <json-c/json.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OUTQ_MAX 64
#define BINQ_MAX 128
#define AUDQ_MAX 32
#define INQ_MAX 64
#define BC_AUD_MAGIC "AUD0"
#define BC_MIC_MAGIC "MIC0"

typedef struct outmsg {
	char *data;
	int len;
} outmsg;

struct bc_session_mgr {
	bc_config cfg;
	bc_http *http;
	bc_conn *conn;
	bc_media *media;
	bc_webcam *webcam;
	bc_input *input;
	bc_clip *clip;
	int desk_w;
	int desk_h;
	int64_t last_hb;
	int64_t hidden_since;
	int64_t silent_since;
	bool hidden;
	bool mic_on;
	bool active;
	bool stopping;
	pthread_mutex_t mu;
	outmsg outq[OUTQ_MAX];
	int out_n;
	outmsg binq[BINQ_MAX];
	int bin_n;
	outmsg audq[AUDQ_MAX];
	int aud_n;
	outmsg inq[INQ_MAX];
	int in_n;
};

static void enqueue(bc_session_mgr *s, const char *json)
{
	pthread_mutex_lock(&s->mu);
	if (s->out_n < OUTQ_MAX) {
		s->outq[s->out_n].data = bc_strdup(json);
		s->outq[s->out_n].len = (int)strlen(json);
		s->out_n++;
	}
	pthread_mutex_unlock(&s->mu);
	bc_http_wakeup(s->http);
}

static bool session_audio_active(bc_session_mgr *s)
{
	int rms = bc_media_audio_rms(s->media);
	/* Mic counts only while the client reports it enabled. Decoded packets can
	 * leave the audio object's flag set after the call ends. */
	return s->mic_on || rms >= s->cfg.silent_rms;
}

static void set_hidden(bc_session_mgr *s, bool hidden)
{
	int64_t now = bc_now_ms();
	if (hidden && !s->hidden)
		s->hidden_since = now;
	if (!hidden) {
		s->hidden_since = 0;
		s->silent_since = 0;
	}
	s->hidden = hidden;
	if (hidden && !session_audio_active(s) && !s->silent_since)
		s->silent_since = now;
	if (hidden && session_audio_active(s))
		s->silent_since = 0;
}

static void send_json(bc_session_mgr *s, json_object *obj)
{
	const char *txt = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
	enqueue(s, txt);
}

static void enqueue_bin(bc_session_mgr *s, const uint8_t *data, int len)
{
	bool queued = false;
	if (!data || len <= 0)
		return;
	/* Capture thread must never sleep or wait for the HTTP thread. */
	pthread_mutex_lock(&s->mu);
	if (s->active && !s->stopping && s->bin_n < BINQ_MAX) {
		s->binq[s->bin_n].data = malloc((size_t)len);
		if (s->binq[s->bin_n].data) {
			memcpy(s->binq[s->bin_n].data, data, (size_t)len);
			s->binq[s->bin_n].len = len;
			s->bin_n++;
			queued = true;
		}
	}
	pthread_mutex_unlock(&s->mu);
	if (queued)
		bc_http_wakeup(s->http);
}

static void free_queues_locked(bc_session_mgr *s)
{
	int i;
	for (i = 0; i < s->out_n; i++)
		free(s->outq[i].data);
	s->out_n = 0;
	for (i = 0; i < s->bin_n; i++)
		free(s->binq[i].data);
	s->bin_n = 0;
	for (i = 0; i < s->aud_n; i++)
		free(s->audq[i].data);
	s->aud_n = 0;
	for (i = 0; i < s->in_n; i++)
		free(s->inq[i].data);
	s->in_n = 0;
}

static void release_idle_memory(void)
{
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

static void teardown(bc_session_mgr *s, const char *why)
{
	bc_conn *old;

	pthread_mutex_lock(&s->mu);
	if (s->stopping || (!s->active && !s->conn)) {
		pthread_mutex_unlock(&s->mu);
		return;
	}
	s->stopping = true;
	old = s->conn;
	s->conn = NULL;
	s->active = false;
	pthread_mutex_unlock(&s->mu);

	/* Joins must run without s->mu. The capture thread takes that mutex in on_tile. */
	if (why)
		bc_log_info("session teardown: %s", why);
	if (s->media)
		bc_media_stop(s->media);
	if (s->webcam)
		bc_webcam_close(s->webcam);

	pthread_mutex_lock(&s->mu);
	free_queues_locked(s);
	s->hidden = false;
	s->mic_on = false;
	s->hidden_since = 0;
	s->silent_since = 0;
	s->stopping = false;
	pthread_mutex_unlock(&s->mu);

	if (old)
		bc_http_ws_close(old);
	release_idle_memory();
}

static void handle_input_json(bc_session_mgr *s, const char *msg, int len)
{
	json_object *o = json_tokener_parse(msg);
	json_object *jt;
	const char *t;
	(void)len;
	if (!o)
		return;
	if (!json_object_object_get_ex(o, "t", &jt)) {
		json_object_put(o);
		return;
	}
	t = json_object_get_string(jt);
	s->last_hb = bc_now_ms();
	if (!strcmp(t, "m") || !strcmp(t, "d") || !strcmp(t, "u")) {
		json_object *jx, *jy, *jb;
		int x = 0, y = 0, b = 1;
		if (json_object_object_get_ex(o, "x", &jx))
			x = json_object_get_int(jx);
		if (json_object_object_get_ex(o, "y", &jy))
			y = json_object_get_int(jy);
		if (json_object_object_get_ex(o, "b", &jb))
			b = json_object_get_int(jb);
		if (s->input)
			bc_input_move(s->input, x, y);
		if (!strcmp(t, "d") && s->input)
			bc_input_button(s->input, b, true);
		if (!strcmp(t, "u") && s->input)
			bc_input_button(s->input, b, false);
	} else if (!strcmp(t, "w")) {
		json_object *jdx, *jdy;
		int dx = 0, dy = 0;
		if (json_object_object_get_ex(o, "dx", &jdx))
			dx = json_object_get_int(jdx);
		if (json_object_object_get_ex(o, "dy", &jdy))
			dy = json_object_get_int(jdy);
		if (s->input)
			bc_input_scroll(s->input, dx, dy);
	} else if (!strcmp(t, "k")) {
		json_object *jk, *jc, *jd;
		const char *key = "";
		const char *code = "";
		bool down = true;
		if (json_object_object_get_ex(o, "key", &jk))
			key = json_object_get_string(jk);
		if (json_object_object_get_ex(o, "code", &jc))
			code = json_object_get_string(jc);
		if (json_object_object_get_ex(o, "down", &jd))
			down = json_object_get_boolean(jd);
		if (s->input)
			bc_input_key(s->input, key, code, down);
	} else if (!strcmp(t, "text")) {
		json_object *js;
		if (json_object_object_get_ex(o, "s", &js)) {
			const char *txt = json_object_get_string(js);
			if (txt && txt[0] && s->input) {
				unsigned char c0 = (unsigned char)txt[0];
				if (!txt[1] && c0 >= 0x20 && c0 < 0x7f) {
					char key[2] = {txt[0], 0};
					bc_input_key(s->input, key, NULL, true);
					bc_input_key(s->input, key, NULL, false);
				} else if (s->clip) {
					int i;
					/* Unicode text is more reliable as a clipboard paste than as XTest keysyms. */
					bc_clip_set(s->clip, txt);
					bc_clip_pump(s->clip);
					bc_input_paste(s->input);
					for (i = 0; i < 20; i++) {
						bc_clip_pump(s->clip);
						bc_sleep_ms(5);
					}
				}
			}
		}
#ifdef WXCAST
	} else if (!strcmp(t, "action")) {
		json_object *jn;
		const char *name = NULL;
		if (json_object_object_get_ex(o, "name", &jn))
			name = json_object_get_string(jn);
		wx_action_spawn(name, s->cfg.display);
#endif
	} else if (!strcmp(t, "clip")) {
		json_object *js;
		if (json_object_object_get_ex(o, "s", &js) && s->clip)
			bc_clip_set(s->clip, json_object_get_string(js));
	} else if (!strcmp(t, "vis")) {
		json_object *jh;
		bool hidden = false;
		if (json_object_object_get_ex(o, "hidden", &jh))
			hidden = json_object_get_boolean(jh);
		set_hidden(s, hidden);
	} else if (!strcmp(t, "mic")) {
		json_object *jo;
		bool on = false;
		if (json_object_object_get_ex(o, "on", &jo))
			on = json_object_get_boolean(jo);
		s->mic_on = on;
		if (s->media && bc_media_audio(s->media))
			bc_audio_set_mic_active(bc_media_audio(s->media), on);
	} else if (!strcmp(t, "cam")) {
		json_object *jo;
		bool on = false;
		if (json_object_object_get_ex(o, "on", &jo))
			on = json_object_get_boolean(jo);
		bc_webcam_set_enabled(s->webcam, on);
	} else if (!strcmp(t, "hb")) {
		/* already stamped */
	}
	json_object_put(o);
}

static void enqueue_input(bc_session_mgr *s, const char *msg, int len)
{
	if (!s || !msg || len <= 0 || len > BC_MAX_JSON)
		return;
	pthread_mutex_lock(&s->mu);
	if (s->in_n < INQ_MAX) {
		s->inq[s->in_n].data = malloc((size_t)len + 1);
		if (s->inq[s->in_n].data) {
			memcpy(s->inq[s->in_n].data, msg, (size_t)len);
			s->inq[s->in_n].data[len] = '\0';
			s->inq[s->in_n].len = len;
			s->in_n++;
		}
	}
	pthread_mutex_unlock(&s->mu);
	bc_http_wakeup(s->http);
}

static void enqueue_audio(bc_session_mgr *s, const uint8_t *data, int len)
{
	if (!data || len <= 0)
		return;
	pthread_mutex_lock(&s->mu);
	if (s->active && !s->stopping && s->aud_n < AUDQ_MAX) {
		s->audq[s->aud_n].data = malloc((size_t)len);
		if (s->audq[s->aud_n].data) {
			memcpy(s->audq[s->aud_n].data, data, (size_t)len);
			s->audq[s->aud_n].len = len;
			s->aud_n++;
		}
	}
	pthread_mutex_unlock(&s->mu);
	bc_http_wakeup(s->http);
}

static void on_tile(const uint8_t *frame, int len, void *user)
{
	bc_session_mgr *s = user;
	enqueue_bin(s, frame, len);
}

static void on_pcm(const uint8_t *pcm, int len, void *user)
{
	bc_session_mgr *s = user;
	uint8_t frame[4 + 1920];
	if (!pcm || len <= 0 || len > 1920)
		return;
	memcpy(frame, BC_AUD_MAGIC, 4);
	memcpy(frame + 4, pcm, (size_t)len);
	enqueue_audio(s, frame, 4 + len);
}

static void on_clip_changed(const char *utf8, void *user)
{
	bc_session_mgr *s = user;
	json_object *o;
	if (!utf8 || !s->active)
		return;
	o = json_object_new_object();
	json_object_object_add(o, "t", json_object_new_string("clip"));
	json_object_object_add(o, "s", json_object_new_string(utf8));
	if (s->conn)
		send_json(s, o);
	json_object_put(o);
}

static int start_session(bc_session_mgr *s, bc_conn *conn)
{
	if (s->conn && s->conn != conn) {
		bc_log_info("replacing existing session");
		teardown(s, "replaced");
	}

	s->conn = conn;
	s->active = true;
	if (bc_media_start(s->media, on_tile, on_pcm, s) < 0) {
		s->active = false;
		s->conn = NULL;
		return -1;
	}
	s->desk_w = bc_media_width(s->media);
	s->desk_h = bc_media_height(s->media);
	if (!s->input)
		s->input = bc_input_open(s->cfg.display, s->desk_w, s->desk_h);
#ifdef WXCAST
		if (s->input)
			bc_input_set_allow_escape(s->input, s->cfg.allow_escape);
#endif
	if (!s->clip)
		s->clip = bc_clip_open(s->cfg.display);
	s->last_hb = bc_now_ms();
	s->hidden = false;
	s->hidden_since = 0;
	s->silent_since = 0;
	{
		json_object *o = json_object_new_object();
		json_object_object_add(o, "type", json_object_new_string("screen"));
		json_object_object_add(o, "width", json_object_new_int(s->desk_w));
		json_object_object_add(o, "height", json_object_new_int(s->desk_h));
		json_object_object_add(o, "codec", json_object_new_string("jpeg"));
		json_object_object_add(o, "audio", json_object_new_string("pcm-s16le"));
		json_object_object_add(o, "rate", json_object_new_int(48000));
		json_object_object_add(o, "channels", json_object_new_int(1));
		send_json(s, o);
		json_object_put(o);
	}
	bc_log_info("session started %dx%d", s->desk_w, s->desk_h);
	return 0;
}

bc_session_mgr *bc_session_create(const bc_config *cfg, bc_http *http)
{
	bc_session_mgr *s = calloc(1, sizeof *s);
	if (!s)
		return NULL;
	s->cfg = *cfg;
	s->http = http;
	pthread_mutex_init(&s->mu, NULL);
	s->media = bc_media_create(cfg);
	s->webcam = bc_webcam_create(cfg);
	return s;
}

void bc_session_destroy(bc_session_mgr *s)
{
	if (!s)
		return;
	teardown(s, "shutdown");
	bc_input_close(s->input);
	bc_clip_close(s->clip);
	bc_media_destroy(s->media);
	bc_webcam_destroy(s->webcam);
	pthread_mutex_destroy(&s->mu);
	free(s);
}

void bc_session_on_ws_open(bc_session_mgr *s, bc_conn *conn)
{
	if (start_session(s, conn) < 0) {
		bc_log_error("failed to start session");
		bc_http_ws_close(conn);
	}
}

void bc_session_on_ws_msg(bc_session_mgr *s, bc_conn *conn, const char *data, int len, int opcode)
{
	json_object *o;
	json_object *jt;
	const char *type;
	char *tmp;
	if (conn != s->conn)
		return;
	if (opcode == 0x2) {
		if (len >= 6 && len <= BC_MAX_WS_BIN && memcmp(data, BC_MIC_MAGIC, 4) == 0) {
			s->last_hb = bc_now_ms();
			if (s->mic_on && s->media)
				bc_media_on_mic_pcm(s->media, (const uint8_t *)data + 4, len - 4);
		} else if (len > 1 && len <= BC_MAX_WS_BIN && (unsigned char)data[0] == 2) {
			s->last_hb = bc_now_ms();
			bc_webcam_push_jpeg(s->webcam, (const uint8_t *)data + 1, len - 1);
		}
		return;
	}
	if (len <= 0 || len > BC_MAX_JSON)
		return;
	tmp = malloc((size_t)len + 1);
	if (!tmp)
		return;
	memcpy(tmp, data, (size_t)len);
	tmp[len] = '\0';
	s->last_hb = bc_now_ms();
	o = json_tokener_parse(tmp);
	if (!o) {
		free(tmp);
		return;
	}
	if (!json_object_object_get_ex(o, "type", &jt)) {
		/* Pointer JSON can wait for the tick. Mic on/off must apply before
		 * the next binary MIC0 frame on this socket, or the samples are dropped. */
		if (json_object_object_get_ex(o, "t", &jt)) {
			const char *kind = json_object_get_string(jt);
			if (kind && (!strcmp(kind, "mic") || !strcmp(kind, "cam") ||
				     !strcmp(kind, "vis") || !strcmp(kind, "hb")))
				handle_input_json(s, tmp, len);
			else
				enqueue_input(s, tmp, len);
		}
		json_object_put(o);
		free(tmp);
		return;
	}
	type = json_object_get_string(jt);
	if (!strcmp(type, "bye")) {
		json_object_put(o);
		free(tmp);
		teardown(s, "client bye");
		return;
	} else if (!strcmp(type, "vis")) {
		json_object *jh;
		bool hidden = false;
		if (json_object_object_get_ex(o, "hidden", &jh))
			hidden = json_object_get_boolean(jh);
		set_hidden(s, hidden);
	} else if (!strcmp(type, "mic")) {
		json_object *jo;
		bool on = false;
		if (json_object_object_get_ex(o, "on", &jo))
			on = json_object_get_boolean(jo);
		s->mic_on = on;
		if (s->media && bc_media_audio(s->media))
			bc_audio_set_mic_active(bc_media_audio(s->media), on);
	} else if (!strcmp(type, "cam")) {
		json_object *jo;
		bool on = false;
		if (json_object_object_get_ex(o, "on", &jo))
			on = json_object_get_boolean(jo);
		bc_webcam_set_enabled(s->webcam, on);
#ifdef WXCAST
	} else if (!strcmp(type, "action")) {
		json_object *jn;
		const char *name = NULL;
		if (json_object_object_get_ex(o, "name", &jn))
			name = json_object_get_string(jn);
		wx_action_spawn(name, s->cfg.display);
#endif
	} else if (!strcmp(type, "hb")) {
		/* heartbeat already stamped */
	}
	json_object_put(o);
	free(tmp);
}

void bc_session_on_ws_close(bc_session_mgr *s, bc_conn *conn)
{
	if (s->conn == conn) {
		teardown(s, "websocket closed");
		bc_log_info("websocket closed, pipeline stopped");
	}
}

void bc_session_tick(bc_session_mgr *s)
{
	int64_t now = bc_now_ms();
	outmsg local[INQ_MAX];
	int n, i;

	/* Re-lock the webcam if the startup YUYV lock has not succeeded yet. */
	bc_webcam_maintain(s->webcam);

	pthread_mutex_lock(&s->mu);
	n = s->in_n;
	memcpy(local, s->inq, sizeof(outmsg) * (size_t)n);
	s->in_n = 0;
	pthread_mutex_unlock(&s->mu);
	for (i = 0; i < n; i++) {
		if (local[i].data)
			handle_input_json(s, local[i].data, local[i].len);
		free(local[i].data);
	}

	if (s->clip)
		bc_clip_poll(s->clip, on_clip_changed, s);
	if (!s->active || !s->conn)
		return;
	if (s->hidden) {
		if (session_audio_active(s)) {
			s->silent_since = 0;
		} else if (!s->silent_since) {
			s->silent_since = now;
		} else if (now - s->silent_since > s->cfg.hidden_timeout_ms) {
			teardown(s, "hidden+silent timeout");
			return;
		}
	}
	if (now - s->last_hb > s->cfg.heartbeat_timeout_ms) {
		/* Background audio must survive a suspended PWA that cannot heartbeat. */
		if (!(s->hidden && session_audio_active(s))) {
			teardown(s, "heartbeat timeout");
			return;
		}
	}
}

void bc_session_flush(bc_session_mgr *s)
{
	outmsg local[BINQ_MAX];
	int n, i;
	pthread_mutex_lock(&s->mu);
	n = s->out_n;
	memcpy(local, s->outq, sizeof(outmsg) * (size_t)n);
	s->out_n = 0;
	pthread_mutex_unlock(&s->mu);
	for (i = 0; i < n; i++) {
		if (s->conn && local[i].data)
			bc_http_ws_send(s->conn, local[i].data, local[i].len);
		free(local[i].data);
	}

	pthread_mutex_lock(&s->mu);
	n = s->aud_n;
	memcpy(local, s->audq, sizeof(outmsg) * (size_t)n);
	s->aud_n = 0;
	pthread_mutex_unlock(&s->mu);
	for (i = 0; i < n; i++) {
		if (s->conn && local[i].data)
			bc_http_ws_send_bin(s->conn, local[i].data, local[i].len);
		free(local[i].data);
	}

	pthread_mutex_lock(&s->mu);
	n = s->bin_n;
	memcpy(local, s->binq, sizeof(outmsg) * (size_t)n);
	s->bin_n = 0;
	pthread_mutex_unlock(&s->mu);
	for (i = 0; i < n; i++) {
		if (s->conn && local[i].data)
			bc_http_ws_send_bin(s->conn, local[i].data, local[i].len);
		free(local[i].data);
	}
}
