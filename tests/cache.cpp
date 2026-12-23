// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
// SPDX-License-Identifier: BSD-3-Clause
//
// The pool's cache, as Cache maps it in this process and in forked children: a page put in is got back by any process,
// a dropped or cleared page and a page put in with a token older than a drop or a clear are not, eviction keeps each
// page's bytes with its key, and a process that dies holding a shard's lock leaves the shard empty and usable. Needs
// no drive and no server.
//
//   xnvme-test-usfs-cache

#include "cache.hpp"
#include "error.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace xnvme_usfs;

static int failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                 \
			failures++;                                                                                                \
		}                                                                                                              \
	} while (0)

static constexpr uint32_t PAGE = 4096;

//! The bytes a page of 'member' at 'offset' holds in these tests, so that a page got back can be checked by its key.
static void Fill(uint8_t *p, uint32_t member, uint64_t offset) {
	for (uint32_t i = 0; i < PAGE; i += 8) {
		uint64_t v = (uint64_t(member) << 56) ^ (offset + i);
		memcpy(p + i, &v, 8);
	}
}

static bool Holds(Cache &c, uint32_t member, uint64_t offset) {
	std::vector<uint8_t> got(PAGE), want(PAGE);
	uint64_t token;
	if (!c.Get(member, offset, got.data(), 0, PAGE, &token)) {
		return false;
	}
	Fill(want.data(), member, offset);
	if (got != want) {
		fprintf(stderr, "cache: the page of member %u at %llu holds other bytes\n", member, (unsigned long long)offset);
		failures++;
	}
	return true;
}

static void Put(Cache &c, uint32_t member, uint64_t offset) {
	std::vector<uint8_t> p(PAGE);
	Fill(p.data(), member, offset);
	c.Put(member, offset, p.data(), c.Token(member, offset));
}

