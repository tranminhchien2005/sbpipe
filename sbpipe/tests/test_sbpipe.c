#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define MAX_CAP 4096
static size_t cap;
static const char *id;
static unsigned char src[MAX_CAP + 128], dst[MAX_CAP + 128];

#define CHECK(expr) do { \
	if (!(expr)) { \
		int e_ = errno; \
		fprintf(stderr, "FAIL %s line %d: %s (errno=%d, %s)\n", \
			id, __LINE__, #expr, e_, strerror(e_)); \
		exit(1); \
	} \
} while (0)
#define EXPECT_ERR(expr, code) do { \
	errno = 0; \
	CHECK((expr) == -1 && errno == (code)); \
} while (0)

static int open_dev(const char *path, int flags)
{
	int fd = open(path, flags | O_CLOEXEC);
	CHECK(fd >= 0);
	return fd;
}

static void put(int fd, const void *buf, size_t n)
{
	CHECK(write(fd, buf, n) == (ssize_t)n);
}

static void take(int fd, const void *expected, size_t n)
{
	CHECK(n <= sizeof(dst));
	CHECK(read(fd, dst, n) == (ssize_t)n);
	CHECK(memcmp(dst, expected, n) == 0);
}

static void test_stream(void)
{
	int fd = open_dev(DEV0, O_RDWR);
	EXPECT_ERR(lseek(fd, 0, SEEK_SET), ESPIPE);
	EXPECT_ERR(lseek(fd, 1, SEEK_CUR), ESPIPE);
	CHECK(read(fd, dst, 0) == 0);
	put(fd, src, cap);
	CHECK(write(fd, src, 0) == 0);
	take(fd, src, cap);
	CHECK(close(fd) == 0);
}

static void test_fifo(void)
{
	int fd = open_dev(DEV0, O_RDWR | O_NONBLOCK);
	size_t cut = cap - 13;

	CHECK(write(fd, src, cap + 71) == (ssize_t)cap);
	take(fd, src, cut);
	put(fd, src + 3, cut);
	CHECK(read(fd, dst, cap + 50) == (ssize_t)cap);
	CHECK(memcmp(dst, src + cut, 13) == 0);
	CHECK(memcmp(dst + 13, src + 3, cut) == 0);
	EXPECT_ERR(read(fd, dst, 1), EAGAIN);
	CHECK(close(fd) == 0);
}

static void test_eof(void)
{
	int r = open_dev(DEV0, O_RDONLY | O_NONBLOCK);
	CHECK(read(r, dst, 1) == 0);
	int w = open_dev(DEV0, O_WRONLY);
	EXPECT_ERR(read(r, dst, 1), EAGAIN);
	put(w, "A\0B", 3);
	CHECK(close(w) == 0);
	CHECK(read(r, dst, 32) == 3 && !memcmp(dst, "A\0B", 3));
	CHECK(read(r, dst, 1) == 0);
	CHECK(close(r) == 0);
}

enum action { DO_READ, DO_WRITE, WAIT_IN, WAIT_OUT };
struct job {
	pthread_t thread;
	atomic_int tid;
	atomic_int done;
	enum action op;
	int fd, error;
	size_t len;
	ssize_t result;
	unsigned char data[128];
};

static void *worker(void *arg)
{
	struct job *j = arg;
	struct pollfd p = { .fd = j->fd,
		.events = j->op == WAIT_IN ? POLLIN : POLLOUT };

	atomic_store(&j->tid, (int)syscall(SYS_gettid));
	if (j->op == DO_READ)
		j->result = read(j->fd, j->data, j->len);
	else if (j->op == DO_WRITE)
		j->result = write(j->fd, j->data, j->len);
	else {
		j->result = poll(&p, 1, -1);
		if (j->result == 1)
			j->result = p.revents;
	}
	j->error = errno;
	atomic_store(&j->done, 1);
	return NULL;
}

static void expect_sleep(struct job *j)
{
	int consecutive = 0;

	for (int i = 0; i < 200; ++i) {
		usleep(10000);
		CHECK(!atomic_load(&j->done));
		int tid = atomic_load(&j->tid);
		if (!tid)
			continue;
		char file[96], line[512];
		snprintf(file, sizeof(file), "/proc/self/task/%d/stat", tid);
		FILE *f = fopen(file, "r");
		CHECK(f && fgets(line, sizeof(line), f));
		CHECK(fclose(f) == 0);
		char *end = strrchr(line, ')');
		CHECK(end && end[1] == ' ');
		consecutive = end[2] == 'S' ? consecutive + 1 : 0;
		if (consecutive >= 3)
			return;
	}
	fprintf(stderr, "FAIL %s: syscall did not sleep\n", id);
	exit(1);
}

static void start(struct job *j, int fd, enum action op, size_t n)
{
	CHECK(n <= sizeof(j->data));
	atomic_init(&j->tid, 0);
	atomic_init(&j->done, 0);
	j->op = op;
	j->fd = fd;
	j->len = n;
	memset(j->data, 0xa7, sizeof(j->data));
	CHECK(pthread_create(&j->thread, NULL, worker, j) == 0);
	expect_sleep(j);
}

