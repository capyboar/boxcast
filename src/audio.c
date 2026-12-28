#include "audio.h"
#include "log.h"

#include <math.h>
#include <pulse/error.h>
#include <pulse/pulseaudio.h>
#include <pulse/simple.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>

#define BC_RATE 48000
#define BC_CH 2
#define BC_FRAME 960 /* 20 ms */
#define BC_FRAME_BYTES (BC_FRAME * BC_CH * 2)
#define BC_RING_CAP (BC_RATE * 3)          /* 3 s, holds audio if the sink is slow to start */
#define BC_PRIME_SAMPLES (BC_FRAME * 10)   /* 200 ms: covers 0-60 ms jitter plus an 80 ms burst */
#define BC_HIGH_SAMPLES (BC_FRAME * 60)    /* 1200 ms: keep startup backlog */
#define BC_TRIM_SAMPLES (BC_FRAME * 15)    /* 300 ms */
#define BC_FADE_SAMPLES (BC_RATE * 3 / 1000) /* 3 ms */

struct bc_audio {
	char monitor[256];
	char mic_sink[64];
	int silent_rms;
	pa_threaded_mainloop *ml;
	pa_context *ctx;
	pa_stream *rec;
	pa_stream *play;
	pa_stream *mic_keep;
	pthread_t silence_thread;
	int silence_thread_on;
	volatile int running;
	bc_audio_packet_fn cb;
	void *user;
	volatile int out_rms;
	volatile int mic_on;
	bool available;
	int16_t mono[BC_FRAME];
	int mono_n;
	uint8_t rem[4];
	int rem_n;

	/* Mic jitter ring. The WebSocket thread only pushes; PulseAudio's write
	 * callback pulls on the sink clock, so delivery jitter cannot underrun
	 * the playback stream. */
	pthread_mutex_t ring_mu;
	int16_t ring[BC_RING_CAP];
	int ring_r;
	int ring_n;
	int mic_playing;
	int16_t last_sample;
};

static int rms_s16(const int16_t *s, int n)
{
	double acc = 0;
	int i;
	if (n <= 0)
		return 0;
	for (i = 0; i < n; i++)
		acc += (double)s[i] * (double)s[i];
	return (int)sqrt(acc / n);
}

static void ensure_null_sink(const char *sink)
{
	pa_simple *probe;
	pa_sample_spec ss;
	char cmd[512];
	ss.format = PA_SAMPLE_S16LE;
	ss.rate = BC_RATE;
	ss.channels = 1;
	probe = pa_simple_new(NULL, "boxcast-probe", PA_STREAM_PLAYBACK, sink, "probe", &ss,
			      NULL, NULL, NULL);
	if (probe) {
		pa_simple_free(probe);
		return;
	}
	snprintf(cmd, sizeof cmd,
		 "pactl load-module module-null-sink sink_name=%s sink_properties=device.description=%s >/dev/null 2>&1",
		 sink, sink);
	if (system(cmd) != 0)
		bc_log_warn("could not create Pulse null sink %s", sink);
	else
		bc_log_info("created Pulse virtual mic sink %s (monitor %s.monitor)", sink, sink);
}

static void resolve_monitor(char *out, size_t n, const char *requested)
{
	FILE *fp;
	char line[256];
	if (requested && requested[0]) {
		snprintf(out, n, "%s", requested);
		return;
	}
	fp = popen("pactl get-default-sink 2>/dev/null", "r");
	if (fp && fgets(line, sizeof line, fp)) {
		size_t len = strlen(line);
		while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';
		snprintf(out, n, "%s.monitor", line);
		pclose(fp);
		return;
	}
	if (fp)
		pclose(fp);
	snprintf(out, n, "@DEFAULT_MONITOR@");
}

static void emit_mono_frame(bc_audio *a)
{
	if (!a->cb || !a->running)
		return;
	a->cb((const uint8_t *)a->mono, BC_FRAME * (int)sizeof(int16_t), a->user);
	a->mono_n = 0;
}

