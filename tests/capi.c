// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// The C interface of xnvme usfs, from C: files opened, written, read back, truncated and synced on a
// pool 'xnvme usfs serve' serves, requests submitted and polled, names made, listed, renamed and
// removed, also while open, versions that change with a file's contents, and errors returned as
// negative errno with a message. Run beside the server, with XNVME_USFS_SOCKET_DIR and
// XNVME_USFS_HOMI_ID set, and with XNVME_USFS_APPEND_BUFFER unset and set to 0, to cover appends held
// in memory and appends written at once.
//
// Beside a server with a cache, as adapters/test/with-xnvme-usfs.sh starts one with XNVME_USFS_CACHE_SIZE set,
// the reads also go through the pool's cache.
//
// Not covered: xnvme_usfs_close() returning the errno of a failed write of held appends, since
// nothing in a guest makes a drive fail a write.
//
//   xnvme-test-usfs-capi POOL

#ifndef _GNU_SOURCE
#define _GNU_SOURCE // memfd_create() and the file seals
#endif
#include <libxnvme_usfs.h>

#ifdef XNVME_USFS_DMABUF
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#endif
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;

// The options of the opens that create a file where there is none, and that also truncate it
static const struct xnvme_usfs_open_opts CREATE = {.create = 1};
static const struct xnvme_usfs_open_opts REPLACE = {.create = 1, .truncate = 1};

#define CHECK(cond)                                                                \
	do {                                                                       \
		if (!(cond)) {                                                     \
			fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                \
		}                                                                  \
	} while (0)

#define MIB (1024 * 1024)

/**
 * Whether the library holds short appends in memory, as it does unless XNVME_USFS_APPEND_BUFFER
 * is 0
 */
static int
appends_held(void)
{
	const char *buffer = getenv("XNVME_USFS_APPEND_BUFFER");

	return !buffer || strcmp(buffer, "0") != 0;
}

/**
 * Pages through 'dir' 'max' entries a call, as an iterator does, appending "name:kind " to
 * 'names'; returns the number of entries, or the negative errno of the call that failed
 */
static int
list_all(struct xnvme_usfs_session *s, const char *dir, uint32_t max, char *names, size_t len)
{
	struct xnvme_usfs_entry entries[8];
	uint64_t offset = 0, remaining = 0, version = 0;
	uint32_t count = 0;

	names[0] = '\0';
	do {
		int err =
			xnvme_usfs_list(s, dir, offset, entries, max, &count, &remaining, &version);

		if (err) {
			return err;
		}
		for (uint32_t i = 0; i < count; ++i) {
			size_t used = strlen(names);

			snprintf(names + used, len - used, "%s:%u ", entries[i].name,
				 entries[i].kind);
		}
		offset += count;
	} while (remaining);

	return (int)offset;
}

/**
 * Whether the 'n' bytes of 'f' at 'offset' read back in full as zeros
 */
static int
reads_zeros(struct xnvme_usfs_file *f, uint64_t offset, size_t n)
{
	unsigned char *buf = malloc(n);
	int zeros = buf && xnvme_usfs_pread(f, buf, n, offset) == (ssize_t)n;

	for (size_t i = 0; zeros && i < n; i++) {
		zeros = buf[i] == 0;
	}
	free(buf);

	return zeros;
}

/**
 * The version of the file 'name', or 0 where the call fails or there is no such file
 */
static uint64_t
free_blocks(struct xnvme_usfs_session *s)
{
	struct xnvme_usfs_member m[8];
	uint64_t remaining = 0, n = 0;
	uint32_t count = 0;

	CHECK(xnvme_usfs_members(s, 0, m, 8, &count, &remaining) == 0 && remaining == 0);
	for (uint32_t i = 0; i < count; i++) {
		n += m[i].free_blocks;
	}

	return n;
}

static uint64_t
version_of(struct xnvme_usfs_session *s, const char *name)
{
	struct xnvme_usfs_stat st = {0};

	CHECK(xnvme_usfs_stat(s, name, &st) == 0);

	return st.version;
}

static pthread_key_t g_exit_key;
static int g_exit_checked;

// Runs as the thread exits, after the destructors of C++ thread_local objects: a call that fails
// here must still leave its message
static void
at_thread_exit(void *arg)
{
	struct xnvme_usfs_session *t = NULL;

	(void)arg;
	CHECK(xnvme_usfs_connect("pool", NULL, NULL, 0, &t) == -EINVAL && t == NULL);
	CHECK(strstr(xnvme_usfs_errmsg(), "'socket_dir' is NULL") != NULL);
	g_exit_checked = 1;
}

static pthread_key_t g_io_key;
static int g_io_checked;

// Runs as the thread exits, after the destructors of C++ thread_local objects, which held the
// thread's queues until those were kept behind a pthread key: a write, a sync and a read there
// go through the thread's queues still
static void
io_at_thread_exit(void *arg)
{
	struct xnvme_usfs_file *f = arg;
	char got[8] = {0};

	CHECK(xnvme_usfs_pwrite(f, "exit", 4, 4) == 4);
	CHECK(xnvme_usfs_fsync(f) == 0);
	CHECK(xnvme_usfs_pread(f, got, 8, 0) == 8 && memcmp(got, "liveexit", 8) == 0);
	CHECK(xnvme_usfs_close(f) == 0);
	g_io_checked = 1;
}

// Reads [at, at + len) of 'f' into 'buf' in reads of at most 64 KiB, below the cache's default --cache-fill-max, so
// that each read fills the cache; returns whether every read returned its bytes
static int
read_small(struct xnvme_usfs_file *f, unsigned char *buf, uint64_t at, uint64_t len)
{
	for (uint64_t done = 0; done < len;) {
		uint64_t n = len - done < 65536 ? len - done : 65536;

		if (xnvme_usfs_pread(f, buf + done, n, at + done) != (ssize_t)n) {
			return 0;
		}
		done += n;
	}
	return 1;
}

static void *
io_then_exit(void *arg)
{
	struct xnvme_usfs_session *s = arg;
	struct xnvme_usfs_file *f = NULL;

	CHECK(xnvme_usfs_open(s, "capi/exit", &REPLACE, &f) == 0);
	CHECK(f && xnvme_usfs_pwrite(f, "live", 4, 0) == 4);
	CHECK(f && xnvme_usfs_fsync(f) == 0);
	if (f) {
		pthread_setspecific(g_io_key, f);
	}
	return NULL;
}

static void *
fail_then_exit(void *arg)
{
	struct xnvme_usfs_session *t = NULL;

	(void)arg;
	pthread_setspecific(g_exit_key, &g_exit_key);
	CHECK(xnvme_usfs_connect(NULL, "/nowhere", NULL, 0, &t) == -EINVAL && t == NULL);
	CHECK(strstr(xnvme_usfs_errmsg(), "'pool' is NULL") != NULL);
	return NULL;
}

/**
 * The generation of the pool's table, which each commit advances
 */
static uint64_t
generation_of(struct xnvme_usfs_session *s)
{
	struct xnvme_usfs_info info = {0};

	CHECK(xnvme_usfs_info(s, &info) == 0);

	return info.generation;
}

struct race {
	struct xnvme_usfs_session *s;
	struct xnvme_usfs_file *f;
	uint64_t end;
	int rounds;
	int wrong;
	pthread_barrier_t start, stop;
};

static void
spin(int n)
{
	for (volatile int i = 0; i < n; i++) {
	}
}

/**
 * Opens and closes "capi/race" while the other thread closes its last handle
 */
static void *
reopen(void *arg)
{
	struct race *r = arg;

	for (int i = 0; i < r->rounds; i++) {
		struct xnvme_usfs_file *f = NULL;

		pthread_barrier_wait(&r->start);
		spin((i * 7919) % 100000);
		if (xnvme_usfs_open(r->s, "capi/race", NULL, &f) || xnvme_usfs_size(f) != 3000) {
			r->wrong++;
		}
		if (f) {
			xnvme_usfs_close(f);
		}
		pthread_barrier_wait(&r->stop);
	}
	return NULL;
}

/**
 * Creates "capi/from" as soon as the main thread's rename or removal of it lets it
 */
static void *
create_again(void *arg)
{
	struct race *r = arg;
	struct xnvme_usfs_open_opts fresh = {.create = 1, .exclusive = 1};

	for (int i = 0; i < r->rounds; i++) {
		pthread_barrier_wait(&r->start);
		r->f = NULL;
		spin((i * 7919) % 3000);
		if (xnvme_usfs_open(r->s, "capi/from", &fresh, &r->f) == 0 && xnvme_usfs_pwrite(r->f, "new", 3, 0) != 3) {
			r->wrong++;
		}
		pthread_barrier_wait(&r->stop);
	}
	return NULL;
}

/**
 * Appends ten bytes to 'f' as soon as the other thread's write has moved its end to 'end'
 */
