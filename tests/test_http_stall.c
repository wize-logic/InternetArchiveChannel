/* Range downloads through net/http.c against a local server that stalls and drops connections
 * part-way through a response, the way archive.org storage nodes sometimes do: a stalled
 * response must continue on a new connection from where it stopped, and the bytes must be right. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/log.h"
#include "core/platform.h"
#include "net/http.h"
#include "net/sock.h"

#define FILE_SIZE (8 << 20)
#define CHUNK (256 * 1024)
#define NCHUNKS 18
#define SERVER_STALL_S 4

enum { NORMAL, STALL_BODY, DROP_BODY, STALL_HEAD, WRONG_RESUME, PACED, TRICKLE, SLOW_LINK };
#define PACED_RATE (400 * 1024)
#define TRICKLE_RATE (10 * 1024)
#define SLOW_RATE (64 * 1024)

static uint8_t *file;
static atomic_int first_seen[FILE_SIZE / CHUNK];

static int fails;
#define CHECK(c)                                                                      \
	do {                                                                          \
		if (!(c)) {                                                           \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
			fails++;                                                      \
		}                                                                     \
	} while (0)

/* What the server does with the first request for chunk k. Later requests are answered properly. */
static int plan(int k)
{
	static const int modes[NCHUNKS] = {NORMAL, STALL_BODY, DROP_BODY, STALL_HEAD, NORMAL,
		STALL_BODY, DROP_BODY, STALL_HEAD, NORMAL, WRONG_RESUME, PACED, PACED, TRICKLE, PACED,
		SLOW_LINK, SLOW_LINK, SLOW_LINK, SLOW_LINK};
	return k < NCHUNKS ? modes[k] : NORMAL;
}