static void consume_stereo(bc_audio *a, const uint8_t *data, size_t nbytes)
{
	size_t off = 0;
	while (off < nbytes || a->rem_n) {
		uint8_t sample[4];
		int16_t left, right;
		if (a->rem_n) {
			int need = 4 - a->rem_n;
			int take = (int)(nbytes - off);
			if (take > need)
				take = need;
			if (take > 0) {
				memcpy(a->rem + a->rem_n, data + off, (size_t)take);
				a->rem_n += take;
				off += (size_t)take;
			}
			if (a->rem_n < 4)
				break;
			memcpy(sample, a->rem, 4);
			a->rem_n = 0;
		} else {
			if (nbytes - off < 4) {
				a->rem_n = (int)(nbytes - off);
				memcpy(a->rem, data + off, (size_t)a->rem_n);
				break;
			}
			memcpy(sample, data + off, 4);
			off += 4;
		}
		memcpy(&left, sample, 2);
		memcpy(&right, sample + 2, 2);
		a->mono[a->mono_n++] = (int16_t)(((int)left + (int)right) / 2);
		if (a->mono_n == BC_FRAME) {
			a->out_rms = rms_s16(a->mono, BC_FRAME);
			emit_mono_frame(a);
		}
	}
}

static void on_drop_record(pa_stream *stream, size_t nbytes, void *userdata)
{
	(void)nbytes;
	(void)userdata;
	for (;;) {
		const void *data = NULL;
		size_t chunk = 0;
		if (pa_stream_peek(stream, &data, &chunk) < 0 || chunk == 0)
			return;
		pa_stream_drop(stream);
	}
}

static void on_record(pa_stream *stream, size_t nbytes, void *userdata)
{
	bc_audio *a = userdata;
	(void)nbytes;
	if (!a->running)
		return;
	for (;;) {
		const void *data = NULL;
		size_t chunk = 0;
		if (pa_stream_peek(stream, &data, &chunk) < 0)
			return;
		if (chunk == 0)
			return;
		if (!data)
			pa_stream_drop(stream);
		else {
			consume_stereo(a, data, chunk);
			pa_stream_drop(stream);
		}
	}
}

static void on_context_state(pa_context *ctx, void *userdata)
{
	bc_audio *a = userdata;
	pa_context_state_t st = pa_context_get_state(ctx);
	if (st == PA_CONTEXT_READY || st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED)
		pa_threaded_mainloop_signal(a->ml, 0);
}

static int wait_context_ready(bc_audio *a)
{
	for (;;) {
		pa_context_state_t st = pa_context_get_state(a->ctx);
		if (st == PA_CONTEXT_READY)
			return 0;
		if (!PA_CONTEXT_IS_GOOD(st))
			return -1;
		pa_threaded_mainloop_wait(a->ml);
	}
}

static void *silence_thread(void *arg)
{
	bc_audio *a = arg;
	int16_t zero[BC_FRAME];
	memset(zero, 0, sizeof zero);
	while (a->running) {
		a->out_rms = 0;
		if (a->cb)
			a->cb((const uint8_t *)zero, (int)sizeof zero, a->user);
		usleep(20000);
	}
	return NULL;
}

static void close_pulse_locked(bc_audio *a)
{
	if (a->rec) {
		pa_stream_set_read_callback(a->rec, NULL, NULL);
		pa_stream_disconnect(a->rec);
		pa_stream_unref(a->rec);
		a->rec = NULL;
	}
	if (a->play) {
		pa_stream_disconnect(a->play);
		pa_stream_unref(a->play);
		a->play = NULL;
	}
	if (a->mic_keep) {
		pa_stream_set_read_callback(a->mic_keep, NULL, NULL);
		pa_stream_disconnect(a->mic_keep);
		pa_stream_unref(a->mic_keep);
		a->mic_keep = NULL;
	}
	if (a->ctx) {
		pa_context_disconnect(a->ctx);
		pa_context_unref(a->ctx);
		a->ctx = NULL;
	}
}