static void *
append_at_end(void *arg)
{
	struct race *r = arg;

	for (int i = 0; i < r->rounds; i++) {
		pthread_barrier_wait(&r->start);
		while ((uint64_t)xnvme_usfs_size(r->f) != r->end) {
		}
		if (xnvme_usfs_pwrite(r->f, "0123456789", 10, r->end) != 10) {
			r->wrong++;
		}
		pthread_barrier_wait(&r->stop);
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] "
				"xnvme-test-usfs-capi POOL\n");
		return 64;
	}
	struct xnvme_usfs_session *s = NULL;
	struct xnvme_usfs_file *f = NULL;
	int err;

	// Nothing has failed on this thread yet
	CHECK(xnvme_usfs_errmsg()[0] == 0);

	err = xnvme_usfs_connect(argv[1], dir, NULL, homi ? (uint32_t)strtoul(homi, NULL, 10) : 0,
			       &s);
	if (err) {
		fprintf(stderr, "xnvme-test-usfs-capi: connect: %s: %s\n", strerror(-err),
			xnvme_usfs_errmsg());
		return 1;
	}
	CHECK(s != NULL);

	// A removed file's blocks still hold its bytes, and the server leases them as they are. The
	// server leases the start of the smallest free area that fits, so on this pool "capi/new" gets
	// blocks of "capi/old", and reads zeros wherever it did not write: a gap that a write past its end
	// skipped, a size a truncate grew it to, a range a truncate cut and grew again, and blocks
	// leased for a write below a size a truncate set past its blocks
	{
		size_t span = 8 * MIB;
		unsigned char *old = malloc(span);
		struct xnvme_usfs_file *o = NULL, *g = NULL;

		memset(old, 0xa5, span);
		CHECK(xnvme_usfs_open(s, "capi/old", &REPLACE, &o) == 0);
		CHECK(o && xnvme_usfs_pwrite(o, old, span, 0) == (ssize_t)span);
		CHECK(o && xnvme_usfs_fsync(o) == 0);
		CHECK(o && xnvme_usfs_close(o) == 0);
		CHECK(xnvme_usfs_remove(s, "capi/old") == 0);
		CHECK(xnvme_usfs_open(s, "capi/new", &REPLACE, &g) == 0);
		if (g) {
			CHECK(xnvme_usfs_pwrite(g, "x", 1, 3 * MIB + 5) == 1);
			CHECK(reads_zeros(g, 0, 3 * MIB + 5));
			CHECK(xnvme_usfs_ftruncate(g, 4 * MIB) == 0);
			CHECK(reads_zeros(g, 3 * MIB + 6, MIB - 6));
			CHECK(xnvme_usfs_pwrite(g, old, MIB, MIB) == MIB);
			CHECK(xnvme_usfs_ftruncate(g, MIB + 7) == 0);
			CHECK(xnvme_usfs_ftruncate(g, 2 * MIB) == 0);
			CHECK(reads_zeros(g, MIB + 7, MIB - 7));
			CHECK(xnvme_usfs_ftruncate(g, 8 * MIB) == 0);
			CHECK(xnvme_usfs_pwrite(g, "y", 1, 7 * MIB) == 1);
			CHECK(reads_zeros(g, 2 * MIB, 5 * MIB));
			CHECK(reads_zeros(g, 7 * MIB + 1, MIB - 1));
			CHECK(xnvme_usfs_close(g) == 0);
		}
		CHECK(xnvme_usfs_remove(s, "capi/new") == 0);
		free(old);
	}

	// A file that does not exist is an error unless created, and leaves no file
	f = (struct xnvme_usfs_file *)s;
	CHECK(xnvme_usfs_open(s, "capi/missing", NULL, &f) == -ENOENT && f == NULL);
	// An exclusive create fails where the file exists, and options with a reserved byte set fail
	{
		struct xnvme_usfs_file *x = NULL;
		const struct xnvme_usfs_open_opts excl = {.create = 1, .exclusive = 1};
		const struct xnvme_usfs_open_opts rsvd = {.rsvd = {0, 0, 0, 1}};

		CHECK(xnvme_usfs_open(s, "capi/excl", &excl, &x) == 0 && x != NULL);
		CHECK(x && xnvme_usfs_close(x) == 0);
		x = NULL;
		CHECK(xnvme_usfs_open(s, "capi/excl", &excl, &x) == -EEXIST && x == NULL);
		CHECK(xnvme_usfs_open(s, "capi/excl", &rsvd, &x) == -EINVAL && x == NULL);
		CHECK(strstr(xnvme_usfs_errmsg(), "reserved") != NULL);
		CHECK(xnvme_usfs_remove(s, "capi/excl") == 0);
	}

	CHECK(xnvme_usfs_open(s, "capi/data", &REPLACE, &f) == 0);
	CHECK(f != NULL);
	if (!f) {
		return 1;
	}
	CHECK(xnvme_usfs_size(f) == 0);

	// Three MiB, so a request spans blocks and, on a pool of several members, members
	size_t n = 3 * MIB;
	unsigned char *out = malloc(n);
	unsigned char *in = malloc(n);
	for (size_t i = 0; i < n; i++) {
		out[i] = (unsigned char)(i * 131 + 7);
	}
	CHECK(xnvme_usfs_pwrite(f, out, n, 0) == (ssize_t)n);
	CHECK(xnvme_usfs_size(f) == (int64_t)n);
	memset(in, 0, n);
	CHECK(xnvme_usfs_pread(f, in, n, 0) == (ssize_t)n);
	CHECK(memcmp(in, out, n) == 0);

	// A read past the end is short, and one at the end returns nothing
	CHECK(xnvme_usfs_pread(f, in, MIB, n - 100) == 100);
	CHECK(xnvme_usfs_pread(f, in, MIB, n) == 0);

	// Unaligned, both ways
	CHECK(xnvme_usfs_pwrite(f, "hello", 5, 4093) == 5);
	CHECK(xnvme_usfs_pread(f, in, 5, 4093) == 5 && memcmp(in, "hello", 5) == 0);

	// Asynchronous: two requests in flight at once, each polled and waited for
	struct xnvme_usfs_req *a = (struct xnvme_usfs_req *)s;
	struct xnvme_usfs_req *b = NULL;
	int done = -1;
	CHECK(xnvme_usfs_req_new(NULL) == -EINVAL);
	CHECK(strstr(xnvme_usfs_errmsg(), "xnvme_usfs_req_new: 'r' is NULL") != NULL);
	CHECK(xnvme_usfs_req_new(&a) == 0 && a != NULL && a != (struct xnvme_usfs_req *)s);
	CHECK(xnvme_usfs_req_new(&b) == 0 && b != NULL);
	if (!a || !b) {
		return 1;
	}
	unsigned char *ina = malloc(MIB);
	unsigned char *inb = malloc(MIB);
	CHECK(xnvme_usfs_submit(f, a, 0, ina, MIB, 0) == 0);
	CHECK(xnvme_usfs_submit(f, b, 0, inb, MIB, 2 * MIB) == 0);
	CHECK(xnvme_usfs_poll(a, NULL) == -EINVAL);
	do {
		err = xnvme_usfs_poll(a, &done);
	} while (!err && !done);
	CHECK(err == 0 && done == 1);
	// Done, the request stays done, and polling it again says so
	done = -1;
	CHECK(xnvme_usfs_poll(a, &done) == 0 && done == 1);
	CHECK(xnvme_usfs_wait(a) == MIB);
	CHECK(xnvme_usfs_wait(b) == MIB);
	memcpy(out + 4093, "hello", 5);
	CHECK(memcmp(ina, out, MIB) == 0);
	CHECK(memcmp(inb, out + 2 * MIB, MIB) == 0);
	CHECK(xnvme_usfs_submit(f, a, 1, out, MIB, 4 * MIB) == 0);
	CHECK(xnvme_usfs_wait(a) == MIB);
	CHECK(xnvme_usfs_size(f) == (int64_t)(5 * MIB));

	// A gap the write skipped reads as zeros
	CHECK(xnvme_usfs_pread(f, in, 4096, 3 * MIB + 8192) == 4096);
	{
		int zeros = 1;
		for (int i = 0; i < 4096; i++) {
			zeros &= in[i] == 0;
		}
		CHECK(zeros);
	}

	CHECK(xnvme_usfs_ftruncate(f, MIB) == 0);
	CHECK(xnvme_usfs_size(f) == MIB);
	CHECK(xnvme_usfs_fsync(f) == 0);
	CHECK(xnvme_usfs_close(f) == 0);

	// Reopened, the file holds what was synced
	f = NULL;
	CHECK(xnvme_usfs_open(s, "capi/data", NULL, &f) == 0);
	CHECK(f != NULL && xnvme_usfs_size(f) == MIB);
	if (f) {
		CHECK(xnvme_usfs_pread(f, in, MIB, 0) == MIB && memcmp(in, out, MIB) == 0);

		// Cut within a block and written past again: what lay beyond the cut reads as
		// zeros, not as before
		CHECK(xnvme_usfs_ftruncate(f, 1000) == 0);
		CHECK(xnvme_usfs_pwrite(f, "x", 1, 8000) == 1);
		memset(in, 0xff, 7000);
		CHECK(xnvme_usfs_pread(f, in, 7000, 1000) == 7000);
		int zeros = 1;
		for (int i = 0; i < 7000; i++) {
			zeros &= in[i] == 0;
		}
		CHECK(zeros);

		// Grown by a truncate, then written within the growth past the blocks it holds
		CHECK(xnvme_usfs_ftruncate(f, 4 * MIB) == 0);
		memcpy(ina, out, MIB);
		CHECK(xnvme_usfs_pwrite(f, out, MIB, 2 * MIB) == MIB);
		CHECK(memcmp(out, ina, MIB) == 0);
		memset(in, 0, MIB);
		CHECK(xnvme_usfs_pread(f, in, MIB, 2 * MIB) == MIB && memcmp(in, ina, MIB) == 0);

		// Grown to within a block past the file's last, then appended to
		CHECK(xnvme_usfs_ftruncate(f, 6 * MIB + 100) == 0);
		CHECK(xnvme_usfs_pwrite(f, "abc", 3, 6 * MIB + 100) == 3);
		memset(in, 0xff, 103);
		CHECK(xnvme_usfs_pread(f, in, 103, 6 * MIB) == 103 &&
		      memcmp(in + 100, "abc", 3) == 0);
		{
			int zeros = 1;
			for (int i = 0; i < 100; i++) {
				zeros &= in[i] == 0;
			}
			CHECK(zeros);
		}
		xnvme_usfs_close(f);
	}

	// Space allocated for a file holds what an earlier file wrote there, which no read may return
	{
		struct xnvme_usfs_file *old = NULL, *g = NULL;
		uint64_t before;
		int zeros = 1;

		CHECK(xnvme_usfs_open(s, "capi/old", &CREATE, &old) == 0);
		for (int i = 0; old && i < 8; i++) {
			CHECK(xnvme_usfs_pwrite(old, out, MIB, i * MIB) == MIB);
		}
		// Before the free blocks are counted, since the server then frees those that an earlier truncate removed
		CHECK(old && xnvme_usfs_fallocate(old, UINT64_MAX / 4) == -ENOSPC);
		CHECK(old && xnvme_usfs_size(old) == 8 * MIB);
		xnvme_usfs_close(old);
		CHECK(xnvme_usfs_remove(s, "capi/old") == 0);
		before = free_blocks(s);

		CHECK(xnvme_usfs_open(s, "capi/alloc", &CREATE, &g) == 0);
		if (g) {
			CHECK(xnvme_usfs_ftruncate(g, 2 * MIB) == 0);
			CHECK(xnvme_usfs_fallocate(g, 8 * MIB) == 0);
			CHECK(xnvme_usfs_size(g) == 2 * MIB);
			CHECK(free_blocks(s) < before);
			CHECK(xnvme_usfs_pread(g, in, MIB, MIB) == MIB);
			for (int i = 0; i < MIB; i++) {
				zeros &= in[i] == 0;
			}
			CHECK(zeros);
			CHECK(xnvme_usfs_close(g) == 0);
		}
		uint64_t held = free_blocks(s);

		CHECK(held < before);
		g = NULL;
		CHECK(xnvme_usfs_open(s, "capi/alloc", NULL, &g) == 0);
		if (g) {
			// Past the end, within the allocation
			CHECK(xnvme_usfs_pwrite(g, "x", 1, 4 * MIB) == 1);
			CHECK(free_blocks(s) == held);
			memset(in, 0xff, MIB);
			CHECK(xnvme_usfs_pread(g, in, MIB, 3 * MIB) == MIB);
			for (int i = 0; i < MIB; i++) {
				zeros &= in[i] == 0;
			}
			CHECK(zeros);
			CHECK(xnvme_usfs_ftruncate(g, 0) == 0);
			CHECK(xnvme_usfs_close(g) == 0);
		}
		CHECK(free_blocks(s) == before);
		CHECK(xnvme_usfs_remove(s, "capi/alloc") == 0);
	}

	{
		size_t rec = 137, count = 3000, total = rec * count;
		unsigned char *log = malloc(total + 4096);
		unsigned char *back = malloc(total + 4096);
		for (size_t i = 0; i < total + 4096; i++) {
			log[i] = (unsigned char)(i * 7 + 3);
		}
		struct xnvme_usfs_file *l = NULL;
		CHECK(xnvme_usfs_open(s, "capi/log", &REPLACE, &l) == 0);
		CHECK(l != NULL);
		for (size_t i = 0; l && i < count; i++) {
			CHECK(xnvme_usfs_pwrite(l, log + i * rec, rec, i * rec) == (ssize_t)rec);
		}
		CHECK(l && xnvme_usfs_size(l) == (int64_t)total);
		CHECK(l && xnvme_usfs_pread(l, back, total, 0) == (ssize_t)total &&
		      memcmp(back, log, total) == 0);
		if (l) {
			CHECK(xnvme_usfs_fsync(l) == 0);
			xnvme_usfs_close(l);
		}

		l = NULL;
		CHECK(xnvme_usfs_open(s, "capi/log", NULL, &l) == 0);
		CHECK(l != NULL && xnvme_usfs_size(l) == (int64_t)total);
		CHECK(l && xnvme_usfs_pwrite(l, log + total, 1000, total) == 1000);
		CHECK(l && xnvme_usfs_pread(l, back, total + 1000, 0) == (ssize_t)(total + 1000));
		CHECK(memcmp(back, log, total + 1000) == 0);

		size_t end = total + 1000;
		CHECK(l && xnvme_usfs_pwrite(l, "XYZ", 3, end - 10) == 3);
		memcpy(log + end - 10, "XYZ", 3);
		CHECK(l && xnvme_usfs_pwrite(l, log + end, 500, end) == 500);
		CHECK(l && xnvme_usfs_pread(l, back, end + 500, 0) == (ssize_t)(end + 500));
		CHECK(memcmp(back, log, end + 500) == 0);

		size_t cut = end - 2000;
		CHECK(l && xnvme_usfs_ftruncate(l, cut) == 0);
		CHECK(l && xnvme_usfs_pwrite(l, log + cut, 300, cut) == 300);
		CHECK(l && xnvme_usfs_size(l) == (int64_t)(cut + 300));
		CHECK(l && xnvme_usfs_pread(l, back, cut + 300, 0) == (ssize_t)(cut + 300));
		CHECK(memcmp(back, log, cut + 300) == 0);
		if (l) {
			xnvme_usfs_close(l);
		}
		free(log);
		free(back);
	}

	{
		// Appends left buffered, read back, written under at a lower block, passed by an
		// append larger than a command, and written at the close
		size_t rec = 137, count = 40, big = MIB + 3, total = rec * count + big + rec;
		unsigned char *data = malloc(total);
		unsigned char *back = malloc(total);
		for (size_t i = 0; i < total; i++) {
			data[i] = (unsigned char)(i * 13 + 5);
		}
		struct xnvme_usfs_file *l = NULL;
		CHECK(xnvme_usfs_open(s, "capi/buffered", &REPLACE,
				    &l) == 0);
		CHECK(l != NULL);
		size_t at = 0;
		for (size_t i = 0; l && i < count; i++, at += rec) {
			CHECK(xnvme_usfs_pwrite(l, data + at, rec, at) == (ssize_t)rec);
		}
		CHECK(l && xnvme_usfs_pread(l, back, at, 0) == (ssize_t)at &&
		      memcmp(back, data, at) == 0);
		CHECK(l && xnvme_usfs_pread(l, back, 50, at - 50) == 50 &&
		      memcmp(back, data + at - 50, 50) == 0);
		memcpy(data + 10, "under", 5);
		CHECK(l && xnvme_usfs_pwrite(l, "under", 5, 10) == 5);
		CHECK(l && xnvme_usfs_size(l) == (int64_t)at);
		CHECK(l && xnvme_usfs_pwrite(l, data + at, big, at) == (ssize_t)big);
		at += big;
		CHECK(l && xnvme_usfs_pwrite(l, data + at, rec, at) == (ssize_t)rec);
		at += rec;
		CHECK(l && xnvme_usfs_pread(l, back, total, 0) == (ssize_t)total &&
		      memcmp(back, data, total) == 0);
		CHECK(l && xnvme_usfs_fsync(l) == 0);
		CHECK(l && xnvme_usfs_pwrite(l, data, rec, at) == (ssize_t)rec);
		CHECK(l && xnvme_usfs_close(l) == 0);

		l = NULL;
		CHECK(xnvme_usfs_open(s, "capi/buffered", NULL, &l) == 0);
		CHECK(l != NULL && xnvme_usfs_size(l) == (int64_t)(total + rec));
		CHECK(l && xnvme_usfs_pread(l, back, total, 0) == (ssize_t)total &&
		      memcmp(back, data, total) == 0);
		CHECK(l && xnvme_usfs_pread(l, back, rec, total) == (ssize_t)rec &&
		      memcmp(back, data, rec) == 0);
		if (l) {
			xnvme_usfs_close(l);
		}
		free(data);
		free(back);
	}

	{
		// Direct reads into DMA memory: whole logical blocks across the pool's, the end's block, and
		// what is refused
		uint32_t bs = xnvme_usfs_lba_size(s);
		size_t len = 3 * MIB + 3 * bs + 100;
		unsigned char *data = malloc(len);
		unsigned char *dma = xnvme_usfs_dma_alloc(s, 4 * MIB);
		for (size_t i = 0; i < len; i++) {
			// Not periodic in a block, so a read of the wrong block shows
			data[i] = (unsigned char)((i * 29 + 11) ^ (i >> 9) ^ (i >> 17));
		}
		struct xnvme_usfs_file *d = NULL;
		CHECK(xnvme_usfs_open(s, "capi/direct", &REPLACE, &d) ==
		      0);
		CHECK(d != NULL && dma != NULL && bs >= 512);
		// More DMA memory than the HOMI's heap holds: NULL, and errno says why
		errno = 0;
		CHECK(xnvme_usfs_dma_alloc(s, 1ULL << 40) == NULL && errno == ENOMEM);
		if (d && dma) {
			CHECK(xnvme_usfs_pwrite(d, data, len, 0) == (ssize_t)len);
			CHECK(xnvme_usfs_fsync(d) == 0);
			memset(dma, 0, 4 * MIB);
			CHECK(xnvme_usfs_submit_direct(d, a, dma, 2 * MIB, MIB - bs) == 0);
			// Under way before anyone waits on it, so that the caller's work in
			// between overlaps it
			for (int ms = 0; ms < 1000 && memcmp(dma, data + MIB - bs, 2 * MIB) != 0;
			     ms++) {
				usleep(1000);
			}
			CHECK(memcmp(dma, data + MIB - bs, 2 * MIB) == 0);
			CHECK(xnvme_usfs_wait(a) == 2 * MIB &&
			      memcmp(dma, data + MIB - bs, 2 * MIB) == 0);
			// The block holding the end, whole: the file's bytes, then the drive's
			CHECK(xnvme_usfs_submit_direct(d, a, dma, 4 * bs, 3 * MIB) == 0);
			CHECK(xnvme_usfs_wait(a) == 4 * bs &&
			      memcmp(dma, data + 3 * MIB, 3 * bs + 100) == 0);
			CHECK(xnvme_usfs_remove(s, "capi/none") == -ENOENT);
			CHECK(xnvme_usfs_submit_direct(d, a, dma, bs, 1) == 0 &&
			      xnvme_usfs_wait(a) == -EINVAL);
			// The message is the request's, not the failure before it
			CHECK(strstr(xnvme_usfs_errmsg(), "whole blocks") != NULL);
			CHECK(xnvme_usfs_submit_direct(d, a, dma, bs + 1, 0) == 0 &&
			      xnvme_usfs_wait(a) == -EINVAL);
			CHECK(xnvme_usfs_submit_direct(d, a, dma, 5 * bs, 3 * MIB) == 0 &&
			      xnvme_usfs_wait(a) == -EINVAL);
			// Appended to within the end's block and held in memory, which a direct
			// read cannot have
			if (appends_held()) {
				CHECK(xnvme_usfs_pwrite(d, "tail", 4, len) == 4);
				CHECK(xnvme_usfs_submit_direct(d, a, dma, 4 * bs, 3 * MIB) == 0 &&
				      xnvme_usfs_wait(a) == -EINVAL);
				CHECK(xnvme_usfs_submit_direct(d, a, dma, 3 * bs, 3 * MIB) == 0 &&
				      xnvme_usfs_wait(a) == 3 * bs);
			}
			// Grown by a truncate past its blocks: a hole
			struct xnvme_usfs_info info = {0};
			CHECK(xnvme_usfs_info(s, &info) == 0 && info.block_size > 0);
			uint64_t hole = (len + info.block_size - 1) / info.block_size * info.block_size;
			CHECK(xnvme_usfs_ftruncate(d, hole + 2 * MIB) == 0);
			CHECK(xnvme_usfs_submit_direct(d, a, dma, MIB, hole) == 0 &&
			      xnvme_usfs_wait(a) == -EINVAL);
			xnvme_usfs_close(d);
		}
		// A descriptor that names no dma-buf: xNVMe returns -EINVAL for it, and a build without
		// dma-bufs returns -ENOTSUP
#ifdef XNVME_USFS_DMABUF
		CHECK(xnvme_usfs_register_dmabuf(s, -1, dma, XNVME_USFS_MEM_HOST) == -EINVAL);
#else
		CHECK(xnvme_usfs_register_dmabuf(s, -1, dma, XNVME_USFS_MEM_HOST) == -ENOTSUP);
#endif
		if (dma) {
			xnvme_usfs_dma_free(s, dma);
		}
		free(data);
	}

