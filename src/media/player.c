#include "media/player.h"

#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>

#include "core/platform.h"
#include "media/mp4idx.h"
#include "media/pcm_ring.h"
#include "media/stream.h"
#include "wl/base/base.h"
#include "wl/platform/platform.h"

#define OUT_RATE 48000
#define RING_FRAMES 131072 /* 2.73 s of PCM */
#define PRIME_FRAMES (OUT_RATE / 4)
#define REBUFFER_FRAMES (OUT_RATE / 2)
/* Read-ahead (ring + compressed audio, compact MP4 only) needed to start, and to resume after a stall. */
#define START_AHEAD_S 2.0
#define REBUFFER_AHEAD_S 6.0
#define READ_BURST 64 /* packets read per pass of the decode loop, at most */
#define VQUEUE 4      /* decoded frames queued ahead of the clock */
#define VQUEUE_MAX 24 /* hard limit, reached only when the read-ahead jams (see the decode loop) */
/* Compressed packets read ahead of their decoder, per stream and in all. Files interleave the
 * streams loosely (Ogg video runs up to ~1 s ahead of its audio, or audio ~0.4 s ahead of its
 * video), so each stream is fed from its own queue rather than in file order. */
#define PKTQ_SIZE 1024
#define PKTQ_BYTES (4u << 20)
#define AUDIO_CHUNK (256 * 1024)
#define VIDEO_CHUNK (512 * 1024)
/* FFmpeg's index costs ~24 bytes a sample and more while it grows. A 2 h file (~820k samples) opens
 * on the Wii; a 3.5 h one (~976k) leaves no heap, so refuse above this. */
#define MAX_INDEX_ENTRIES 900000
/* A typical hour-long MP4 hits this well before FFmpeg's in-memory sample index gets large. */
#define MOOV_COMPACT_BYTES (2u << 20)
#define MOOV_FFMPEG_LIMIT (6u << 20)
#define VIDEO_AHEAD 5
#define MP4_MAX_SAMPLE (8u << 20) /* sanity bound on one sample, bytes */
/* Video decoding for this long with no audio output at all: stop slaving the clock to the audio. */
#define AUDIO_STALL_US 8000000u

/* malloc's bytes in use. Once malloc spills from MEM1 into MEM2, newlib counts the address hole
 * between them (0x81800000..0x90000000) as in use too; take it back out. */
static int heap_used_kb(void)
{
	size_t used = mallinfo().uordblks, hole = 0x90000000u - 0x81800000u;
	if (used >= hole)
		used -= hole;
	return (int)(used / 1024);
}

struct vslot {
	AVFrame *frame;
	double pts;
};

enum output_state { OUT_MUTED, OUT_PRIMING, OUT_RUNNING, OUT_STARVED };

static struct {
	/* shared with the audio callback */
	struct pcm_ring ring;
	atomic_int output, filling, audio_eof;
	atomic_uint played; /* frames played since base_pts */
	atomic_uint rebuffers;
	atomic_uint ahead_ms; /* sound in memory ahead of the clock, for the progress log */

	/* decode thread */
	iac_thread thread;
	int thread_running;
	atomic_int stop, seek_req, seeking;
	double seek_to;
	media_stream *stream; /* UI owns it from before thread creation until after join */
	int want_video, fast_video;

	/* state for the UI */
	atomic_int state, paused, indexing;
	char error[128];

	/* Timeline and video frames: shared under lock. */
	iac_mutex lock;
	double base_pts, duration;
	int audio_clock;
	uint64_t wall_since_us;
	struct vslot vq[VQUEUE_MAX];
	int vhead;
	atomic_int vcount;
	AVFrame *shown;
	struct player_frame shown_info;
	atomic_int behind; /* UI saw late frames: H.264 decoder can skip non-reference frames */
	uint32_t shown_count, skipped, dropped; /* frames displayed, passed over as late, dropped queued */
	int oom_logged;
} g;

/* ---- audio output callback (WiiLibs audio thread; must not block) ------------------------ */

static void fill(void *user, int16_t *stereo, uint32_t frames)
{
	(void)user;
	g.filling = 1;
	uint32_t got = 0;
	if (g.output == OUT_RUNNING && !g.paused && !g.seeking) {
		got = pcm_ring_read(&g.ring, stereo, frames);
		atomic_fetch_add_explicit(&g.played, got, memory_order_relaxed);
		if (got < frames && !g.audio_eof) {
			int running = OUT_RUNNING;
			if (atomic_compare_exchange_strong(&g.output, &running, OUT_STARVED))
				atomic_fetch_add_explicit(&g.rebuffers, 1, memory_order_relaxed);
		}
	}
	if (got < frames)
		memset(stereo + got * 2, 0, (frames - got) * 4);
	g.filling = 0;
}

/* Mute first, then wait for any callback that was already reading the ring. */
static void flush_output(void)
{
	g.output = OUT_MUTED;
	while (g.filling)
		usleep(1000);
	pcm_ring_clear(&g.ring);
	g.played = 0;
	g.audio_eof = 0;
}

/* ---- AVIO over media_stream ------------------------------------------------------------- */

static int io_read(void *opaque, uint8_t *buf, int size)
{
	int n = stream_read(opaque, buf, (size_t)size);
	if (n == 0)
		return AVERROR_EOF;
	return n < 0 ? AVERROR(EIO) : n;
}