static void ring_drop_oldest(bc_audio *a, int drop)
{
	if (drop <= 0)
		return;
	if (drop > a->ring_n)
		drop = a->ring_n;
	a->ring_r = (a->ring_r + drop) % BC_RING_CAP;
	a->ring_n -= drop;
}

static void ring_push(bc_audio *a, const int16_t *src, int n)
{
	int i;
	for (i = 0; i < n; i++) {
		int w;
		if (a->ring_n == BC_RING_CAP)
			ring_drop_oldest(a, 1);
		w = (a->ring_r + a->ring_n) % BC_RING_CAP;
		a->ring[w] = src[i];
		a->ring_n++;
	}
	/* While priming, keep samples up to the ring capacity. The playback
	 * callback may not run until the sink starts, and dropping then would
	 * shorten the tone. Latency is trimmed once playback is running. */
	if (a->mic_playing && a->ring_n > BC_HIGH_SAMPLES)
		ring_drop_oldest(a, a->ring_n - BC_TRIM_SAMPLES);
}

static int16_t ring_pop(bc_audio *a)
{
	int16_t v = a->ring[a->ring_r];
	a->ring_r = (a->ring_r + 1) % BC_RING_CAP;
	a->ring_n--;
	return v;
}

/* Fill one stereo playback request from the jitter ring, or with silence. */
static void fill_playback(bc_audio *a, int16_t *stereo, int frames)
{
	int i;
	int fade_left = 0;
	int16_t fade_from = 0;

	pthread_mutex_lock(&a->ring_mu);
	if (!a->mic_on) {
		a->ring_n = 0;
		a->ring_r = 0;
		a->mic_playing = 0;
		a->last_sample = 0;
	}
	if (a->mic_on && !a->mic_playing && a->ring_n >= BC_PRIME_SAMPLES) {
		a->mic_playing = 1;
		if (a->ring_n > BC_HIGH_SAMPLES)
			ring_drop_oldest(a, a->ring_n - BC_TRIM_SAMPLES);
	}

	for (i = 0; i < frames; i++) {
		int16_t sample = 0;
		if (a->mic_on && a->mic_playing) {
			if (a->ring_n > 0) {
				sample = ring_pop(a);
				a->last_sample = sample;
			} else {
				/* Starved: fade the last sample to silence, then re-prime. */
				a->mic_playing = 0;
				fade_from = a->last_sample;
				fade_left = BC_FADE_SAMPLES;
				a->last_sample = 0;
			}
		}
		if (fade_left > 0) {
			sample = (int16_t)((int)fade_from * fade_left / BC_FADE_SAMPLES);
			fade_left--;
		}
		stereo[i * 2] = sample;
		stereo[i * 2 + 1] = sample;
	}
	pthread_mutex_unlock(&a->ring_mu);
}

static void on_play_write(pa_stream *stream, size_t nbytes, void *userdata)
{
	bc_audio *a = userdata;
	int16_t stereo[BC_FRAME * BC_CH * 2];
	const size_t frame_bytes = BC_CH * 2;

	if (!a->running || nbytes == 0)
		return;
	while (nbytes >= frame_bytes) {
		size_t chunk = nbytes;
		int frames;
		if (chunk > sizeof stereo)
			chunk = sizeof stereo;
		chunk -= chunk % frame_bytes;
		if (chunk == 0)
			break;
		frames = (int)(chunk / frame_bytes);
		fill_playback(a, stereo, frames);
		if (pa_stream_write(stream, stereo, chunk, NULL, 0, PA_SEEK_RELATIVE) < 0)
			return;
		nbytes -= chunk;
	}
}

bc_audio *bc_audio_create(const char *monitor, const char *mic_sink, int silent_rms)
{
	bc_audio *a = calloc(1, sizeof *a);
	if (!a)
		return NULL;
	pthread_mutex_init(&a->ring_mu, NULL);
	a->silent_rms = silent_rms;
	snprintf(a->mic_sink, sizeof a->mic_sink, "%s",
		 mic_sink && mic_sink[0] ? mic_sink : "boxcast_mic");
	ensure_null_sink(a->mic_sink);
	resolve_monitor(a->monitor, sizeof a->monitor, monitor);
	a->available = true;
	bc_log_info("audio monitor=%s mic_sink=%s", a->monitor, a->mic_sink);
	return a;
}