#ifdef XNVME_USFS_DMABUF
	{
		// A direct read into a udmabuf registered under a PROT_NONE range, which faults on any
		// access; XNVME_USFS_DMABUF_REQUIRED makes each skip a failure
		uint32_t bs = xnvme_usfs_lba_size(s);
		size_t len = 3 * MIB + 3 * bs + 100;
		unsigned char *data = malloc(len);
		void *mapped = MAP_FAILED, *reserved = MAP_FAILED;
		int udev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
		int memfd = -1, fd = -1, err;
		struct xnvme_usfs_file *d = NULL;

		for (size_t i = 0; data && i < len; i++) {
			data[i] = (unsigned char)((i * 29 + 11) ^ (i >> 9) ^ (i >> 17));
		}
		if (udev < 0) {
			CHECK(!getenv("XNVME_USFS_DMABUF_REQUIRED"));
			printf("skipped: a direct read into a dma-buf, no /dev/udmabuf\n");
		} else {
			struct udmabuf_create create = {0};

			memfd = memfd_create("xnvme-usfs-capi", MFD_ALLOW_SEALING | MFD_CLOEXEC);
			CHECK(memfd >= 0 && ftruncate(memfd, 2 * MIB) == 0 &&
			      fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK) == 0);
			create.memfd = memfd;
			create.size = 2 * MIB;
			fd = memfd >= 0 ? ioctl(udev, UDMABUF_CREATE, &create) : -1;
			CHECK(fd >= 0);
			mapped = mmap(NULL, 2 * MIB, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
			reserved = mmap(NULL, 2 * MIB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			CHECK(data && mapped != MAP_FAILED && reserved != MAP_FAILED);
			CHECK(xnvme_usfs_open(s, "capi/direct", NULL, &d) == 0 && d != NULL);
		}
		if (d && fd >= 0 && data && mapped != MAP_FAILED && reserved != MAP_FAILED) {
			err = xnvme_usfs_register_dmabuf(s, fd, reserved, XNVME_USFS_MEM_HOST);
			if (err && !getenv("XNVME_USFS_DMABUF_REQUIRED")) {
				printf("skipped: a direct read into a dma-buf, registering it: %s (%s)\n",
				       strerror(-err), xnvme_usfs_errmsg());
			} else {
				CHECK(err == 0);
				memset(mapped, 0, 2 * MIB);
				CHECK(err == 0 &&
				      xnvme_usfs_submit_direct(d, a, reserved, 2 * MIB, MIB - bs) == 0 &&
				      xnvme_usfs_wait(a) == 2 * MIB);
				CHECK(memcmp(mapped, data + MIB - bs, 2 * MIB) == 0);
				CHECK(err || xnvme_usfs_unregister_dmabuf(s, reserved) == 0);
			}
		}
		if (d) {
			xnvme_usfs_close(d);
		}
		if (reserved != MAP_FAILED) {
			munmap(reserved, 2 * MIB);
		}
		if (mapped != MAP_FAILED) {
			munmap(mapped, 2 * MIB);
		}
		if (fd >= 0) {
			close(fd);
		}
		if (memfd >= 0) {
			close(memfd);
		}
		if (udev >= 0) {
			close(udev);
		}
		free(data);
	}
#endif

	// Names: a directory made, its entries listed, a file renamed while open, then removed
	{
		struct xnvme_usfs_stat st;
		struct xnvme_usfs_entry e[2];
		uint64_t remaining = 0, version = 0, seen = 0;
		uint32_t count = 0;
		char names[512];
		char got[8] = {0};

		CHECK(xnvme_usfs_mkdir(s, "capi-names") == 0);
		CHECK(xnvme_usfs_mkdir(s, "capi-names/sub") == 0);
		CHECK(xnvme_usfs_stat(s, "capi-names", &st) == 0 &&
		      st.kind == XNVME_USFS_KIND_DIRECTORY);

		struct xnvme_usfs_file *n = NULL;
		CHECK(xnvme_usfs_open(s, "capi-names/a", &REPLACE, &n) ==
		      0);
		CHECK(n != NULL);
		if (n) {
			CHECK(xnvme_usfs_pwrite(n, "hello", 5, 0) == 5);
			// Open here, the size is the file's, not the server's as of its last
			// commit
			CHECK(xnvme_usfs_stat(s, "capi-names/a", &st) == 0 &&
			      st.kind == XNVME_USFS_KIND_FILE && st.size == 5);
			CHECK(xnvme_usfs_fsync(n) == 0);

			// One entry a call, as the simplest iterator; the size of the file open
			// here is its size here
			CHECK(xnvme_usfs_list(s, "capi-names", 0, e, 1, &count, &remaining,
					    &version) == 0);
			CHECK(count == 1 && remaining == 1 && version != 0);
			CHECK(strcmp(e[0].name, "a") == 0 && e[0].kind == XNVME_USFS_KIND_FILE &&
			      e[0].size == 5);
			seen = version;
			CHECK(xnvme_usfs_list(s, "capi-names", 1, e, 1, &count, &remaining,
					    &version) == 0);
			CHECK(count == 1 && remaining == 0 && version == seen);
			CHECK(strcmp(e[0].name, "sub") == 0 &&
			      e[0].kind == XNVME_USFS_KIND_DIRECTORY && e[0].size == 0);
			// Both at once; none past the end; max 0 counts, and needs no array
			version = 0;
			CHECK(xnvme_usfs_list(s, "capi-names", 0, e, 2, &count, &remaining,
					    &version) == 0);
			CHECK(count == 2 && remaining == 0);
			CHECK(xnvme_usfs_list(s, "capi-names", 5, e, 2, &count, &remaining,
					    &version) == 0);
			CHECK(count == 0 && remaining == 0);
			CHECK(xnvme_usfs_list(s, "capi-names", 0, NULL, 0, &count, &remaining,
					    &version) == 0);
			CHECK(count == 0 && remaining == 2);
			CHECK(xnvme_usfs_list(s, "capi-names", 0, NULL, 1, &count, &remaining,
					    &version) == -EINVAL);
			CHECK(list_all(s, "capi-nothere", 2, names, sizeof(names)) == -ENOENT);

			// A name added between two pages makes the next one stale
			version = 0;
			CHECK(xnvme_usfs_list(s, "capi-names", 0, e, 1, &count, &remaining,
					    &version) == 0);
			CHECK(xnvme_usfs_mkdir(s, "capi-names/c") == 0);
			CHECK(xnvme_usfs_list(s, "capi-names", 1, e, 1, &count, &remaining,
					    &version) == -ESTALE);
			CHECK(count == 0 && strstr(xnvme_usfs_errmsg(), "capi-names") != NULL);
			CHECK(xnvme_usfs_rmdir(s, "capi-names/c") == 0);
			// A failed call leaves the version, so the caller starts over from 0
			CHECK(xnvme_usfs_list(s, "capi-names", 1, e, 1, &count, &remaining,
					    &version) == -ESTALE);
			version = 0;
			CHECK(list_all(s, "capi-names", 1, names, sizeof(names)) == 2);
			CHECK(strcmp(names, "a:1 sub:2 ") == 0);

			CHECK(xnvme_usfs_rename(s, "capi-names/a", "capi-names/b") == 0);
			CHECK(xnvme_usfs_pwrite(n, "!", 1, 5) == 1);
			CHECK(xnvme_usfs_close(n) == 0);
		}
		CHECK(xnvme_usfs_stat(s, "capi-names/a", &st) == 0 && st.kind == 0);
		CHECK(xnvme_usfs_stat(s, "capi-names/b", &st) == 0 &&
		      st.kind == XNVME_USFS_KIND_FILE && st.size == 6);
		n = NULL;
		CHECK(xnvme_usfs_open(s, "capi-names/b", NULL, &n) == 0);
		CHECK(n != NULL);
		if (n) {
			CHECK(xnvme_usfs_pread(n, got, 6, 0) == 6 && memcmp(got, "hello!", 6) == 0);
			CHECK(xnvme_usfs_close(n) == 0);
		}

		CHECK(xnvme_usfs_remove(s, "capi-names/b") == 0);
		CHECK(xnvme_usfs_stat(s, "capi-names/b", &st) == 0 && st.kind == 0);
		CHECK(xnvme_usfs_remove(s, "capi-names/b") == -ENOENT);
		CHECK(strstr(xnvme_usfs_errmsg(), "capi-names/b") != NULL);
		CHECK(xnvme_usfs_remove(s, "capi-names/sub") == -EISDIR);
		CHECK(xnvme_usfs_rmdir(s, "capi-names") == 0);
		CHECK(xnvme_usfs_stat(s, "capi-names/sub", &st) == 0 && st.kind == 0);
	}

	// A directory of more entries than a page, in the order of their names
	{
		char names[512];

		CHECK(xnvme_usfs_mkdir(s, "capi-many") == 0);
		for (int i = 0; i < 11; ++i) {
			char name[32];

			snprintf(name, sizeof(name), "capi-many/d%02d", i);
			CHECK(xnvme_usfs_mkdir(s, name) == 0);
		}
		CHECK(list_all(s, "capi-many", 3, names, sizeof(names)) == 11);
		CHECK(strcmp(names, "d00:2 d01:2 d02:2 d03:2 d04:2 d05:2 d06:2 d07:2 d08:2 d09:2 "
				    "d10:2 ") == 0);
		CHECK(list_all(s, "capi-many", 8, names, sizeof(names)) == 11);
		CHECK(xnvme_usfs_rmdir(s, "capi-many") == 0);
	}

	// The pool, and its members a page at a time
	{
		struct xnvme_usfs_info info = {0};
		struct xnvme_usfs_member m[1];
		uint64_t offset = 0, remaining = 0;
		uint32_t count = 0;
		int bad = 0;

		CHECK(xnvme_usfs_info(s, &info) == 0);
		CHECK(info.nmembers >= 1 && info.block_size > 0 && info.files >= 1);
		do {
			CHECK(xnvme_usfs_members(s, offset, m, 1, &count, &remaining) == 0);
			bad |= count != 1 || !m[0].path[0] || !m[0].size || !m[0].blocks ||
			       m[0].free_blocks > m[0].blocks;
			offset += count;
		} while (remaining && count);
		CHECK(!bad && offset == info.nmembers);
		CHECK(xnvme_usfs_members(s, 0, NULL, 0, &count, &remaining) == 0);
		CHECK(count == 0 && remaining == info.nmembers);
	}

	// Names open in the process: removed, removed with their directory, and renamed onto
	{
		struct xnvme_usfs_file *a1 = NULL, *a2 = NULL, *b1 = NULL, *found = NULL;
		struct xnvme_usfs_stat st;
		char got[8] = {0};
		const struct xnvme_usfs_open_opts *opts = &REPLACE;

		// Removed while open: the handle still reads and writes the file, and the name is
		// free for a new one
		CHECK(xnvme_usfs_open(s, "capi-open/a", opts, &a1) == 0 && a1 != NULL);
		CHECK(a1 && xnvme_usfs_pwrite(a1, "hello", 5, 0) == 5);
		CHECK(xnvme_usfs_remove(s, "capi-open/a") == 0);
		CHECK(xnvme_usfs_stat(s, "capi-open/a", &st) == 0 && st.kind == 0 && st.size == 0);
		CHECK(a1 && xnvme_usfs_pwrite(a1, "!", 1, 5) == 1);
		CHECK(a1 && xnvme_usfs_pread(a1, got, 6, 0) == 6 && memcmp(got, "hello!", 6) == 0);
		CHECK(xnvme_usfs_open(s, "capi-open/a", NULL, &a2) == -ENOENT && a2 == NULL);
		CHECK(xnvme_usfs_open(s, "capi-open/a", &CREATE, &a2) == 0 && a2 != NULL);
		CHECK(a2 && a2 != a1 && xnvme_usfs_size(a2) == 0);
		CHECK(a1 && xnvme_usfs_size(a1) == 6);
		CHECK(a1 && xnvme_usfs_fsync(a1) == 0);
		CHECK(a1 && xnvme_usfs_close(a1) == 0);

		// Renamed onto itself: still found by its name
		CHECK(a2 && xnvme_usfs_pwrite(a2, "aaaa", 4, 0) == 4);
		CHECK(xnvme_usfs_rename(s, "capi-open/a", "capi-open/a") == 0);
		CHECK(xnvme_usfs_stat(s, "capi-open/a", &st) == 0 && st.size == 4);

		// A second file renamed onto the open name: the first handle keeps the file it
		// opened, which no name has any longer, and the second handle's file has the name
		CHECK(xnvme_usfs_open(s, "capi-open/b", opts, &b1) == 0 && b1 != NULL);
		CHECK(b1 && xnvme_usfs_pwrite(b1, "bb", 2, 0) == 2);
		CHECK(xnvme_usfs_rename(s, "capi-open/b", "capi-open/a") == 0);
		CHECK(xnvme_usfs_stat(s, "capi-open/b", &st) == 0 && st.kind == 0);
		CHECK(xnvme_usfs_stat(s, "capi-open/a", &st) == 0 && st.kind == XNVME_USFS_KIND_FILE &&
		      st.size == 2);
		CHECK(a2 && xnvme_usfs_pwrite(a2, "A", 1, 4) == 1 && xnvme_usfs_size(a2) == 5);
		CHECK(a2 && xnvme_usfs_pread(a2, got, 5, 0) == 5 && memcmp(got, "aaaaA", 5) == 0);
		CHECK(b1 && xnvme_usfs_pwrite(b1, "B", 1, 2) == 1);
		// The size of the name is that of the file open under it, not yet synced
		CHECK(xnvme_usfs_stat(s, "capi-open/a", &st) == 0 && st.size == 3);
		CHECK(xnvme_usfs_open(s, "capi-open/a", NULL, &found) == 0 && found != NULL);
		CHECK(found && xnvme_usfs_pread(found, got, 8, 0) == 3 &&
		      memcmp(got, "bbB", 3) == 0);
		CHECK(found && xnvme_usfs_close(found) == 0);
		CHECK(a2 && xnvme_usfs_close(a2) == 0);
		CHECK(b1 && xnvme_usfs_fsync(b1) == 0);
		CHECK(b1 && xnvme_usfs_close(b1) == 0);
		found = NULL;
		CHECK(xnvme_usfs_open(s, "capi-open/a", NULL, &found) == 0 && found != NULL);
		CHECK(found && xnvme_usfs_pread(found, got, 8, 0) == 3 &&
		      memcmp(got, "bbB", 3) == 0);

		// Removed with its directory while open: the name is gone, for xnvme_usfs_stat() and
		// xnvme_usfs_open() too, and the handle still reads the file
		CHECK(xnvme_usfs_rmdir(s, "capi-open") == 0);
		CHECK(xnvme_usfs_stat(s, "capi-open/a", &st) == 0 && st.kind == 0 && st.size == 0);
		a1 = NULL;
		CHECK(xnvme_usfs_open(s, "capi-open/a", NULL, &a1) == -ENOENT && a1 == NULL);
		CHECK(found && xnvme_usfs_pread(found, got, 8, 0) == 3 &&
		      memcmp(got, "bbB", 3) == 0);
		CHECK(found && xnvme_usfs_close(found) == 0);
	}

	// The version of a file: the same while nothing writes, another after every way to change the
	// contents, by this client or another, and never one that a file had before
	{
		const char *name = "capi-version/a", *other = "capi-version/b";
		struct xnvme_usfs_session *t = NULL;
		struct xnvme_usfs_file *v = NULL, *w = NULL;
		struct xnvme_usfs_req *r = NULL;
		size_t n = 8 * MIB;
		unsigned char *buf = malloc(n);
		uint64_t seen, now;

		memset(buf, 0x11, n);
		CHECK(xnvme_usfs_connect(argv[1], dir, NULL, homi ? (uint32_t)strtoul(homi, NULL, 10) : 0, &t) == 0);
		CHECK(xnvme_usfs_mkdir(s, "capi-version") == 0);
		CHECK(version_of(s, "capi-version") == 0 && version_of(s, name) == 0);
		CHECK(xnvme_usfs_open(s, name, &REPLACE, &w) == 0);
		CHECK(w && xnvme_usfs_pwrite(w, buf, n, 0) == (ssize_t)n);
		CHECK(w && xnvme_usfs_fsync(w) == 0);
		CHECK(w && xnvme_usfs_close(w) == 0);

		// Opened, read, synced and closed without a write, by either client
		seen = version_of(s, name);
		CHECK(seen != 0);
		CHECK(xnvme_usfs_open(s, name, NULL, &v) == 0);
		CHECK(version_of(s, name) == seen);
		CHECK(v && xnvme_usfs_pread(v, buf, 4096, 0) == 4096);
		CHECK(v && xnvme_usfs_fsync(v) == 0);
		CHECK(version_of(s, name) == seen && version_of(t, name) == seen);
		CHECK(v && xnvme_usfs_close(v) == 0);
		CHECK(xnvme_usfs_open(t, name, NULL, &w) == 0);
		CHECK(version_of(t, name) == seen);

		// Overwritten in place by another client, which closes without a sync: the server receives
		// no size and no blocks that differ
		CHECK(w && xnvme_usfs_pwrite(w, "x", 1, 5) == 1);
		now = version_of(s, name);
		CHECK(now != seen);
		seen = now;
		CHECK(w && xnvme_usfs_pwrite(w, "y", 1, 5) == 1);
		CHECK(w && xnvme_usfs_close(w) == 0);
		now = version_of(s, name);
		CHECK(now != seen);
		seen = now;

		// Written in this session, each write after the version was read
		CHECK(xnvme_usfs_open(s, name, NULL, &v) == 0);
		CHECK(version_of(s, name) == seen);
		for (int i = 0; i < 3; i++) {
			// In place, across the end, and an append held in memory
			CHECK(v && xnvme_usfs_pwrite(v, "abcd", 4, i == 0 ? 0 : n - 2 + (i == 2) * 4) == 4);
			now = version_of(s, name);
			CHECK(now != seen && version_of(s, name) == now);
			seen = now;
		}

		// A write in flight while the version is read may land after a read that follows. A write can
		// also be done when xnvme_usfs_submit() returns, so this writes until one is not
		CHECK(xnvme_usfs_req_new(&r) == 0);
		int done = 1;
		for (int i = 0; i < 100 && done; i++) {
			CHECK(v && r && xnvme_usfs_submit(v, r, 1, buf, n / 2, 0) == 0);
			CHECK(r && xnvme_usfs_poll(r, &done) == 0);
			seen = version_of(s, name);
			CHECK(r && xnvme_usfs_wait(r) == (ssize_t)(n / 2));
		}
		CHECK(!done);
		now = version_of(s, name);
		CHECK(now != seen && version_of(s, name) == now);
		seen = now;
		xnvme_usfs_req_free(r);

		// Truncated, to a smaller and to a larger size
		CHECK(v && xnvme_usfs_ftruncate(v, 4096) == 0);
		now = version_of(s, name);
		CHECK(now != seen);
		seen = now;
		CHECK(v && xnvme_usfs_ftruncate(v, 8192) == 0);
		CHECK(version_of(s, name) != seen);
		CHECK(v && xnvme_usfs_close(v) == 0);

		// Renamed, the file keeps its version; a new file under the old name has another
		seen = version_of(s, name);
		CHECK(xnvme_usfs_rename(s, name, other) == 0);
		CHECK(version_of(s, name) == 0 && version_of(s, other) == seen);
		CHECK(xnvme_usfs_open(s, name, &CREATE, &v) == 0);
		CHECK(v && xnvme_usfs_close(v) == 0);
		CHECK(version_of(s, name) != 0 && version_of(s, name) != seen);
		// Truncated by its open
		seen = version_of(s, other);
		CHECK(xnvme_usfs_open(t, other, &REPLACE, &w) == 0);
		CHECK(w && xnvme_usfs_close(w) == 0);
		CHECK(version_of(s, other) != seen);

		CHECK(xnvme_usfs_rmdir(s, "capi-version") == 0);
		xnvme_usfs_disconnect(t);
		free(buf);
	}

	// The pool's cache, where the server has one: a second small read of a range comes from the cache, a read of
	// more than the cache's 'fill_max' does not fill it, a read through a
	// handle opened with 'uncached' neither looks in it nor fills it, and a read after another client
	// overwrote, truncated and grew the file returns what that client left, since all of a pool's clients share the
	// cache. Without a cache the reads return the same and nothing counts
	{
		struct xnvme_usfs_session *t = NULL;
		struct xnvme_usfs_file *w = NULL, *r = NULL;
		struct xnvme_usfs_cache before, after;
		size_t n = 3 * MIB;
		// Not a multiple of a page, so the cache reads the pages around the range
		uint64_t at = 4096 + 100;
		unsigned char *x = malloc(n), *y = malloc(n);
		int same;

		memset(x, 0x11, n);
		CHECK(xnvme_usfs_open(s, "capi/cache", &REPLACE, &w) == 0);
		CHECK(w && xnvme_usfs_pwrite(w, x, n, 0) == (ssize_t)n);
		CHECK(w && xnvme_usfs_close(w) == 0);

		CHECK(xnvme_usfs_cache(s, &before) == 0);
		CHECK(xnvme_usfs_open(s, "capi/cache", NULL, &r) == 0);
		for (int pass = 0; pass < 2; pass++) {
			memset(y, 0, n);
			CHECK(r && read_small(r, y, at, n - at));
			CHECK(memcmp(y, x, n - at) == 0);
		}
		CHECK(r && xnvme_usfs_close(r) == 0);
		CHECK(xnvme_usfs_cache(s, &after) == 0);
		if (before.nbytes) {
			CHECK(before.page >= 4096 && after.misses > before.misses && after.hits > before.hits);
			CHECK(before.fill_max == 0 || before.fill_max >= 65536);
			// 'xnvme usfs drop-cache' empties the cache, so the next read misses and hits nothing
			char drop[300];
			snprintf(drop, sizeof(drop), "xnvme usfs drop-cache '%s'", argv[1]);
			CHECK(system(drop) == 0);
			CHECK(xnvme_usfs_cache(s, &before) == 0);
			CHECK(xnvme_usfs_open(s, "capi/cache", NULL, &r) == 0);
			CHECK(r && xnvme_usfs_pread(r, y, n - at, at) == (ssize_t)(n - at));
			CHECK(memcmp(y, x, n - at) == 0);
			CHECK(r && xnvme_usfs_close(r) == 0);
			CHECK(xnvme_usfs_cache(s, &after) == 0);
			CHECK(after.misses > before.misses && after.hits == before.hits);
			// A read of more than 'fill_max' bytes, a scan, misses again, since it does not fill the cache, and so
			// does a small read of the range it read; the second small read hits
			if (after.fill_max && after.fill_max + after.page <= n) {
				uint64_t big = after.fill_max + after.page;

				CHECK(system(drop) == 0);
				CHECK(xnvme_usfs_open(s, "capi/cache", NULL, &r) == 0);
				CHECK(xnvme_usfs_cache(s, &before) == 0);
				for (int pass = 0; pass < 2; pass++) {
					CHECK(r && xnvme_usfs_pread(r, y, big, 0) == (ssize_t)big);
					CHECK(memcmp(y, x, big) == 0);
				}
				CHECK(xnvme_usfs_cache(s, &after) == 0);
				CHECK(after.hits == before.hits && after.misses >= before.misses + 2);
				for (int pass = 0; pass < 2; pass++) {
					CHECK(r && xnvme_usfs_pread(r, y, 4096, 0) == 4096);
				}
				CHECK(xnvme_usfs_cache(s, &before) == 0);
				CHECK(before.hits == after.hits + 1 && before.misses == after.misses + 1);
				CHECK(r && xnvme_usfs_close(r) == 0);
			}
		} else {
			CHECK(after.page == 0 && after.hits == 0 && after.misses == 0);
		}

		CHECK(xnvme_usfs_cache(s, &before) == 0);
		CHECK(xnvme_usfs_open(s, "capi/cache", &(struct xnvme_usfs_open_opts){.uncached = 1}, &r) == 0);
		memset(y, 0, n);
		CHECK(r && xnvme_usfs_pread(r, y, n - at, at) == (ssize_t)(n - at));
		CHECK(memcmp(y, x, n - at) == 0);
		CHECK(r && xnvme_usfs_close(r) == 0);
		CHECK(xnvme_usfs_cache(s, &after) == 0);
		CHECK(after.hits == before.hits && after.misses == before.misses);

		// The cache holds the file's pages before the other client's writes, so that a stale page would show
		CHECK(xnvme_usfs_open(s, "capi/cache", NULL, &r) == 0);
		CHECK(r && read_small(r, y, 0, n));
		CHECK(r && xnvme_usfs_close(r) == 0);

		// Another client writes 0x22 over a MiB from 'at', truncates the file to 2 MiB and grows it back, so the
		// last MiB reads as zeros
		CHECK(xnvme_usfs_connect(argv[1], dir, NULL, homi ? (uint32_t)strtoul(homi, NULL, 10) : 0, &t) == 0);
		memset(y, 0x22, MIB);
		CHECK(t && xnvme_usfs_open(t, "capi/cache", NULL, &w) == 0);
		CHECK(w && xnvme_usfs_pwrite(w, y, MIB, at) == (ssize_t)MIB);
		CHECK(w && xnvme_usfs_ftruncate(w, 2 * MIB) == 0);
		CHECK(w && xnvme_usfs_ftruncate(w, n) == 0);
		CHECK(w && xnvme_usfs_close(w) == 0);
		xnvme_usfs_disconnect(t);

		memset(x, 0x11, n);
		memset(x + at, 0x22, MIB);
		memset(x + 2 * MIB, 0, n - 2 * MIB);
		CHECK(xnvme_usfs_open(s, "capi/cache", NULL, &r) == 0);
		memset(y, 0x33, n);
		CHECK(r && xnvme_usfs_pread(r, y, n, 0) == (ssize_t)n);
		same = memcmp(y, x, n) == 0;
		CHECK(same);
		CHECK(r && xnvme_usfs_close(r) == 0);
		CHECK(xnvme_usfs_remove(s, "capi/cache") == 0);
		CHECK(xnvme_usfs_cache(s, NULL) == -EINVAL);
		free(x);
		free(y);
	}

	// A backend there is none of, and arguments that are NULL
	{
		struct xnvme_usfs_session *t = (struct xnvme_usfs_session *)s;
		struct xnvme_usfs_file *none = (struct xnvme_usfs_file *)s;
		struct xnvme_usfs_stat st;
		uint64_t rem = 0, ver = 0;
		uint32_t cnt = 0;
		char got_path[512];

		CHECK(xnvme_usfs_connect(argv[1], dir, "nope", 0, &t) == -ENOTSUP && t == NULL);
		CHECK(strstr(xnvme_usfs_errmsg(), "'nope'") != NULL);

		// A connection the server refuses is closed: the next descriptor has the number it had before
		{
			char other[512];
			int first = open("/dev/null", O_RDONLY), next;

			close(first);
			snprintf(other, sizeof(other), "%s/other.sock", dir);
			unlink(other);
			snprintf(got_path, sizeof(got_path), "%s/%s.sock", dir, argv[1]);
			CHECK(symlink(got_path, other) == 0);
			CHECK(xnvme_usfs_connect("other", dir, NULL, homi ? (uint32_t)strtoul(homi, NULL, 10) : 0, &t) < 0);
			CHECK(unlink(other) == 0);
			next = open("/dev/null", O_RDONLY);
			CHECK(next == first);
			close(next);
		}

		CHECK(xnvme_usfs_connect(NULL, dir, NULL, 0, &t) == -EINVAL);
		CHECK(strstr(xnvme_usfs_errmsg(), "xnvme_usfs_connect: 'pool' is NULL") != NULL);
		CHECK(xnvme_usfs_connect(argv[1], NULL, NULL, 0, &t) == -EINVAL);
		CHECK(xnvme_usfs_connect(argv[1], dir, NULL, 0, NULL) == -EINVAL);
		CHECK(xnvme_usfs_open(s, NULL, NULL, &none) == -EINVAL && none == NULL);
		CHECK(xnvme_usfs_open(s, "capi/data", NULL, NULL) == -EINVAL);
		CHECK(xnvme_usfs_stat(s, NULL, &st) == -EINVAL);
		CHECK(xnvme_usfs_stat(s, "capi/data", NULL) == -EINVAL);
		CHECK(xnvme_usfs_list(s, NULL, 0, NULL, 0, &cnt, &rem, &ver) == -EINVAL);
		CHECK(xnvme_usfs_list(s, "", 0, NULL, 0, NULL, &rem, &ver) == -EINVAL);
		CHECK(xnvme_usfs_list(s, "", 0, NULL, 0, &cnt, NULL, &ver) == -EINVAL);
		CHECK(xnvme_usfs_list(s, "", 0, NULL, 0, &cnt, &rem, NULL) == -EINVAL);
		CHECK(xnvme_usfs_members(s, 0, NULL, 1, &cnt, &rem) == -EINVAL);
		CHECK(xnvme_usfs_mkdir(s, NULL) == -EINVAL);
		CHECK(xnvme_usfs_rmdir(s, NULL) == -EINVAL);
		CHECK(xnvme_usfs_remove(s, NULL) == -EINVAL);
		CHECK(xnvme_usfs_rename(s, NULL, "capi/x") == -EINVAL);
		CHECK(xnvme_usfs_rename(s, "capi/data", NULL) == -EINVAL);
		CHECK(strstr(xnvme_usfs_errmsg(), "xnvme_usfs_rename: 'to' is NULL") != NULL);
		CHECK(xnvme_usfs_info(s, NULL) == -EINVAL);
	}

	// A sync commits an open that created or truncated the file, and a write that was in flight at
	// the last sync, each of which advances the table's generation
	{
		struct xnvme_usfs_file *g = NULL;
		struct xnvme_usfs_req *req = NULL;
		unsigned char *mib = calloc(1, MIB);
		uint64_t gen = generation_of(s);

		CHECK(xnvme_usfs_open(s, "capi/synced", &CREATE, &g) == 0);
		CHECK(g && xnvme_usfs_fsync(g) == 0);
		CHECK(generation_of(s) > gen);
		CHECK(g && xnvme_usfs_pwrite(g, mib, MIB, 0) == MIB);
		CHECK(g && xnvme_usfs_close(g) == 0);
		CHECK(xnvme_usfs_open(s, "capi/synced", &REPLACE, &g) == 0);
		gen = generation_of(s);
		CHECK(g && xnvme_usfs_fsync(g) == 0);
		CHECK(generation_of(s) > gen);
		gen = generation_of(s);
		CHECK(g && xnvme_usfs_fsync(g) == 0);
		CHECK(generation_of(s) == gen);

		// So does the first sync of a handle, for what an earlier one wrote and closed without a sync
		CHECK(g && xnvme_usfs_pwrite(g, mib, MIB, 0) == MIB);
		CHECK(g && xnvme_usfs_close(g) == 0);
		CHECK(xnvme_usfs_open(s, "capi/synced", NULL, &g) == 0);
		gen = generation_of(s);
		CHECK(g && xnvme_usfs_fsync(g) == 0);
		CHECK(generation_of(s) > gen);
		CHECK(g && xnvme_usfs_ftruncate(g, 0) == 0);

		// A write of no bytes past the end leaves the size
		CHECK(g && xnvme_usfs_pwrite(g, mib, 0, 5000) == 0);
		CHECK(g && xnvme_usfs_size(g) == 0);

		CHECK(g && xnvme_usfs_pwrite(g, mib, MIB, 0) == MIB);
		CHECK(xnvme_usfs_req_new(&req) == 0);
		// The drive may complete a write before the first sync begins, which then covers it and leaves the
		// second nothing to commit, so this repeats until a write was in flight
		for (int i = 0, committed = 0; i < 1000 && !committed; i++) {
			CHECK(g && xnvme_usfs_submit(g, req, 1, mib, MIB, 0) == 0);
			CHECK(g && xnvme_usfs_fsync(g) == 0);
			CHECK(xnvme_usfs_wait(req) == MIB);
			gen = generation_of(s);
			CHECK(g && xnvme_usfs_fsync(g) == 0);
			committed = generation_of(s) > gen;
			CHECK(committed || i < 999);
		}
		xnvme_usfs_req_free(req);
		CHECK(g && xnvme_usfs_close(g) == 0);
		CHECK(xnvme_usfs_remove(s, "capi/synced") == 0);
		free(mib);
	}

	// An open that meets the close of the file's last handle finds what that handle left
	{
		struct race r = {.s = s, .rounds = 5000};
		struct xnvme_usfs_stat st = {0};
		pthread_t thread;
		char bytes[3000];
		int lost = 0;

		memset(bytes, 'x', sizeof(bytes));
		pthread_barrier_init(&r.start, NULL, 2);
		pthread_barrier_init(&r.stop, NULL, 2);
		CHECK(pthread_create(&thread, NULL, reopen, &r) == 0);
		for (int i = 0; i < r.rounds; i++) {
			struct xnvme_usfs_file *g = NULL;

			CHECK(xnvme_usfs_open(s, "capi/race", &REPLACE, &g) == 0);
			CHECK(g && xnvme_usfs_pwrite(g, bytes, 3000, 0) == 3000);
			pthread_barrier_wait(&r.start);
			spin((i * 104729) % 3000);
			CHECK(g && xnvme_usfs_close(g) == 0);
			pthread_barrier_wait(&r.stop);
			CHECK(xnvme_usfs_stat(s, "capi/race", &st) == 0);
			lost += st.size != 3000;
		}
		CHECK(pthread_join(thread, NULL) == 0);
		CHECK(!lost);
		CHECK(!r.wrong);
		CHECK(xnvme_usfs_remove(s, "capi/race") == 0);
	}

	// An open that meets the rename or the removal of its name gets the old file or a new one, and the names
	// lead to the same files afterwards
	{
		struct race r = {.s = s, .rounds = 200};
		int wrong = 0, made = 0;
		pthread_t thread;

		pthread_barrier_init(&r.start, NULL, 2);
		pthread_barrier_init(&r.stop, NULL, 2);
		CHECK(pthread_create(&thread, NULL, create_again, &r) == 0);
		for (int i = 0; i < r.rounds; i++) {
			struct xnvme_usfs_file *g = NULL;
			char got[4] = {0};

			CHECK(xnvme_usfs_open(s, "capi/from", &REPLACE, &g) == 0);
			CHECK(g && xnvme_usfs_pwrite(g, "old!", 4, 0) == 4);
			CHECK(g && xnvme_usfs_close(g) == 0);
			pthread_barrier_wait(&r.start);
			if (i % 2) {
				CHECK(xnvme_usfs_rename(s, "capi/from", "capi/to") == 0);
			} else {
				CHECK(xnvme_usfs_remove(s, "capi/from") == 0);
			}
			pthread_barrier_wait(&r.stop);
			if (i % 2) {
				g = NULL;
				CHECK(xnvme_usfs_open(s, "capi/to", NULL, &g) == 0);
				wrong += !g || xnvme_usfs_pread(g, got, 4, 0) != 4 || memcmp(got, "old!", 4);
				CHECK(g && xnvme_usfs_close(g) == 0);
			}
			if (r.f) {
				made++;
				g = NULL;
				CHECK(xnvme_usfs_open(s, "capi/from", NULL, &g) == 0);
				wrong += !g || xnvme_usfs_size(g) != 3;
				CHECK(g && xnvme_usfs_close(g) == 0);
				CHECK(xnvme_usfs_close(r.f) == 0);
			}
		}
		CHECK(pthread_join(thread, NULL) == 0);
		CHECK(made);
		CHECK(!wrong);
		CHECK(!r.wrong);
		xnvme_usfs_remove(s, "capi/from");
		CHECK(xnvme_usfs_remove(s, "capi/to") == 0);
	}

	// Names of the full length; test_trace reads the line that the rename leaves in the trace
	{
		char from[XNVME_USFS_NAME_MAX + 1], to[XNVME_USFS_NAME_MAX + 1];
		struct xnvme_usfs_file *g = NULL;

		memset(from, 'a', sizeof(from) - 1);
		memset(to, 'b', sizeof(to) - 1);
		from[sizeof(from) - 1] = to[sizeof(to) - 1] = '\0';
		CHECK(xnvme_usfs_open(s, from, &REPLACE, &g) == 0);
		CHECK(g && xnvme_usfs_close(g) == 0);
		CHECK(xnvme_usfs_rename(s, from, to) == 0);
		CHECK(xnvme_usfs_remove(s, to) == 0);
	}

	// A write past the end that ends inside a block, and an append after it from another thread,
	// both keep their bytes in that block
	{
		uint64_t bs = xnvme_usfs_lba_size(s), n = bs + bs / 2 + 3;
		struct race r = {.s = s, .end = bs + n, .rounds = 2000};
		char *first = malloc(2 * bs), *over = malloc(n), *got = malloc(3 * bs);
		pthread_t thread;
		int wrong = 0;

		memset(first, 'o', 2 * bs);
		CHECK(xnvme_usfs_open(s, "capi/tail", &REPLACE, &r.f) == 0);
		pthread_barrier_init(&r.start, NULL, 2);
		pthread_barrier_init(&r.stop, NULL, 2);
		CHECK(pthread_create(&thread, NULL, append_at_end, &r) == 0);
		for (int i = 0; i < r.rounds; i++) {
			memset(over, 'a' + i % 26, n);
			CHECK(xnvme_usfs_ftruncate(r.f, 0) == 0);
			CHECK(xnvme_usfs_pwrite(r.f, first, 2 * bs, 0) == (ssize_t)(2 * bs));
			pthread_barrier_wait(&r.start);
			CHECK(xnvme_usfs_pwrite(r.f, over, n, bs) == (ssize_t)n);
			pthread_barrier_wait(&r.stop);
			CHECK(xnvme_usfs_fsync(r.f) == 0);
			memset(got, 0, 3 * bs);
			wrong += xnvme_usfs_pread(r.f, got, 3 * bs, 0) != (ssize_t)(r.end + 10) ||
				 memcmp(got, first, bs) || memcmp(got + bs, over, n) ||
				 memcmp(got + r.end, "0123456789", 10);
		}
		CHECK(pthread_join(thread, NULL) == 0);
		CHECK(!wrong);
		CHECK(!r.wrong);
		CHECK(xnvme_usfs_close(r.f) == 0);
		CHECK(xnvme_usfs_remove(s, "capi/tail") == 0);
		free(first);
		free(over);
		free(got);
	}

	// A thread's I/O as it exits, after its thread_local objects are destroyed, reaches the drive
	{
		pthread_t thread;
		struct xnvme_usfs_file *f = NULL;
		char got[8] = {0};

		CHECK(pthread_key_create(&g_io_key, io_at_thread_exit) == 0);
		CHECK(pthread_create(&thread, NULL, io_then_exit, s) == 0);
		CHECK(pthread_join(thread, NULL) == 0);
		CHECK(g_io_checked);
		CHECK(xnvme_usfs_open(s, "capi/exit", NULL, &f) == 0);
		CHECK(f && xnvme_usfs_size(f) == 8);
		CHECK(f && xnvme_usfs_pread(f, got, 8, 0) == 8 && memcmp(got, "liveexit", 8) == 0);
		CHECK(f && xnvme_usfs_close(f) == 0);
		CHECK(xnvme_usfs_remove(s, "capi/exit") == 0);
	}

	// A call that fails as its thread exits leaves its message as any other does
	{
		pthread_t thread;

		CHECK(xnvme_usfs_info(s, NULL) == -EINVAL);
		CHECK(pthread_key_create(&g_exit_key, at_thread_exit) == 0);
		CHECK(pthread_create(&thread, NULL, fail_then_exit, NULL) == 0);
		CHECK(pthread_join(thread, NULL) == 0);
		CHECK(g_exit_checked);
		// The message is the thread's own: this thread's is still its last failure
		CHECK(strstr(xnvme_usfs_errmsg(), "xnvme_usfs_info: 'info' is NULL") != NULL);
	}

	xnvme_usfs_req_free(a);
	xnvme_usfs_req_free(b);
	free(out);
	free(in);
	free(ina);
	free(inb);
	xnvme_usfs_disconnect(s);
	if (failures) {
		fprintf(stderr, "xnvme-test-usfs-capi: %d failed\n", failures);
		return 1;
	}
	printf("xnvme-test-usfs-capi: ok\n");
	return 0;
}
