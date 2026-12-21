#include "media/stream.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/platform.h"
#include "net/http.h"

#define MAX_CHUNKS 8
#define RETRIES 3
#define STALL_MS 3000 /* no byte for this long: continue the chunk on a new connection */

struct chunk {
	int64_t start;
	http_req *req; /* NULL: free slot */
	const struct http_result *result; /* validated on first use */
	int tries;
};

struct media_stream {
	char url[1024], storage[1024];
	int64_t chunk_size;
	int ahead;
	int64_t pos, size;
	struct chunk chunks[MAX_CHUNKS];
	struct chunk *current;
	int64_t window, next_report;
	int resolved;
	atomic_int interrupted;
	atomic_uint buffered;
	char error[96];
};

media_stream *stream_open(const char *url, size_t chunk_size, int ahead)
{
	media_stream *s = calloc(1, sizeof *s);
	if (!s)
		return NULL;
	snprintf(s->url, sizeof s->url, "%s", url);
	s->chunk_size = chunk_size && chunk_size <= INT_MAX / MAX_CHUNKS ? (int64_t)chunk_size : 256 * 1024;
	s->size = -1;
	atomic_init(&s->interrupted, 0);
	atomic_init(&s->buffered, 0);
	stream_set_ahead(s, ahead);
	return s;
}

void stream_set_ahead(media_stream *s, int ahead)
{
	s->ahead = ahead < 0 ? 0 : ahead > MAX_CHUNKS - 2 ? MAX_CHUNKS - 2 : ahead;
	s->current = NULL;
	s->window = -1;
}

static void drop(struct chunk *c)
{
	if (c->req)
		http_release(c->req);
	memset(c, 0, sizeof *c);
}

void stream_close(media_stream *s)
{
	if (!s)
		return;
	for (int i = 0; i < MAX_CHUNKS; i++)
		drop(&s->chunks[i]);
	free(s);
}

static struct chunk *find(media_stream *s, int64_t start)
{
	for (int i = 0; i < MAX_CHUNKS; i++)
		if (s->chunks[i].req && s->chunks[i].start == start)
			return &s->chunks[i];
	return NULL;
}

static void request(media_stream *s, struct chunk *c, int64_t start, int tries)
{
	struct http_opts o;
	http_opts_default(&o);
	o.range_start = start;
	o.range_end = start + s->chunk_size - 1;
	if (s->size >= 0 && o.range_end >= s->size)
		o.range_end = s->size - 1;
	o.max_body = (size_t)s->chunk_size;
	o.timeout_ms = 45000;
	o.priority = 5;
	/* Playback needs the chunks in order, so one stuck response holds up everything behind it. */
	o.stall_ms = STALL_MS;
	c->start = start;
	c->tries = tries;
	/* A storage node can go away mid-video. Ask the original URL for a new redirect on the last try. */
	c->req = http_get(s->storage[0] && tries < RETRIES - 1 ? s->storage : s->url, &o);
}

static struct chunk *ensure_chunk(media_stream *s, int64_t start)
{
	struct chunk *c = find(s, start);
	if (c)
		return c;
	for (int i = 0; i < MAX_CHUNKS; i++)
		if (!s->chunks[i].req) {
			request(s, &s->chunks[i], start, 0);
			return &s->chunks[i];
		}
	return NULL;
}

/* Only run when entering a new chunk. A demuxer can step back a chunk without discarding the
 * forward window (e.g. interleaved tracks or an MP4 header next to a chunk boundary). */
static void schedule(media_stream *s, int64_t base)
{
	if (s->window < 0 || base != s->window - s->chunk_size)
		s->window = base;
	int want = s->resolved ? s->ahead : 0;
	for (int i = 0; i < MAX_CHUNKS; i++) {
		struct chunk *c = &s->chunks[i];
		if (c->req && (c->start < s->window - s->chunk_size ||
			      c->start - s->window > s->chunk_size * want))
			drop(c);
	}
	s->current = ensure_chunk(s, base);
	for (int k = 0; k <= want; k++) {
		int64_t start = s->window + k * s->chunk_size;
		if (s->size >= 0 && start >= s->size)
			break;
		ensure_chunk(s, start);
	}
	s->next_report = 0;
}

static int valid_range(const media_stream *s, const struct chunk *c, const struct http_result *r)
{
	if (r->status == 200)
		return c->start == 0 && (s->size < 0 || (uint64_t)s->size == r->body_len);
	if (r->status != 206 || r->range_start != c->start || r->range_end < c->start ||
		!r->body_len || r->body_len > (size_t)s->chunk_size ||
		r->range_end - c->start != (int64_t)r->body_len - 1)
		return 0;
	if (s->size >= 0 && r->total_size >= 0 && s->size != r->total_size)
		return 0;
	int64_t size = r->total_size < 0 ? s->size : r->total_size;
	int64_t expected = size >= 0 && size - c->start < s->chunk_size ? size - c->start : s->chunk_size;
	return (int64_t)r->body_len == expected;
}