static int64_t io_seek(void *opaque, int64_t off, int whence)
{
	media_stream *s = opaque;
	whence &= ~AVSEEK_FORCE;
	if (whence == AVSEEK_SIZE) {
		if (stream_size(s) < 0) {
			uint8_t probe;
			int64_t keep = stream_tell(s);
			if (stream_read(s, &probe, 1) >= 0)
				stream_seek(s, keep);
		}
		return stream_size(s);
	}
	if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
		return -1;
	int64_t base = whence == SEEK_CUR ? stream_tell(s) : whence == SEEK_END ? stream_size(s) : 0;
	if (base < 0 || off < -base || off > INT64_MAX - base || stream_seek(s, base + off) != 0)
		return -1;
	return stream_tell(s);
}

/* ---- video queue ------------------------------------------------------------------------ */

static double clock_locked(void)
{
	if (g.audio_clock)
		return g.base_pts + (double)atomic_load_explicit(&g.played, memory_order_relaxed) / OUT_RATE;
	return g.wall_since_us ? g.base_pts + (double)(wl_platform_time_us() - g.wall_since_us) / 1e6 : g.base_pts;
}

static void vqueue_clear(void)
{
	plat_mutex_lock(&g.lock);
	for (int i = 0; i < g.vcount; i++)
		av_frame_unref(g.vq[(g.vhead + i) % VQUEUE_MAX].frame);
	g.vcount = 0;
	g.vhead = 0;
	plat_mutex_unlock(&g.lock);
}

/* Queues a decoded frame without waiting: the decode loop only decodes while there is room. At
 * VQUEUE_MAX (a jammed read-ahead) the oldest frame is dropped to make room. */
static void vqueue_push(AVFrame *f, double pts)
{
	plat_mutex_lock(&g.lock);
	int count = g.vcount;
	if (count == VQUEUE_MAX) {
		av_frame_unref(g.vq[g.vhead].frame);
		g.vhead = (g.vhead + 1) % VQUEUE_MAX;
		count--;
		g.dropped++;
	}
	struct vslot *slot = &g.vq[(g.vhead + count) % VQUEUE_MAX];
	if (!slot->frame)
		slot->frame = av_frame_alloc();
	if (slot->frame) {
		av_frame_move_ref(slot->frame, f);
		slot->pts = pts;
		count++;
	} else {
		/* Out of memory: skip the frame rather than queue a hole. */
		if (!g.oom_logged++)
			WL_LOG_W("PLAYER", "out of memory queueing a video frame (heap %d KB)", heap_used_kb());
		g.dropped++;
	}
	g.vcount = count;
	plat_mutex_unlock(&g.lock);
}

/* ---- packet queues (decode thread only) -------------------------------------------------- */

struct pktq {
	AVPacket *p[PKTQ_SIZE];
	int head, count;
	size_t bytes;
};

static struct pktq g_aq, g_vpq; /* audio and video packets read ahead */

/* Takes over pkt's data; 0 on success. */
static int pktq_put(struct pktq *q, AVPacket *pkt)
{
	if (q->count == PKTQ_SIZE)
		return -1;
	AVPacket **slot = &q->p[(q->head + q->count) % PKTQ_SIZE];
	if (!*slot)
		*slot = av_packet_alloc();
	if (!*slot)
		return -1;
	av_packet_move_ref(*slot, pkt);
	q->count++;
	q->bytes += (size_t)(*slot)->size;
	return 0;
}

static AVPacket *pktq_peek(struct pktq *q)
{
	return q->count ? q->p[q->head] : NULL;
}

static void pktq_pop(struct pktq *q)
{
	q->bytes -= (size_t)q->p[q->head]->size;
	av_packet_unref(q->p[q->head]);
	q->head = (q->head + 1) % PKTQ_SIZE;
	q->count--;
}

static void pktq_clear(struct pktq *q)
{
	while (q->count)
		pktq_pop(q);
	q->head = 0;
}

static void pktq_free(struct pktq *q)
{
	pktq_clear(q);
	for (int i = 0; i < PKTQ_SIZE; i++)
		av_packet_free(&q->p[i]);
}

/* The read-ahead holds all it may. */
static int pktq_full(void)
{
	return g_aq.bytes + g_vpq.bytes >= PKTQ_BYTES || g_aq.count == PKTQ_SIZE || g_vpq.count == PKTQ_SIZE;
}

/* Playing time the queued packets cover, roughly (first to last timestamp). */
static double pktq_seconds(const struct pktq *q, AVRational tb)
{
	if (q->count < 2)
		return 0;
	const AVPacket *first = q->p[q->head], *last = q->p[(q->head + q->count - 1) % PKTQ_SIZE];
	if (first->pts == AV_NOPTS_VALUE || last->pts == AV_NOPTS_VALUE || last->pts <= first->pts)
		return 0;
	return (double)(last->pts - first->pts) * av_q2d(tb);
}