static void finish(struct job *j, ssize_t expected)
{
	CHECK(pthread_join(j->thread, NULL) == 0);
	if (j->result != expected) {
		fprintf(stderr, "FAIL %s: got %zd, expected %zd, errno=%d (%s)\n",
			id, j->result, expected, j->error, strerror(j->error));
		if (!strcmp(id, "T05") && j->result == -1 && j->error == ETIMEDOUT)
			exit(42);
		exit(1);
	}
}

static void test_read_sleep(void)
{
	int r = open_dev(DEV0, O_RDONLY);
	int w = open_dev(DEV0, O_WRONLY);
	struct job j;
	start(&j, r, DO_READ, 10);
	put(w, "wake", 4);
	finish(&j, 4);
	CHECK(!memcmp(j.data, "wake", 4));
	CHECK(close(w) == 0 && close(r) == 0);
}

static void test_last_writer(void)
{
	int r = open_dev(DEV0, O_RDONLY);
	int a = open_dev(DEV0, O_WRONLY);
	int b = open_dev(DEV0, O_RDWR);
	int copy = dup(b);
	struct job j;
	CHECK(copy >= 0);
	start(&j, r, DO_READ, 1);
	CHECK(close(a) == 0);
	expect_sleep(&j);
	CHECK(close(b) == 0);
	expect_sleep(&j);
	CHECK(close(copy) == 0);
	finish(&j, 0);
	CHECK(close(r) == 0);
}

static void test_write_sleep(void)
{
	int fd = open_dev(DEV0, O_RDWR);
	int nb = open_dev(DEV0, O_WRONLY | O_NONBLOCK);
	struct job j;
	put(fd, src, cap);
	EXPECT_ERR(write(nb, src, 1), EAGAIN);
	EXPECT_ERR(write(nb, src, 65), EAGAIN);
	start(&j, fd, DO_WRITE, 65);
	take(fd, src, 5);
	finish(&j, 5);
	take(fd, src + 5, cap - 5);
	take(fd, j.data, 5);
	CHECK(close(fd) == 0 && close(nb) == 0);
}

static void test_atomic(void)
{
	int fd = open_dev(DEV0, O_RDWR);
	int nb = open_dev(DEV0, O_WRONLY | O_NONBLOCK);
	struct job j;

	for (size_t n = 1; n <= 64; ++n) {
		size_t used = cap - n + 1;
		put(fd, src, used);
		EXPECT_ERR(write(nb, src, n), EAGAIN);
		take(fd, src, 1);
		put(nb, src + 7, n);
		take(fd, src + 1, used - 1);
		take(fd, src + 7, n);
	}
	put(fd, src, cap - 63);
	CHECK(write(nb, src, 65) == 63);
	take(fd, src, cap - 63);
	take(fd, src, 63);

	put(fd, src, cap);
	start(&j, fd, DO_WRITE, 64);
	take(fd, src, 63);
	expect_sleep(&j);
	take(fd, src + 63, 1);
	finish(&j, 64);
	take(fd, src + 64, cap - 64);
	take(fd, j.data, 64);
	CHECK(close(fd) == 0 && close(nb) == 0);
}

static void catch_signal(int sig)
{
	(void)sig;
}

static void interrupt_job(struct job *j)
{
	CHECK(pthread_kill(j->thread, SIGUSR1) == 0);
	finish(j, -1);
	CHECK(j->error == EINTR);
}

static void test_signal(void)
{
	struct sigaction sa = { .sa_handler = catch_signal, .sa_flags = 0 };
	sigset_t set;
	sigemptyset(&sa.sa_mask);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	CHECK(pthread_sigmask(SIG_UNBLOCK, &set, NULL) == 0);
	int fd = open_dev(DEV0, O_RDWR);
	struct job j;
	start(&j, fd, DO_READ, 8);
	interrupt_job(&j);
	put(fd, src, cap);
	start(&j, fd, DO_WRITE, 8);
	interrupt_job(&j);
	take(fd, src, cap);
	CHECK(close(fd) == 0);
}

static void test_fault(void)
{
	int fd = open_dev(DEV0, O_RDWR | O_NONBLOCK);
	long page = sysconf(_SC_PAGESIZE);
	CHECK(page >= 64);
	unsigned char *p = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(p != MAP_FAILED);
	CHECK(mprotect(p + page, page, PROT_NONE) == 0);

	put(fd, src, cap - 8);
	take(fd, src, cap - 8);
	EXPECT_ERR(write(fd, p + page, 16), EFAULT);
	EXPECT_ERR(write(fd, p + page - 8, 16), EFAULT);
	EXPECT_ERR(read(fd, dst, 1), EAGAIN);
	put(fd, src, 16);
	EXPECT_ERR(write(fd, p + page - 4, 12), EFAULT);
	EXPECT_ERR(read(fd, p + page, 16), EFAULT);
	EXPECT_ERR(read(fd, p + page - 8, 16), EFAULT);
	take(fd, src, 16);
	EXPECT_ERR(read(fd, dst, 1), EAGAIN);
	CHECK(munmap(p, 2 * page) == 0 && close(fd) == 0);
}