static int send_all(int fd, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	while (n) {
		ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
		if (w <= 0)
			return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

/* Sends at about rate bytes a second. */
static int send_paced(int fd, const uint8_t *p, size_t n, int rate)
{
	enum { PIECE = 2048 };
	while (n) {
		size_t k = n < PIECE ? n : PIECE;
		if (send_all(fd, p, k) != 0)
			return -1;
		p += k;
		n -= k;
		usleep((useconds_t)(k * 1000000u / (unsigned)rate));
	}
	return 0;
}

static void *serve(void *arg)
{
	int fd = (int)(intptr_t)arg;
	char req[4096] = "";
	size_t len = 0;
	while (len < sizeof req - 1 && !strstr(req, "\r\n\r\n")) {
		ssize_t n = recv(fd, req + len, sizeof req - 1 - len, 0);
		if (n <= 0)
			goto out;
		len += (size_t)n;
		req[len] = '\0';
	}
	long long from = 0, to = FILE_SIZE - 1;
	const char *r = strstr(req, "Range: bytes=");
	if (r && sscanf(r, "Range: bytes=%lld-%lld", &from, &to) < 1)
		goto out;
	if (to >= FILE_SIZE)
		to = FILE_SIZE - 1;
	int k = (int)(from / CHUNK);
	int aligned = from % CHUNK == 0;
	int mode = aligned && !atomic_exchange(&first_seen[k], 1) ? plan(k) : NORMAL;
	if (!aligned && plan(k) == WRONG_RESUME)
		from = (long long)k * CHUNK; /* answer a resume with the whole chunk again */
	if (mode == STALL_HEAD) {
		sleep(SERVER_STALL_S);
		goto out;
	}
	char head[256];
	int hn = snprintf(head, sizeof head,
		"HTTP/1.1 206 Partial Content\r\nContent-Length: %lld\r\nContent-Range: bytes %lld-%lld/%d\r\n"
		"Connection: close\r\n\r\n",
		to - from + 1, from, to, FILE_SIZE);
	if (send_all(fd, head, (size_t)hn) != 0)
		goto out;
	size_t body = (size_t)(to - from + 1), cut = body;
	if (plan(k) == SLOW_LINK || mode == PACED) {
		/* SLOW_LINK: every request, first or not; the whole link is slow. */
		send_paced(fd, file + from, body, plan(k) == SLOW_LINK ? SLOW_RATE : PACED_RATE);
		goto out;
	}
	if (mode == TRICKLE) {
		/* Half at once, then a trickle that never stops long enough to look stalled. */
		if (send_all(fd, file + from, body / 2) == 0)
			send_paced(fd, file + from + body / 2, body - body / 2, TRICKLE_RATE);
		goto out;
	}
	if (mode == STALL_BODY || mode == WRONG_RESUME)
		cut = body / 2;
	else if (mode == DROP_BODY)
		cut = body / 3;
	if (send_all(fd, file + from, cut) != 0)
		goto out;
	if (cut < body && mode != DROP_BODY)
		sleep(SERVER_STALL_S);
out:
	close(fd);
	return NULL;
}

static void *listener(void *arg)
{
	int ls = (int)(intptr_t)arg;
	for (;;) {
		int fd = accept(ls, NULL, NULL);
		if (fd < 0)
			continue;
		pthread_t t;
		pthread_create(&t, NULL, serve, (void *)(intptr_t)fd);
		pthread_detach(t);
	}
	return NULL;
}

static http_req *get_chunk(const char *url, int k, int stall_ms)
{
	struct http_opts o;
	http_opts_default(&o);
	o.range_start = (int64_t)k * CHUNK;
	o.range_end = o.range_start + CHUNK - 1;
	o.max_body = CHUNK;
	o.timeout_ms = 20000;
	o.stall_ms = stall_ms;
	return http_get(url, &o);
}

static void check_chunk(http_req *r, int k)
{
	const struct http_result *res = http_result(r);
	CHECK(http_state(r) == HTTP_DONE);
	CHECK(res->status == 206);
	CHECK(res->range_start == (int64_t)k * CHUNK);
	CHECK(res->range_end == (int64_t)k * CHUNK + CHUNK - 1);
	CHECK(res->total_size == FILE_SIZE);
	CHECK(res->body_len == CHUNK && memcmp(res->body, file + (size_t)k * CHUNK, CHUNK) == 0);
	if (http_state(r) != HTTP_DONE)
		printf("  chunk %d: state %d, error %s\n", k, (int)http_state(r), http_strerror(res->error));
}

static void wait_all(http_req **r, int n)
{
	uint64_t t0 = plat_ms();
	for (;;) {
		int pending = 0;
		for (int i = 0; i < n; i++)
			pending += http_state(r[i]) == HTTP_PENDING;
		if (!pending || plat_ms() - t0 > 30000)
			return;
		usleep(5000);
	}
}

int main(void)
{
	log_init(NULL);
	file = malloc(FILE_SIZE);
	for (int i = 0; i < FILE_SIZE; i++)
		file[i] = (uint8_t)(i * 7 + (i >> 9) + (i >> 17));

	int ls = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	socklen_t alen = sizeof a;
	if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 16) != 0 ||
		getsockname(ls, (struct sockaddr *)&a, &alen) != 0) {
		printf("FAIL: no local server\n");
		return 1;
	}
	/* The server runs in its own process, as it would on the network. */
	pid_t server = fork();
	if (server == 0) {
		listener((void *)(intptr_t)ls);
		_exit(0);
	}
	close(ls);
	if (sock_init() != 0 || http_init() != 0) {
		printf("FAIL: http init\n");
		return 1;
	}
	char url[64];
	snprintf(url, sizeof url, "http://127.0.0.1:%u/file.mp4", (unsigned)ntohs(a.sin_port));

	http_req *r[NCHUNKS];
	struct http_stats st;

	/* Chunks 14-17: a link that is slow for every connection is left alone (sharing it four ways
	 * doesn't make each response look slow). */
	uint64_t t0 = plat_ms();
	for (int k = 14; k < 18; k++)
		r[k] = get_chunk(url, k, 500);
	wait_all(&r[14], 4);
	http_get_stats(&st);
	printf("slow link: 4 chunks in %llu ms, %u stalls\n", (unsigned long long)(plat_ms() - t0), st.stalls);
	for (int k = 14; k < 18; k++) {
		check_chunk(r[k], k);
		http_release(r[k]);
	}
	CHECK(st.stalls == 0 && st.resumed == 0);

	/* Chunks 10-13: one response crawls (never quiet for long) beside healthy ones; it goes on
	 * from where it was on a new connection instead of taking ~13 s. */
	t0 = plat_ms();
	for (int k = 10; k < 14; k++)
		r[k] = get_chunk(url, k, 3000);
	wait_all(&r[10], 4);
	uint64_t took = plat_ms() - t0;
	http_get_stats(&st);
	printf("trickle: 4 chunks in %llu ms, %u stalls, %u resumed\n", (unsigned long long)took, st.stalls, st.resumed);
	for (int k = 10; k < 14; k++) {
		check_chunk(r[k], k);
		http_release(r[k]);
	}
	CHECK(took < 5000);
	CHECK(st.stalls == 1 && st.resumed == 1);
	uint32_t stalls0 = st.stalls, resumed0 = st.resumed;

	/* Chunks 0-8: stalls before the head and in the body, and dropped connections, all recover. */
	t0 = plat_ms();
	for (int k = 0; k < 9; k++)
		r[k] = get_chunk(url, k, 500);
	wait_all(r, 9);
	took = plat_ms() - t0;
	for (int k = 0; k < 9; k++)
		check_chunk(r[k], k);
	http_get_stats(&st);
	st.stalls -= stalls0;
	st.resumed -= resumed0;
	printf("9 chunks in %llu ms, %u stalls, %u resumed\n", (unsigned long long)took, st.stalls, st.resumed);
	CHECK(took < (SERVER_STALL_S - 1) * 1000); /* nothing waited out a server stall */
	CHECK(st.stalls == 4);                     /* 2 in the body, 2 before the head */
	CHECK(st.resumed == 4);                    /* 2 stalled bodies, 2 dropped connections */
	for (int k = 0; k < 9; k++)
		http_release(r[k]);

	/* A resume answered with other bytes than the rest: the request fails, nothing is spliced. */
	r[9] = get_chunk(url, 9, 500);
	wait_all(&r[9], 1);
	CHECK(http_state(r[9]) == HTTP_FAILED);
	CHECK(http_result(r[9])->error == HTTP_ERR_PROTOCOL);
	http_release(r[9]);

	http_shutdown();
	kill(server, SIGKILL);
	waitpid(server, NULL, 0);
	if (fails)
		return 1;
	printf("ok\n");
	return 0;
}