const struct player_frame *player_video_frame(void)
{
	if (!g.shown)
		return NULL;
	int replaced = 0;
	plat_mutex_lock(&g.lock);
	if (!g.seeking && (g.state == PL_PLAYING || g.state == PL_PAUSED)) {
		double now = clock_locked();
		int count = g.vcount;
		while (count > 0 && g.vq[g.vhead].pts <= now + 0.010) {
			struct vslot *slot = &g.vq[g.vhead];
			g.skipped += replaced;
			av_frame_unref(g.shown);
			av_frame_move_ref(g.shown, slot->frame);
			replaced = 1;
			g.behind = now - slot->pts > 0.1;
			g.vhead = (g.vhead + 1) % VQUEUE_MAX;
			count--;
		}
		g.vcount = count;
	}
	plat_mutex_unlock(&g.lock);
	if (replaced) {
		g.shown_count++;
		for (int i = 0; i < 3; i++) {
			g.shown_info.planes[i] = g.shown->data[i];
			g.shown_info.linesize[i] = g.shown->linesize[i];
		}
		g.shown_info.width = g.shown->width;
		g.shown_info.height = g.shown->height;
		g.shown_info.serial++;
	}
	return g.shown->buf[0] ? &g.shown_info : NULL;
}

/* ---- decode thread ---------------------------------------------------------------------- */

static void set_error(const char *fmt, const char *detail)
{
	snprintf(g.error, sizeof g.error, fmt, detail);
	WL_LOG_W("PLAYER", "%s", g.error);
	g.state = PL_ERROR;
}

static AVCodecContext *open_codec_par(const AVCodecParameters *par, int fast)
{
	const AVCodec *codec = avcodec_find_decoder(par->codec_id);
	if (!codec)
		return NULL;
	AVCodecContext *c = avcodec_alloc_context3(codec);
	if (!c)
		return NULL;
	if (avcodec_parameters_to_context(c, par) < 0) {
		avcodec_free_context(&c);
		return NULL;
	}
	c->thread_count = 1;
	if (fast) {
		c->skip_loop_filter = AVDISCARD_ALL;
		c->flags2 |= AV_CODEC_FLAG2_FAST;
	}
	if (avcodec_open2(c, codec, NULL) < 0)
		avcodec_free_context(&c);
	return c;
}

static AVCodecContext *open_codec(AVStream *st, int fast)
{
	return open_codec_par(st->codecpar, fast);
}

/* A decoder for a track the compact MP4 index found: its avcC / AudioSpecificConfig is all the
 * decoder needs. */
