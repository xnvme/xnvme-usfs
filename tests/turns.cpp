// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// One write and one read of two extents, one on each of a pool's two members: the bytes read are those written, and
// while each request runs, neither member has completed more than 33 commands more than the other. That is a queue's
// depth and one command, the most two members taking turns can differ by; a request that starts all of one extent
// before the next puts the first member further ahead, by all of the extent's commands but those in its queue. Run
// beside the server of a pool with two empty members and extents of 64 MiB, with XNVME_USFS_SOCKET_DIR and
// XNVME_USFS_HOMI_ID set, or XNVME_USFS_BACKEND, and with no cache in the server.
//
//   xnvme-test-usfs-turns POOL

#include "error.hpp"
#include "session.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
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

static constexpr uint64_t MOST_AHEAD = 33;

using Count = std::atomic<uint64_t>;

//! Runs 'request', and returns by how many bytes the counts of the two members differed at most meanwhile.
template <class F>
static uint64_t MostAhead(Count &a, Count &b, F request) {
	std::atomic<bool> ready {false}, stop {false};
	uint64_t most = 0;
	uint64_t a0 = a, b0 = b;
	std::thread sampler([&] {
		while (!stop) {
			// The two counts are of one moment only if the first is the same before and after reading the second
			uint64_t before = a - a0;
			uint64_t other = b - b0;
			if (before == a - a0) {
				most = std::max(most, before > other ? before - other : other - before);
			}
			ready = true;
		}
	});
	while (!ready) {
	}
	try {
		request();
	} catch (...) {
		stop = true;
		sampler.join();
		throw;
	}
	stop = true;
	sampler.join();
	return most;
}

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] xnvme-test-usfs-turns POOL\n");
		return 64;
	}
	try {
		Access access;
		access.homi_id = homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0;
		auto session = std::make_shared<Session>(argv[1], std::string(dir) + "/" + argv[1] + ".sock", access);
		auto &m0 = session->MemberOf(MakeExtent(0, 0));
		auto &m1 = session->MemberOf(MakeExtent(1, 0));
		uint64_t extent = session->extent_size;
		uint64_t command = std::max(m0.CommandBytes(), m1.CommandBytes());
		// Fewer commands an extent, and starting one extent before the next would stay within the limit too
		CHECK(extent / command >= 3 * MOST_AHEAD);

		std::vector<uint64_t> words(2 * extent / sizeof(uint64_t));
		for (size_t i = 0; i < words.size(); i++) {
			words[i] = i * 0x9e3779b97f4a7c15ULL;
		}
		auto file = session->Open("turns", OpenOptions{true, true, false});
		uint64_t w0 = m0.stats.write_bytes, w1 = m1.stats.write_bytes;
		uint64_t ahead = MostAhead(m0.stats.write_bytes, m1.stats.write_bytes,
		                           [&] { file->Write(words.data(), 2 * extent, 0); });
		CHECK(m0.stats.write_bytes - w0 == extent);
		CHECK(m1.stats.write_bytes - w1 == extent);
		printf("write: at most %llu of %llu commands ahead\n", (unsigned long long)(ahead / command),
		       (unsigned long long)(extent / command));
		CHECK(ahead <= MOST_AHEAD * command);

		std::fill(words.begin(), words.end(), 0);
		uint64_t r0 = m0.stats.read_bytes, r1 = m1.stats.read_bytes;
		ahead = MostAhead(m0.stats.read_bytes, m1.stats.read_bytes,
		                  [&] { CHECK(file->Read(words.data(), 2 * extent, 0) == 2 * extent); });
		CHECK(m0.stats.read_bytes - r0 == extent);
		CHECK(m1.stats.read_bytes - r1 == extent);
		printf("read: at most %llu of %llu commands ahead\n", (unsigned long long)(ahead / command),
		       (unsigned long long)(extent / command));
		CHECK(ahead <= MOST_AHEAD * command);
		size_t wrong = 0;
		for (size_t i = 0; i < words.size(); i++) {
			wrong += words[i] != i * 0x9e3779b97f4a7c15ULL;
		}
		CHECK(wrong == 0);

		// Cut inside a block at both ends, so the commands are not the ones of the write
		uint64_t from = extent / 2 + 12345, n = extent + 54321;
		std::vector<uint8_t> part(n);
		CHECK(file->Read(part.data(), n, from) == n);
		CHECK(memcmp(part.data(), reinterpret_cast<uint8_t *>(words.data()) + from, n) == 0);
		for (auto &byte : part) {
			byte = uint8_t(~byte);
		}
		file->Write(part.data(), n, from);
		CHECK(file->Read(words.data(), 2 * extent, 0) == 2 * extent);
		CHECK(memcmp(part.data(), reinterpret_cast<uint8_t *>(words.data()) + from, n) == 0);
		wrong = 0;
		auto bytes = reinterpret_cast<uint8_t *>(words.data());
		for (uint64_t i = 0; i < 2 * extent; i++) {
			if (i < from || i >= from + n) {
				uint64_t word = i / 8 * 0x9e3779b97f4a7c15ULL;
				wrong += bytes[i] != reinterpret_cast<uint8_t *>(&word)[i % 8];
			}
		}
		CHECK(wrong == 0);
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-turns: %s\n", err.what());
		return 1;
	}
	if (failures) {
		return 1;
	}
	printf("xnvme-test-usfs-turns: ok\n");
	return 0;
}