static void report_buffered(media_stream *s, int64_t base)
{
	int64_t end = base;
	for (int i = 0; i <= s->ahead + 1; i++) {
		struct chunk *c = find(s, end);
		if (!c || http_state(c->req) != HTTP_DONE)
			break;
		const struct http_result *r = http_result(c->req);
		if (!valid_range(s, c, r))
			break;
		end += (int64_t)r->body_len;
		if (r->body_len < (size_t)s->chunk_size)
			break;
	}
	atomic_store_explicit(&s->buffered, end > s->pos ? (uint32_t)(end - s->pos) : 0, memory_order_relaxed);
	s->next_report = s->pos + s->chunk_size / 8;
}

int stream_try_read(media_stream *s, uint8_t *buf, size_t n)
{
	if (atomic_load_explicit(&s->interrupted, memory_order_acquire))
		return -1;
	if (!n || (s->size >= 0 && s->pos >= s->size)) {
		atomic_store_explicit(&s->buffered, 0, memory_order_relaxed);
		return 0;
	}
	struct chunk *c = s->current;
	if (!c || s->pos < c->start || s->pos - c->start >= s->chunk_size) {
		schedule(s, s->pos - s->pos % s->chunk_size);
		c = s->current;
	}
	if (!c)
		return -1;
	if (!c->result) {
		enum http_state st = http_state(c->req);
		const struct http_result *r = http_result(c->req);
		if (st == HTTP_PENDING) {
			atomic_store_explicit(&s->buffered, 0, memory_order_relaxed);
			return STREAM_AGAIN;
		}
		if (st == HTTP_DONE && r->status == 416 && r->total_size >= 0 && s->size < 0 &&
			c->start >= r->total_size) {
			s->size = r->total_size;
			atomic_store_explicit(&s->buffered, 0, memory_order_relaxed);
			return 0;
		}
		if (st == HTTP_FAILED || !valid_range(s, c, r)) {
			if (c->tries + 1 < RETRIES) {
				http_release(c->req);
				request(s, c, c->start, c->tries + 1);
				return STREAM_AGAIN;
			}
			snprintf(s->error, sizeof s->error, "%s (HTTP %d)",
				st == HTTP_FAILED ? http_strerror(r->error) : "invalid download range", r->status);
			return -1;
		}
		c->result = r;
		if (r->total_size >= 0 && r->status == 206)
			s->size = r->total_size;
		else if (r->status == 200)
			s->size = (int64_t)r->body_len;
		if (!s->resolved || c->tries == RETRIES - 1) {
			s->resolved = 1;
			snprintf(s->storage, sizeof s->storage, "%s", r->final_url);
			schedule(s, c->start);
		}
	}
	const struct http_result *r = c->result;
	size_t off = (size_t)(s->pos - c->start);
	if (off >= r->body_len)
		return 0;
	size_t take = r->body_len - off < n ? r->body_len - off : n;
	memcpy(buf, r->body + off, take);
	s->pos += (int64_t)take;
	if (s->pos >= s->next_report)
		report_buffered(s, c->start);
	return (int)take;
}

int stream_read(media_stream *s, uint8_t *buf, size_t n)
{
	int got;
	while ((got = stream_try_read(s, buf, n)) == STREAM_AGAIN)
		usleep(5000);
	return got;
}

int stream_seek(media_stream *s, int64_t pos)
{
	/* Room for the last Range and its read-ahead, even with an unknown entity size. */
	if (pos < 0 || pos > INT64_MAX - MAX_CHUNKS * s->chunk_size)
		return -1;
	if (s->size >= 0 && pos > s->size)
		pos = s->size;
	if (pos != s->pos) {
		s->pos = pos;
		s->next_report = 0;
	}
	return 0;
}

int64_t stream_tell(const media_stream *s)
{
	return s->pos;
}

int64_t stream_size(const media_stream *s)
{
	return s->size;
}

void stream_interrupt(media_stream *s)
{
	atomic_store_explicit(&s->interrupted, 1, memory_order_release);
}

void stream_resume(media_stream *s)
{
	s->error[0] = '\0';
	atomic_store_explicit(&s->interrupted, 0, memory_order_release);
}

uint32_t stream_buffered(const media_stream *s)
{
	return atomic_load_explicit(&s->buffered, memory_order_relaxed);
}

const char *stream_error(const media_stream *s)
{
	return s->error;
}