void bc_audio_destroy(bc_audio *a)
{
	if (!a)
		return;
	bc_audio_stop(a);
	pthread_mutex_destroy(&a->ring_mu);
	free(a);
}

int bc_audio_start(bc_audio *a, bc_audio_packet_fn cb, void *user)
{
	pa_sample_spec ss;
	pa_buffer_attr rec_attr;
	pa_buffer_attr play_attr;
	int rc = -1;

	if (!a)
		return -1;
	if (a->running)
		return 0;
	a->cb = cb;
	a->user = user;
	a->mono_n = 0;
	a->rem_n = 0;
	a->mic_on = 0;
	a->running = 1;

	a->ml = pa_threaded_mainloop_new();
	if (!a->ml)
		goto fail;
	if (pa_threaded_mainloop_start(a->ml) < 0) {
		pa_threaded_mainloop_free(a->ml);
		a->ml = NULL;
		goto fail;
	}

	pa_threaded_mainloop_lock(a->ml);
	a->ctx = pa_context_new(pa_threaded_mainloop_get_api(a->ml), "boxcast");
	if (!a->ctx) {
		pa_threaded_mainloop_unlock(a->ml);
		goto fail;
	}
	pa_context_set_state_callback(a->ctx, on_context_state, a);
	if (pa_context_connect(a->ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0 ||
	    wait_context_ready(a) < 0) {
		bc_log_warn("pulse connect failed: %s", pa_strerror(pa_context_errno(a->ctx)));
		close_pulse_locked(a);
		pa_threaded_mainloop_unlock(a->ml);
		goto fail_loop;
	}

	ss.format = PA_SAMPLE_S16LE;
	ss.rate = BC_RATE;
	ss.channels = BC_CH;

	memset(&rec_attr, 0xff, sizeof rec_attr);
	rec_attr.fragsize = BC_FRAME_BYTES;
	rec_attr.maxlength = BC_FRAME_BYTES * 4;
	a->rec = pa_stream_new(a->ctx, "desktop", &ss, NULL);
	if (a->rec) {
		pa_stream_set_read_callback(a->rec, on_record, a);
		if (pa_stream_connect_record(a->rec, a->monitor,
					     &rec_attr,
					     PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE) < 0) {
			bc_log_warn("pulse record %s failed: %s (sending silence)", a->monitor,
				    pa_strerror(pa_context_errno(a->ctx)));
			pa_stream_unref(a->rec);
			a->rec = NULL;
		}
	}

	memset(&play_attr, 0xff, sizeof play_attr);
	/* The sink clock pulls from the jitter ring in the write callback.
	 * Keep PulseAudio's own buffer short (40 ms) and always feed it, with
	 * silence while the ring is priming or the mic is off, so the stream
	 * never underruns and never waits on the default prebuf. */
	play_attr.tlength = BC_FRAME_BYTES * 2;
	play_attr.maxlength = BC_FRAME_BYTES * 8;
	play_attr.minreq = BC_FRAME_BYTES;
	a->play = pa_stream_new(a->ctx, "browser-mic", &ss, NULL);
	if (a->play) {
		pa_stream_set_write_callback(a->play, on_play_write, a);
		if (pa_stream_connect_playback(a->play, a->mic_sink, &play_attr,
					       PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE,
					       NULL, NULL) < 0) {
			bc_log_warn("pulse playback %s failed: %s", a->mic_sink,
				    pa_strerror(pa_context_errno(a->ctx)));
			pa_stream_unref(a->play);
			a->play = NULL;
		}
	}
	/* A cold null sink can delay the first audible mic samples by about 2 s.
	 * Keeping the monitor open keeps the sink running, as a recording client would. */
	{
		char mon[80];
		snprintf(mon, sizeof mon, "%s.monitor", a->mic_sink);
		a->mic_keep = pa_stream_new(a->ctx, "mic-keepalive", &ss, NULL);
		if (a->mic_keep) {
			pa_stream_set_read_callback(a->mic_keep, on_drop_record, a);
			if (pa_stream_connect_record(a->mic_keep, mon, &rec_attr,
						     PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE) < 0) {
				pa_stream_unref(a->mic_keep);
				a->mic_keep = NULL;
			}
		}
	}
	pa_threaded_mainloop_unlock(a->ml);

	if (!a->rec) {
		if (pthread_create(&a->silence_thread, NULL, silence_thread, a) != 0) {
			a->running = 0;
			goto fail_loop;
		}
		a->silence_thread_on = 1;
	}
	return 0;

fail_loop:
	if (a->ml) {
		pa_threaded_mainloop_stop(a->ml);
		pa_threaded_mainloop_free(a->ml);
		a->ml = NULL;
	}
fail:
	a->running = 0;
	a->cb = NULL;
	a->user = NULL;
	return rc;
}

void bc_audio_stop(bc_audio *a)
{
	if (!a || !a->running)
		return;
	a->running = 0;
	a->mic_on = 0;
	if (a->silence_thread_on) {
		pthread_join(a->silence_thread, NULL);
		a->silence_thread_on = 0;
	}
	if (a->ml) {
		/* Disconnect wakes the Pulse thread immediately. Do not drain or
		 * wait for the next monitor fragment: an idle sink can delay the
		 * first pa_simple_read by about 2 seconds. */
		pa_threaded_mainloop_lock(a->ml);
		a->cb = NULL;
		close_pulse_locked(a);
		pa_threaded_mainloop_unlock(a->ml);
		pa_threaded_mainloop_stop(a->ml);
		pa_threaded_mainloop_free(a->ml);
		a->ml = NULL;
	}
	a->user = NULL;
	a->mono_n = 0;
	a->rem_n = 0;
}

int bc_audio_play_pcm(bc_audio *a, const uint8_t *pcm, int len)
{
	int16_t mono[BC_FRAME * 4];
	int samples;
	int i;

	if (!a || !a->running || !a->mic_on || !pcm || len < 2 || (len & 1))
		return -1;
	samples = len / 2;
	if (samples > BC_FRAME * 4)
		samples = BC_FRAME * 4;
	for (i = 0; i < samples; i++)
		memcpy(&mono[i], pcm + i * 2, 2);

	pthread_mutex_lock(&a->ring_mu);
	ring_push(a, mono, samples);
	pthread_mutex_unlock(&a->ring_mu);
	return 0;
}

int bc_audio_output_rms(const bc_audio *a)
{
	return a ? a->out_rms : 0;
}

bool bc_audio_mic_active(const bc_audio *a)
{
	return a && a->mic_on;
}

void bc_audio_set_mic_active(bc_audio *a, bool on)
{
	if (!a)
		return;
	pthread_mutex_lock(&a->ring_mu);
	a->mic_on = on ? 1 : 0;
	if (!on) {
		a->ring_n = 0;
		a->ring_r = 0;
		a->mic_playing = 0;
		a->last_sample = 0;
	} else {
		/* Fresh mic-on always primes, so a delayed start cannot play a
		 * partial burst and then stall. */
		a->mic_playing = 0;
	}
	pthread_mutex_unlock(&a->ring_mu);
	if (on || !a->ml || !a->play)
		return;
	/* Drop audio already handed to PulseAudio so mic-off is silent promptly.
	 * Lock order matches the write callback: mainloop, then ring mutex. */
	pa_threaded_mainloop_lock(a->ml);
	if (a->play && pa_stream_get_state(a->play) == PA_STREAM_READY) {
		pa_operation *op = pa_stream_flush(a->play, NULL, NULL);
		if (op)
			pa_operation_unref(op);
	}
	pa_threaded_mainloop_unlock(a->ml);
}

bool bc_audio_available(const bc_audio *a)
{
	return a && a->available;
}