//! Runs 'body' in a child, which exits with 0 where its checks passed; returns whether it did.
template <class F>
static bool InChild(F body) {
	pid_t pid = fork();
	if (pid == 0) {
		failures = 0;
		body();
		_exit(failures ? 1 : 0);
	}
	int status = 0;
	return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main() {
	// A hung lock fails the test rather than the CI job's time limit
	alarm(60);

	bool refused = false;
	try {
		Cache::Create(Cache::MIN_PAGES * PAGE - 1, PAGE);
	} catch (Error &e) {
		refused = e.Code() == EINVAL;
	}
	CHECK(refused);

	int fd = Cache::Create(1 << 20, PAGE);
	Cache c(fd);
	CHECK(c.Page() == PAGE);
	// Without a fill limit every read fills; with one, a read of more bytes does not, and each mapping reads the limit
	CHECK(c.FillMax() == 0 && c.Fills(UINT64_MAX));
	{
		int limited = Cache::Create(1 << 20, PAGE, 8 * PAGE);
		Cache l(limited);
		Cache again(limited);
		CHECK(l.FillMax() == 8 * PAGE && again.FillMax() == 8 * PAGE);
		CHECK(l.Fills(1) && l.Fills(8 * PAGE) && !l.Fills(8 * PAGE + 1));
		close(limited);
	}
	CHECK(c.Bytes() > 0 && c.Bytes() <= (1 << 20));
	uint64_t pages = c.Bytes() / PAGE;

	// Put, then got whole and in part; another member's page at the same offset is another page
	Put(c, 0, 8 * PAGE);
	CHECK(Holds(c, 0, 8 * PAGE));
	CHECK(!Holds(c, 1, 8 * PAGE));
	{
		uint8_t part[100], want[PAGE];
		uint64_t token;
		Fill(want, 0, 8 * PAGE);
		CHECK(c.Get(0, 8 * PAGE, part, 1000, sizeof(part), &token) && memcmp(part, want + 1000, sizeof(part)) == 0);
	}

	// A drop of any byte of a page removes it, and a token taken before a drop puts nothing in
	Put(c, 0, 9 * PAGE);
	c.Drop(0, 9 * PAGE + PAGE - 1, 1);
	CHECK(!Holds(c, 0, 9 * PAGE));
	CHECK(Holds(c, 0, 8 * PAGE));
	{
		std::vector<uint8_t> p(PAGE);
		Fill(p.data(), 0, 10 * PAGE);
		uint64_t token = c.Token(0, 10 * PAGE);
		c.Drop(0, 10 * PAGE, PAGE);
		c.Put(0, 10 * PAGE, p.data(), token);
		CHECK(!Holds(c, 0, 10 * PAGE));
	}
	// A drop of a range of many pages removes them all
	for (uint64_t i = 100; i < 140; i++) {
		Put(c, 0, i * PAGE);
	}
	c.Drop(0, 100 * PAGE + 1, 39 * PAGE);
	for (uint64_t i = 100; i < 140; i++) {
		CHECK(!Holds(c, 0, i * PAGE));
	}

	// The cache is the same memory in another process: a child sees the parent's page and puts in and drops pages
	// the parent sees
	CHECK(InChild([&]() {
		Cache child(fd);
		CHECK(Holds(child, 0, 8 * PAGE));
		Put(child, 2, 5 * PAGE);
		child.Drop(0, 8 * PAGE, PAGE);
	}));
	CHECK(Holds(c, 2, 5 * PAGE));
	CHECK(!Holds(c, 0, 8 * PAGE));

	// A child that dies holding a shard's lock: the next lock of the shard empties it and goes on. The child keeps the
	// cache mapped as it exits, as a process that crashes does, so that the kernel can mark the lock's owner dead
	CHECK(InChild([&]() { (new Cache(fd))->HoldForTest(2, 5 * PAGE); }));
	CHECK(!Holds(c, 2, 5 * PAGE));
	Put(c, 2, 5 * PAGE);
	CHECK(Holds(c, 2, 5 * PAGE));

	// Twice as many pages as the cache holds: what it keeps holds the bytes of its key, and it keeps at most its size
	for (uint64_t i = 0; i < 2 * pages; i++) {
		Put(c, 3, i * PAGE);
	}
	uint64_t held = 0;
	for (uint64_t i = 0; i < 2 * pages; i++) {
		held += Holds(c, 3, i * PAGE);
	}
	CHECK(held > 0 && held <= pages);

	// Clear removes every page, and a token from before it puts nothing in
	{
		Put(c, 5, 0);
		std::vector<uint8_t> p(PAGE);
		Fill(p.data(), 5, PAGE);
		uint64_t token = c.Token(5, PAGE);
		c.Clear();
		c.Put(5, PAGE, p.data(), token);
		CHECK(!Holds(c, 5, 0) && !Holds(c, 5, PAGE));
		Put(c, 5, 0);
		CHECK(Holds(c, 5, 0));
	}

	// Threads that put in, get and drop the same pages at once, as a pool's clients do
	{
		std::atomic<int> bad {0};
		std::vector<std::thread> threads;
		for (int t = 0; t < 4; t++) {
			threads.emplace_back([&, t]() {
				std::vector<uint8_t> p(PAGE), want(PAGE);
				for (uint64_t i = 0; i < 20000; i++) {
					uint64_t offset = (i * 7 + uint64_t(t)) % (pages / 2) * PAGE;
					uint64_t token;
					if (c.Get(4, offset, p.data(), 0, PAGE, &token)) {
						Fill(want.data(), 4, offset);
						bad += p != want;
					} else if (i % 5 == 0) {
						c.Drop(4, offset, PAGE);
					} else {
						Fill(p.data(), 4, offset);
						c.Put(4, offset, p.data(), token);
					}
				}
			});
		}
		for (auto &t : threads) {
			t.join();
		}
		CHECK(bad == 0);
	}
	close(fd);

	if (failures) {
		fprintf(stderr, "cache: %d checks failed\n", failures);
		return 1;
	}
	printf("cache: all checks passed\n");
	return 0;
}