static void poll_now(int fd, short want)
{
	struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };
	CHECK(poll(&p, 1, 0) == (want != 0));
	CHECK(p.revents == want);
}

static void test_poll(void)
{
	int fd = open_dev(DEV0, O_RDWR);
	struct job j;
	poll_now(fd, POLLOUT);
	start(&j, fd, WAIT_IN, 0);
	put(fd, src, 1);
	finish(&j, POLLIN);
	poll_now(fd, POLLIN | POLLOUT);
	put(fd, src + 1, cap - 1);
	poll_now(fd, POLLIN);
	start(&j, fd, WAIT_OUT, 0);
	take(fd, src, 1);
	finish(&j, POLLOUT);
	poll_now(fd, POLLIN | POLLOUT);
	take(fd, src + 1, cap - 1);
	poll_now(fd, POLLOUT);
	CHECK(close(fd) == 0);
}

static void test_isolation(void)
{
	int a = open_dev(DEV0, O_RDWR);
	int b = open_dev(DEV1, O_RDONLY | O_NONBLOCK);
	struct job j;
	CHECK(read(b, dst, 1) == 0);
	int w = open_dev(DEV1, O_WRONLY);
	start(&j, a, DO_READ, 1);
	put(w, src, cap);
	poll_now(a, POLLOUT);
	expect_sleep(&j);
	put(a, "A", 1);
	finish(&j, 1);
	CHECK(j.data[0] == 'A');
	take(b, src, cap);
	EXPECT_ERR(read(b, dst, 1), EAGAIN);
	CHECK(close(w) == 0);
	CHECK(read(b, dst, 1) == 0);
	CHECK(close(a) == 0 && close(b) == 0);
}

enum { PER_WRITER = 2048, TOTAL = 2 * PER_WRITER };

static void test_fork(void)
{
	atomic_uint *seen = mmap(NULL, sizeof(*seen) * TOTAL,
			PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(seen != MAP_FAILED && atomic_is_lock_free(seen));
	for (unsigned int i = 0; i < TOTAL; i++)
		atomic_init(&seen[i], 0);
	int r = open_dev(DEV0, O_RDONLY);
	int w = open_dev(DEV0, O_WRONLY);
	for (unsigned int k = 0; k < 4; k++) {
		pid_t pid = fork();
		CHECK(pid >= 0);
		if (pid != 0)
			continue;
		uint32_t record[8];
		if (k < 2) {
			CHECK(close(w) == 0);
			for (;;) {
				ssize_t n = read(r, record, sizeof(record));
				if (n == 0)
					break;
				CHECK(n == (ssize_t)sizeof(record) && record[0] < TOTAL);
				for (unsigned int i = 1; i < 8; i++)
					CHECK(record[i] == record[0] + 65537U * i);
				CHECK(atomic_fetch_add(&seen[record[0]], 1) == 0);
			}
			CHECK(close(r) == 0);
		} else {
			CHECK(close(r) == 0);
			for (unsigned int seq = 0; seq < PER_WRITER; seq++) {
				unsigned int num = (k - 2) * PER_WRITER + seq;
				for (unsigned int i = 0; i < 8; i++)
					record[i] = num + 65537U * i;
				put(w, record, sizeof(record));
			}
			CHECK(close(w) == 0);
		}
		_exit(0);
	}
	CHECK(close(w) == 0 && close(r) == 0);
	for (int k = 0; k < 4; k++) {
		int status;
		CHECK(wait(&status) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
	for (int i = 0; i < TOTAL; i++)
		CHECK(atomic_load(&seen[i]) == 1);
	CHECK(munmap(seen, sizeof(*seen) * TOTAL) == 0);
}

static const struct {
	const char *name;
	void (*run)(void);
} cases[] = {
	{ "T02", test_stream }, { "T03", test_fifo }, { "T04", test_eof },
	{ "T05", test_read_sleep }, { "T06", test_last_writer },
	{ "T07", test_write_sleep }, { "T08", test_atomic },
	{ "T09", test_signal }, { "T10", test_fault },
	{ "T11", test_poll }, { "T12", test_isolation }, { "T13", test_fork }
};

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "Usage: %s T02..T13 capacity\n", argv[0]);
		return 2;
	}
	id = argv[1];
	cap = strtoul(argv[2], NULL, 10);
	CHECK(cap >= 64 && cap <= MAX_CAP);
	for (size_t i = 0; i < sizeof(src); ++i)
		src[i] = (unsigned char)((i * 73 + i / 7) ^ (i >> 4));
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		if (!strcmp(id, cases[i].name)) {
			cases[i].run();
			printf("PASS %s capacity=%zu\n", id, cap);
			return 0;
		}
	}
	return 2;
}