static AVCodecContext *open_mp4_codec(const struct mp4_track_info *t, int fast)
{
	AVCodecParameters *par = avcodec_parameters_alloc();
	if (!par)
		return NULL;
	int audio = t->codec == MP4_CODEC_AAC;
	par->codec_type = audio ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_VIDEO;
	par->codec_id = audio ? AV_CODEC_ID_AAC : AV_CODEC_ID_H264;
	par->extradata = av_mallocz((size_t)t->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
	if (!par->extradata) {
		avcodec_parameters_free(&par);
		return NULL;
	}
	memcpy(par->extradata, t->extradata, (size_t)t->extradata_size);
	par->extradata_size = t->extradata_size;
	if (audio) {
		par->sample_rate = t->sample_rate;
		av_channel_layout_default(&par->ch_layout, t->channels > 0 ? t->channels : 2);
	} else {
		par->width = t->width;
		par->height = t->height;
	}
	AVCodecContext *c = open_codec_par(par, fast);
	avcodec_parameters_free(&par);
	return c;
}

/* ---- compact MP4 index ------------------------------------------------------------------ */

static int mio_read(void *ctx, uint8_t *buf, size_t n)
{
	return stream_read(ctx, buf, n);
}

static int mio_seek(void *ctx, int64_t pos)
{
	return stream_seek(ctx, pos);
}

/* Indexes the file with mp4idx when it is an MP4 whose moov is big (or, with force, any MP4).
 * NULL if it isn't one, leaving the stream at the start; *fatal is set, with the error already
 * reported, when it should have worked but didn't. */
static mp4idx *open_mp4(media_stream *s, int force, int *fatal)
{
	uint8_t probe;
	stream_seek(s, 0);
	if (stream_read(s, &probe, 1) < 0) {
		*fatal = 1;
		if (!g.stop)
			set_error("Couldn't open the file%s.", stream_error(s)[0] ? " (network)" : "");
		return NULL;
	}
	struct mp4_io io = {s, mio_read, mio_seek};
	int64_t off, len;
	if (mp4_find_moov(&io, stream_size(s), &off, &len) != 0 || (!force && len < MOOV_COMPACT_BYTES)) {
		stream_seek(s, 0);
		return NULL;
	}
	WL_LOG_I("PLAYER", "moov (%lld KB), indexing it compactly, heap %d KB", (long long)(len / 1024),
		heap_used_kb());
	g.indexing = 1;
	stream_set_ahead(s, 3);
	char err[128];
	mp4idx *x = mp4idx_open(&io, off, len, err, sizeof err);
	g.indexing = 0;
	if (!x) {
		*fatal = g.stop || force || len >= MOOV_FFMPEG_LIMIT || stream_error(s)[0];
		if (g.stop)
			return NULL;
		WL_LOG_W("PLAYER", "index failed: %s (stream: %s)", err, stream_error(s));
		if (*fatal)
			set_error("%s", err[0] ? err : "Couldn't read the video index.");
		else
			stream_seek(s, 0);
		return NULL;
	}
	if (!force && len < MOOV_FFMPEG_LIMIT && !mp4idx_complete(x)) {
		/* Keep the standard demuxer's track selection and edit handling for these files. */
		mp4idx_close(x);
		stream_seek(s, 0);
		return NULL;
	}
	WL_LOG_I("PLAYER", "indexed: %.0f s, %zu KB, heap %d KB", mp4idx_duration(x), mp4idx_bytes(x) / 1024,
		heap_used_kb());
	return x;
}

/* Keep a partial packet across waits so decoding can continue from the other queued packets. */
static int mp4_read_packet(mp4idx *x, AVPacket *pkt, int *loaded)
{
	if (!pkt->buf) {
		struct mp4_sample m;
		if (!mp4idx_next(x, &m))
			return AVERROR_EOF;
		if (m.size > MP4_MAX_SAMPLE || av_new_packet(pkt, (int)m.size) < 0)
			return AVERROR(ENOMEM);
		if (stream_seek(g.stream, m.pos) != 0)
			return AVERROR(EIO);
		*loaded = 0;
		pkt->stream_index = m.kind;
		pkt->pts = m.pts;
		pkt->dts = m.dts;
		if (m.key)
			pkt->flags |= AV_PKT_FLAG_KEY;
	}
	while (*loaded < pkt->size) {
		int n = stream_try_read(g.stream, pkt->data + *loaded, (size_t)(pkt->size - *loaded));
		if (n == STREAM_AGAIN)
			return AVERROR(EAGAIN);
		if (n <= 0)
			return AVERROR(EIO); /* a short read inside a declared MP4 sample isn't EOF */
		*loaded += n;
	}
	return 0;
}

/* Reads the next packet into its stream's read-ahead queue (or drops it, for a stream not being
 * played). <0 at the end of the file, on an error, or when a stop or seek interrupted the read. */
static int read_packet(mp4idx *midx, AVFormatContext *fmt, AVPacket *pkt, int *loaded, int aidx, int vidx)
{
	int rc = midx ? mp4_read_packet(midx, pkt, loaded) : av_read_frame(fmt, pkt);
	if (rc < 0)
		return rc;
	if (pkt->stream_index == aidx)
		rc = pktq_put(&g_aq, pkt);
	else if (pkt->stream_index == vidx)
		rc = pktq_put(&g_vpq, pkt);
	av_packet_unref(pkt);
	return rc < 0 ? AVERROR(ENOMEM) : 0;
}

/* FFmpeg's demuxer over the stream. */
static int open_fmt(AVFormatContext **fmt, AVIOContext **io)
{
	uint8_t *iobuf = av_malloc(32768);
	*io = g.stream && iobuf ? avio_alloc_context(iobuf, 32768, 0, g.stream, io_read, NULL, io_seek) : NULL;
	*fmt = avformat_alloc_context();
	if (!*io || !*fmt) {
		if (!*io)
			av_free(iobuf);
		avformat_free_context(*fmt);
		*fmt = NULL;
		return -1;
	}
	(*fmt)->pb = *io;
	return 0;
}

static void close_fmt(AVFormatContext **fmt, AVIOContext **io)
{
	if (*fmt)
		avformat_close_input(fmt);
	if (*io) {
		av_freep(&(*io)->buffer);
		avio_context_free(io);
	}
}

/* Give the decoder queued packets until it produces a frame or needs more input. At EOF,
 * sending NULL releases delayed frames (notably the last few H.264 pictures). */
static int decode_frame(AVCodecContext *dec, struct pktq *q, AVFrame *frame, int eof)
{
	for (;;) {
		int rc = avcodec_receive_frame(dec, frame);
		if (rc != AVERROR(EAGAIN))
			return rc;
		AVPacket *pkt = pktq_peek(q);
		if (!pkt && !eof)
			return rc;
		rc = avcodec_send_packet(dec, pkt);
		if (rc == AVERROR(EAGAIN))
			return rc;
		if (pkt)
			pktq_pop(q);
		else if (rc < 0)
			return rc;
	}
}

struct pcm_output {
	SwrContext *swr;
	int16_t *buf;
	int capacity, len, offset;
	uint64_t silence; /* a leading edit or a late first audio timestamp */
	int started, drained;
};

static int convert_audio(struct pcm_output *out, const AVFrame *frame)
{
	int count = swr_get_out_samples(out->swr, frame ? frame->nb_samples : 0);
	if (count < 0)
		return -1;
	if (count > out->capacity) {
		int16_t *buf = realloc(out->buf, (size_t)count * 4);
		if (!buf)
			return -1;
		out->buf = buf;
		out->capacity = count;
	}
	uint8_t *dst = (uint8_t *)out->buf;
	out->len = swr_convert(out->swr, &dst, count, frame ? (const uint8_t **)frame->extended_data : NULL,
		frame ? frame->nb_samples : 0);
	out->offset = 0;
	return out->len;
}

static void align_audio(struct pcm_output *out, double offset_seconds)
{
	double frames = offset_seconds * OUT_RATE;
	if (frames < 0)
		out->offset = -frames >= out->len ? out->len : (int)(-frames + 0.5);
	else if (frames < (double)INT64_MAX)
		out->silence = (uint64_t)(frames + 0.5);
	out->started = out->offset < out->len;
}

static int fill_audio(struct pcm_output *out, AVCodecContext *dec, AVFrame *frame, int eof, double start,
	double origin)
{
	static const int16_t silence[512];
	int progress = 0;
	while (!g.stop && !g.seek_req) {
		if (out->silence) {
			uint32_t count = out->silence > 256 ? 256 : (uint32_t)out->silence;
			uint32_t wrote = pcm_ring_write(&g.ring, silence, count);
			out->silence -= wrote;
			if (!wrote)
				break;
			progress = 1;
			continue;
		}
		if (out->offset < out->len) {
			uint32_t n = pcm_ring_write(&g.ring, out->buf + out->offset * 2, (uint32_t)(out->len - out->offset));
			out->offset += (int)n;
			progress |= n > 0;
			if (out->offset < out->len)
				break;
		}
		int rc = decode_frame(dec, &g_aq, frame, eof);
		if (rc == AVERROR_EOF) {
			int count = convert_audio(out, NULL);
			if (count < 0)
				return -1;
			if (!count) {
				out->drained = 1;
				g.audio_eof = 1;
				break;
			}
		} else if (rc == 0) {
			if (convert_audio(out, frame) < 0)
				return -1;
			if (!out->started && out->len > 0) {
				int64_t pts = frame->best_effort_timestamp;
				align_audio(out, pts == AV_NOPTS_VALUE ? 0 : (double)pts * av_q2d(dec->pkt_timebase) - origin - start);
			}
		} else {
			break;
		}
		progress = 1;
	}
	return progress;
}

static void reset_timeline(double to, int audio)
{
	/* The caller has already discarded the old decoded frames. */
	plat_mutex_lock(&g.lock);
	flush_output();
	g.base_pts = to;
	g.audio_clock = audio;
	g.wall_since_us = 0;
	g.behind = 0;
	g.output = audio ? OUT_PRIMING : OUT_MUTED;
	g.seeking = g.seek_req;
	plat_mutex_unlock(&g.lock);
}

static void start_wall_clock(void)
{
	plat_mutex_lock(&g.lock);
	if (g.audio_clock) {
		g.base_pts = clock_locked();
		g.audio_clock = 0;
	}
	if (!g.wall_since_us && !g.paused && !g.seeking)
		g.wall_since_us = wl_platform_time_us();
	plat_mutex_unlock(&g.lock);
}

static void *decode_thread(void *arg)
{
	(void)arg;
	AVFormatContext *fmt = NULL;
	AVIOContext *io = NULL;
	mp4idx *midx = NULL;
	AVCodecContext *adec = NULL, *vdec = NULL;
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	struct pcm_output pcm = {0};
	int aidx = -1, vidx = -1, fatal = 0;
	AVRational atb = {1, 1000}, vtb = {1, 1000};
	double duration = 0, origin = 0;

	if (!pkt || !frame) {
		set_error("%s", "Out of memory.");
		goto done;
	}
	midx = open_mp4(g.stream, 0, &fatal);
	if (fatal)
		goto done;
	if (!midx) {
		stream_set_ahead(g.stream, g.want_video ? 3 : 2);
		if (open_fmt(&fmt, &io) < 0) {
			set_error("%s", "Out of memory.");
			goto done;
		}
		if (avformat_open_input(&fmt, NULL, NULL, NULL) < 0 || avformat_find_stream_info(fmt, NULL) < 0) {
			if (stream_error(g.stream)[0])
				WL_LOG_W("PLAYER", "stream: %s", stream_error(g.stream));
			WL_LOG_W("PLAYER", "open failed, heap %d KB", heap_used_kb());
			set_error("Couldn't open the file%s.", stream_error(g.stream)[0] ? " (network)" : "");
			goto done;
		}
		int64_t index_entries = 0;
		for (unsigned i = 0; i < fmt->nb_streams; i++)
			index_entries += avformat_index_get_entries_count(fmt->streams[i]);
		WL_LOG_I("PLAYER", "opened: %lld index entries, heap %d KB", (long long)index_entries, heap_used_kb());
		if (index_entries > MAX_INDEX_ENTRIES) {
			/* More than FFmpeg's index fits: start over with the compact one, if this is an MP4. */
			close_fmt(&fmt, &io);
			midx = open_mp4(g.stream, 1, &fatal);
			if (!midx) {
				if (!fatal)
					set_error("%s", "Too long for the Wii's memory.");
				goto done;
			}
		}
	}
	if (midx) {
		const struct mp4_track_info *vi = g.want_video ? mp4idx_track(midx, MP4_VIDEO) : NULL;
		const struct mp4_track_info *ai = mp4idx_track(midx, MP4_AUDIO);
		mp4idx_enable(midx, MP4_VIDEO, vi != NULL);
		mp4idx_enable(midx, MP4_AUDIO, ai != NULL);
		if (ai) {
			aidx = MP4_AUDIO;
			atb = (AVRational){1, (int)ai->timescale};
			adec = open_mp4_codec(ai, 0);
		}
		if (vi) {
			vidx = MP4_VIDEO;
			vtb = (AVRational){1, (int)vi->timescale};
			vdec = open_mp4_codec(vi, g.fast_video);
		}
		duration = mp4idx_duration(midx);
	} else {
		aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
		if (g.want_video)
			vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
		if (aidx >= 0) {
			adec = open_codec(fmt->streams[aidx], 0);
			atb = fmt->streams[aidx]->time_base;
		}
		if (vidx >= 0) {
			vdec = open_codec(fmt->streams[vidx], g.fast_video);
			vtb = fmt->streams[vidx]->time_base;
		}
		duration = fmt->duration > 0 ? (double)fmt->duration / AV_TIME_BASE : 0;
		if (fmt->start_time != AV_NOPTS_VALUE)
			origin = (double)fmt->start_time / AV_TIME_BASE;
	}
	if (!adec && !vdec) {
		set_error("%s", "No playable audio or video in this file.");
		goto done;
	}
	if (vdec)
		vdec->pkt_timebase = vtb;
	if (adec) {
		adec->pkt_timebase = atb;
		AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
		if (swr_alloc_set_opts2(&pcm.swr, &stereo, AV_SAMPLE_FMT_S16, OUT_RATE, &adec->ch_layout, adec->sample_fmt,
			    adec->sample_rate, 0, NULL) < 0 ||
			swr_init(pcm.swr) < 0) {
			set_error("%s", "Audio format not supported.");
			goto done;
		}
	}
	stream_set_ahead(g.stream, g.want_video ? VIDEO_AHEAD : 2);
	WL_LOG_I("PLAYER", "%s%s%s, %.0f s", adec ? adec->codec->name : "", adec && vdec ? " + " : "",
		vdec ? vdec->codec->name : "", duration);
	reset_timeline(0, adec != NULL);
	plat_mutex_lock(&g.lock);
	g.duration = duration;
	g.state = PL_PLAYING;
	plat_mutex_unlock(&g.lock);

	int read_eof = 0, video_eof = 0, loaded = 0, audio = adec != NULL;
	uint64_t first_video_us = 0;
	double start = 0;
	while (!g.stop) {
		if (g.seek_req) {
			plat_mutex_lock(&g.lock);
			if (g.stop) {
				plat_mutex_unlock(&g.lock);
				break;
			}
			double to = g.seek_to;
			g.seek_req = 0;
			stream_resume(g.stream);
			plat_mutex_unlock(&g.lock);

			if (midx) {
				mp4idx_enable(midx, MP4_AUDIO, adec != NULL);
				mp4idx_seek(midx, to);
			} else {
				io->eof_reached = 0;
				io->error = 0;
				if (av_seek_frame(fmt, -1, (int64_t)((to + origin) * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD) < 0) {
					if (g.stop || g.seek_req)
						continue;
					if (stream_error(g.stream)[0]) {
						set_error("Couldn't seek: %s.", stream_error(g.stream));
						break;
					}
					WL_LOG_W("PLAYER", "seek to %.1f s failed", to);
					plat_mutex_lock(&g.lock);
					g.seeking = g.seek_req;
					plat_mutex_unlock(&g.lock);
					continue;
				}
			}
			if (adec) {
				avcodec_flush_buffers(adec);
				swr_close(pcm.swr);
				if (swr_init(pcm.swr) < 0) {
					set_error("%s", "Couldn't reset the audio after seeking.");
					break;
				}
			}
			if (vdec)
				avcodec_flush_buffers(vdec);
			av_packet_unref(pkt);
			pktq_clear(&g_aq);
			pktq_clear(&g_vpq);
			vqueue_clear();
			pcm.len = pcm.offset = pcm.started = pcm.drained = 0;
			pcm.silence = 0;
			audio = adec != NULL;
			read_eof = video_eof = 0;
			first_video_us = 0;
			start = to;
			reset_timeline(start, audio);
		}
		if (g.seek_req)
			continue;

		/* Decode what's in memory before asking for more data. The audio clock keeps going
		 * during a slow Range response; compact MP4 can keep decoding both queues meanwhile. */
		int progress = 0;
		if (audio && !pcm.drained) {
			progress = fill_audio(&pcm, adec, frame, read_eof, start, origin);
			if (progress < 0) {
				set_error("%s", "Couldn't convert decoded audio.");
				break;
			}
		}

		/* Read before decoding video, and more than one packet: a pass that decodes a video frame
		 * takes 20-30 ms on the Wii, while 30 fps video with AAC audio needs ~77 packets a second.
		 * At one packet a pass the reads fell behind, the audio ring ran dry every few seconds and
		 * playback stopped to rebuffer (hardware, 93 min 712x480 H.264). Compact MP4 reads never
		 * wait, so they run ahead until the packet queues are full: that is the read-ahead
		 * buffer, tens of seconds of SD video. FFmpeg's reads can wait on the network, so that path
		 * reads only what the decoders need. */
		int read_failed = 0, read_some = 0;
		for (int n = 0; !read_eof && n < READ_BURST && !pktq_full(); n++) {
			int want = audio && !pcm.drained && pcm.offset == pcm.len && !pcm.silence && !g_aq.count;
			if (!midx && !want && !(vdec && g_vpq.count < 2))
				break;
			int rc = read_packet(midx, fmt, pkt, &loaded, audio ? aidx : -1, vdec ? vidx : -1);
			if (g.stop || g.seek_req)
				break;
			const char *err = stream_error(g.stream);
			if (err[0] || (rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_EOF)) {
				set_error("Playback stopped: %s.", err[0] ? err : rc == AVERROR(ENOMEM) ? "out of memory" : "couldn't read media");
				read_failed = 1;
				break;
			}
			if (rc == AVERROR(EAGAIN))
				break;
			if (rc == AVERROR_EOF)
				read_eof = 1;
			read_some = progress = 1;
		}
		if (read_failed)
			break;
		if (g.stop || g.seek_req)
			continue;
		if (read_some && audio && !pcm.drained) {
			int rc = fill_audio(&pcm, adec, frame, read_eof, start, origin);
			if (rc < 0) {
				set_error("%s", "Couldn't convert decoded audio.");
				break;
			}
			progress |= rc;
		}

		uint32_t available = pcm_ring_count(&g.ring);
		int need_audio = audio && !pcm.drained && pcm.offset == pcm.len && !pcm.silence && !g_aq.count;
		int output = g.output;
		uint32_t resume_frames = output == OUT_STARVED ? REBUFFER_FRAMES : PRIME_FRAMES;
		int jammed = need_audio && available < resume_frames && pktq_full();
		/* Seconds of sound in memory: the ring plus the compressed audio read ahead. */
		double ahead = (double)available / OUT_RATE + (audio ? pktq_seconds(&g_aq, atb) : 0);
		atomic_store_explicit(&g.ahead_ms, (uint32_t)(ahead * 1000), memory_order_relaxed);
		if (vdec && !video_eof && (g.vcount < VQUEUE || jammed)) {
			if (vdec->codec_id == AV_CODEC_ID_H264)
				vdec->skip_frame = g.behind ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
			int rc = decode_frame(vdec, &g_vpq, frame, read_eof);
			if (rc == 0) {
				int64_t p = frame->best_effort_timestamp;
				double pts = p == AV_NOPTS_VALUE ? start : (double)p * av_q2d(vtb) - origin;
				/* Decode the references before a seek target, but don't queue the preroll. */
				if (pts >= start - 0.05)
					vqueue_push(frame, pts);
				if (!first_video_us)
					first_video_us = wl_platform_time_us();
				progress = 1;
			} else if (rc == AVERROR_EOF) {
				video_eof = 1;
			}
		}

		/* Let the queue recover before consuming PCM again, even on short reads at EOF. After a
		 * stall, wait for several seconds of read-ahead too, so a link slower than the video
		 * gives a few clear pauses rather than a stutter every second or two. */
		double want_ahead = output == OUT_STARVED ? REBUFFER_AHEAD_S : START_AHEAD_S;
		if ((output == OUT_PRIMING || output == OUT_STARVED) && available &&
			(available >= resume_frames || pcm.drained) &&
			(!midx || ahead >= want_ahead || read_eof || pktq_full()) &&
			(!vdec || g.vcount || video_eof || pktq_full()))
			g.output = OUT_RUNNING;

		if (audio && !pcm.started && first_video_us && wl_platform_time_us() - first_video_us > AUDIO_STALL_US) {
			WL_LOG_W("PLAYER", "no audio decoded, using the video clock");
			audio = 0;
			pktq_clear(&g_aq);
			if (midx)
				mp4idx_enable(midx, MP4_AUDIO, 0);
		}
		if ((!audio || pcm.drained) && !available && (g.vcount || video_eof)) {
			/* A shorter audio track must not freeze the last frames of the picture. */
			g.output = OUT_MUTED;
			start_wall_clock();
		}
		if (read_eof && (!audio || (pcm.drained && !available)) && (!vdec || (video_eof && !g.vcount))) {
			plat_mutex_lock(&g.lock);
			if (!g.seek_req) {
				g.base_pts = duration > 0 ? duration : clock_locked();
				g.audio_clock = 0;
				g.wall_since_us = 0;
				g.state = PL_ENDED;
				WL_LOG_I("PLAYER", "finished playback at %.1f s", g.base_pts);
			}
			plat_mutex_unlock(&g.lock);
			if (!g.seek_req)
				break;
		}
		if (!progress)
			usleep(2000);
	}

 done:
	g.output = OUT_MUTED;
	pktq_free(&g_aq);
	pktq_free(&g_vpq);
	free(pcm.buf);
	swr_free(&pcm.swr);
	avcodec_free_context(&adec);
	avcodec_free_context(&vdec);
	close_fmt(&fmt, &io);
	mp4idx_close(midx);
	av_frame_free(&frame);
	av_packet_free(&pkt);
	vqueue_clear();
	return NULL;
}

/* ---- control (UI thread) ---------------------------------------------------------------- */

int player_init(void)
{
	av_log_set_level(AV_LOG_ERROR);
	plat_mutex_init(&g.lock);
	g.ring.capacity = RING_FRAMES;
	g.ring.buf = memalign(32, RING_FRAMES * 4);
	g.shown = av_frame_alloc();
	if (!g.ring.buf || !g.shown)
		return -1;
	if (wl_platform_audio_start(OUT_RATE, 256, fill, NULL) != WL_OK) {
		WL_LOG_W("PLAYER", "audio output failed to start");
		return -1;
	}
	return 0;
}

void player_stop(void)
{
	if (g.thread_running) {
		plat_mutex_lock(&g.lock);
		g.stop = 1;
		stream_interrupt(g.stream);
		plat_mutex_unlock(&g.lock);
		plat_thread_join(g.thread);
		g.thread_running = 0;
	}
	stream_close(g.stream);
	g.stream = NULL;
	flush_output();
	if (g.shown)
		av_frame_unref(g.shown);
	g.state = PL_IDLE;
	g.stop = 0;
	g.seek_req = 0;
	g.seeking = 0;
	g.paused = 0;
	g.indexing = 0;
	g.audio_clock = 0;
	g.wall_since_us = 0;
	g.base_pts = 0;
	g.duration = 0;
}

void player_shutdown(void)
{
	player_stop();
	wl_platform_audio_stop();
	av_frame_free(&g.shown);
	for (int i = 0; i < VQUEUE_MAX; i++)
		av_frame_free(&g.vq[i].frame);
	free(g.ring.buf);
	plat_mutex_destroy(&g.lock);
}

int player_open(const char *url, int want_video, int fast_video)
{
	player_stop();
	g.stream = stream_open(url, want_video ? VIDEO_CHUNK : AUDIO_CHUNK, 0);
	if (!g.stream || !g.ring.buf || !g.shown) {
		stream_close(g.stream);
		g.stream = NULL;
		set_error("%s", "Out of memory.");
		return -1;
	}
	g.want_video = want_video;
	g.fast_video = fast_video;
	g.error[0] = '\0';
	g.behind = 0;
	g.rebuffers = 0;
	g.ahead_ms = 0;
	g.shown_count = g.skipped = g.dropped = 0;
	g.state = PL_LOADING;
	/* Big stack: FFmpeg's decoders keep sizeable locals. Video decoding takes most of the CPU, so
	 * it runs below the UI (main) thread, which only needs a slice of each frame: above it, the UI
	 * waited on every frame decode, fell to ~15 fps on SD H.264 and skipped half the frames it
	 * should have shown. Audio alone is cheap and stays above the UI, safe from busy screens. */
	if (plat_thread_create(&g.thread, decode_thread, NULL, 256 * 1024, want_video ? 60 : 70) != 0) {
		stream_close(g.stream);
		g.stream = NULL;
		set_error("%s", "Couldn't start the player.");
		return -1;
	}
	g.thread_running = 1;
	return 0;
}

void player_pause(int paused)
{
	plat_mutex_lock(&g.lock);
	if (g.state == PL_PLAYING || g.state == PL_PAUSED) {
		if (paused && g.wall_since_us) {
			g.base_pts = clock_locked();
			g.wall_since_us = 0;
		}
		g.paused = paused != 0;
		g.state = paused ? PL_PAUSED : PL_PLAYING;
	}
	plat_mutex_unlock(&g.lock);
}

void player_seek(double seconds)
{
	if (!isfinite(seconds))
		return;
	plat_mutex_lock(&g.lock);
	if (g.stream && (g.state == PL_PLAYING || g.state == PL_PAUSED)) {
		if (g.duration > 0 && seconds > g.duration - 1)
			seconds = g.duration - 1;
		g.seek_to = seconds < 0 ? 0 : seconds;
		g.seeking = 1;
		g.seek_req = 1;
		stream_interrupt(g.stream);
	}
	plat_mutex_unlock(&g.lock);
}

enum player_state player_get_state(void)
{
	return (enum player_state)g.state;
}

double player_position(void)
{
	plat_mutex_lock(&g.lock);
	double p = g.seeking ? g.seek_to : clock_locked();
	double dur = g.duration;
	plat_mutex_unlock(&g.lock);
	return dur > 0 && p > dur ? dur : p;
}

double player_duration(void)
{
	plat_mutex_lock(&g.lock);
	double dur = g.duration;
	plat_mutex_unlock(&g.lock);
	return dur;
}

int player_heap_used_kb(void)
{
	return heap_used_kb();
}

float player_buffer_level(void)
{
	if (!g.stream)
		return 0;
	int64_t target = (g.want_video ? VIDEO_CHUNK : AUDIO_CHUNK) * 2;
	float lvl = (float)stream_buffered(g.stream) / (float)target;
	return lvl > 1 ? 1 : lvl;
}

int player_buffering(void)
{
	int output = g.output;
	return g.state == PL_PLAYING && (g.seeking || output == OUT_PRIMING || output == OUT_STARVED);
}

double player_ahead_seconds(void)
{
	return g.stream ? atomic_load_explicit(&g.ahead_ms, memory_order_relaxed) / 1000.0 : 0;
}

uint32_t player_rebuffers(void)
{
	return atomic_load_explicit(&g.rebuffers, memory_order_relaxed);
}

const char *player_error(void)
{
	return g.error;
}

const char *player_status(void)
{
	return g.indexing ? "Reading the video index..." : "";
}

void player_video_stats(uint32_t *shown, uint32_t *skipped, uint32_t *dropped)
{
	plat_mutex_lock(&g.lock);
	*shown = g.shown_count;
	*skipped = g.skipped;
	*dropped = g.dropped;
	plat_mutex_unlock(&g.lock);
}
