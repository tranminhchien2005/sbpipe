#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV "/dev/sbpipe0"
enum { WRITERS = 4, READERS = 4, SECONDS = 60 };
struct record { uint32_t words[16]; };
_Static_assert(sizeof(struct record) == 64, "expected 64-byte record");
static pthread_barrier_t gate;
static double started;

#define REQUIRE(c) do { \
	if (!(c)) { \
		int e_ = errno; \
		fprintf(stderr, "FAIL T14 at line %d: %s (errno=%d %s)\n", \
			__LINE__, #c, e_, strerror(e_)); \
		exit(1); \
	} \
} while (0)

struct producer {
	int fd;
	unsigned int id;
	atomic_uint issued;
	unsigned int sent;
	pthread_mutex_t lock;
	unsigned char *seen;
	size_t bytes;
	unsigned int unique;
};

struct consumer {
	int fd;
	uint64_t received;
};

static struct producer writers[WRITERS];
static struct consumer readers[READERS];

static double now(void)
{
	struct timespec ts;
	REQUIRE(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
	return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void sync_start(void)
{
	int ret = pthread_barrier_wait(&gate);
	REQUIRE(ret == 0 || ret == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void encode(struct record *r, uint32_t key)
{
	r->words[0] = key;
	for (uint32_t i = 1; i < 16; ++i) {
		uint32_t x = key ^ (i * 0x9e3779b9U);
		x ^= x >> 16;
		x *= 0x7feb352dU;
		x ^= x >> 15;
		x *= 0x846ca68bU;
		r->words[i] = x ^ (x >> 16);
	}
}

static void *produce(void *arg)
{
	struct producer *w = arg;
	struct record r;
	sync_start();
	double deadline = now() + SECONDS;
	do {
		unsigned int seq = w->sent;
		REQUIRE(seq < UINT32_MAX / WRITERS);
		encode(&r, seq * WRITERS + w->id);
		atomic_store(&w->issued, seq + 1);
		ssize_t n = write(w->fd, &r, sizeof(r));
		REQUIRE(n == (ssize_t)sizeof(r));
		w->sent++;
	} while (now() < deadline);
	REQUIRE(close(w->fd) == 0);
	return NULL;
}

static void verify(const struct record *r)
{
	uint32_t key = r->words[0];
	unsigned int id = key % WRITERS, seq = key / WRITERS;
	struct producer *w = &writers[id];
	struct record expected;
	encode(&expected, key);
	if (memcmp(&expected, r, sizeof(expected)) != 0) {
		fprintf(stderr, "FAIL T14: mixed/corrupt record, key=%" PRIu32 "\n", key);
		exit(1);
	}
	REQUIRE(seq < atomic_load(&w->issued));
	size_t byte = seq / 8;
	unsigned char bit = (unsigned char)(1U << (seq % 8));
	REQUIRE(pthread_mutex_lock(&w->lock) == 0);
	if (byte >= w->bytes) {
		size_t size = w->bytes ? w->bytes * 2 : 1024;
		while (size <= byte)
			size *= 2;
		unsigned char *p = realloc(w->seen, size);
		REQUIRE(p != NULL);
		memset(p + w->bytes, 0, size - w->bytes);
		w->seen = p;
		w->bytes = size;
	}
	if (w->seen[byte] & bit) {
		fprintf(stderr, "FAIL T14: duplicate writer=%u seq=%u\n", id, seq);
		exit(1);
	}
	w->seen[byte] |= bit;
	w->unique++;
	REQUIRE(pthread_mutex_unlock(&w->lock) == 0);
}

static void *consume(void *arg)
{
	struct consumer *r = arg;
	struct record rec;
	sync_start();
	for (;;) {
		ssize_t n = read(r->fd, &rec, sizeof(rec));
		if (n == 0) {
			REQUIRE(now() - started >= SECONDS);
			break;
		}
		REQUIRE(n == (ssize_t)sizeof(rec));
		verify(&rec);
		r->received++;
	}
	REQUIRE(close(r->fd) == 0);
	return NULL;
}

int main(void)
{
	pthread_t wt[WRITERS], rt[READERS];
	uint64_t sent = 0, got = 0;
	REQUIRE(sysconf(_SC_NPROCESSORS_ONLN) >= 2);
	REQUIRE(pthread_barrier_init(&gate, NULL, WRITERS + READERS + 1) == 0);
	for (unsigned int i = 0; i < WRITERS; ++i) {
		struct producer *w = &writers[i];
		w->fd = open(DEV, O_WRONLY);
		REQUIRE(w->fd >= 0);
		w->id = i;
		atomic_init(&w->issued, 0);
		REQUIRE(pthread_mutex_init(&w->lock, NULL) == 0);
	}
	for (unsigned int i = 0; i < READERS; ++i) {
		readers[i].fd = open(DEV, O_RDONLY);
		REQUIRE(readers[i].fd >= 0);
		REQUIRE(pthread_create(&rt[i], NULL, consume, &readers[i]) == 0);
	}
	for (unsigned int i = 0; i < WRITERS; ++i)
		REQUIRE(pthread_create(&wt[i], NULL, produce, &writers[i]) == 0);

	printf("RUN T14: %d writers, %d readers, %d s, 64 bytes/record\n",
	       WRITERS, READERS, SECONDS);
	fflush(stdout);
	started = now();
	sync_start();
	for (unsigned int i = 0; i < WRITERS; ++i)
		REQUIRE(pthread_join(wt[i], NULL) == 0);
	for (unsigned int i = 0; i < READERS; ++i)
		REQUIRE(pthread_join(rt[i], NULL) == 0);
	double elapsed = now() - started;
	REQUIRE(elapsed >= SECONDS);
	REQUIRE(pthread_barrier_destroy(&gate) == 0);

	for (unsigned int i = 0; i < WRITERS; ++i) {
		struct producer *w = &writers[i];
		printf("writer[%u] sent=%u unique=%u\n", i, w->sent, w->unique);
		REQUIRE(w->sent > 0);
		for (unsigned int seq = 0; seq < w->sent; ++seq) {
			if (seq / 8 >= w->bytes ||
			    !(w->seen[seq / 8] & (1U << (seq % 8)))) {
				fprintf(stderr, "FAIL T14: missing writer=%u seq=%u\n", i, seq);
				return 1;
			}
		}
		REQUIRE(w->sent == w->unique);
		sent += w->sent;
		free(w->seen);
		REQUIRE(pthread_mutex_destroy(&w->lock) == 0);
	}
	for (unsigned int i = 0; i < READERS; ++i) {
		printf("reader[%u] received=%" PRIu64 "\n", i, readers[i].received);
		REQUIRE(readers[i].received > 0);
		got += readers[i].received;
	}
	REQUIRE(got == sent);
	printf("PASS T14 elapsed=%.3f s sent=%" PRIu64 " received=%" PRIu64
	       " bytes=%" PRIu64 " missing=0 duplicate=0 corrupt=0\n",
	       elapsed, sent, got, got * sizeof(struct record));
	return 0;
}
