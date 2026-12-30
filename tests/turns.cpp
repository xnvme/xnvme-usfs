// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// One write and one read of an extent on each of a pool's members: the bytes read are those written, and while each
// request runs, no member has completed more than 33 commands more than another. That is a queue's depth and one command,
// the most that members taking turns can differ by; a request that starts all of one extent before the next puts the
// first member further ahead, by all of the extent's commands but those in its queue. Run beside the server of a pool
// with that many members, two or more, all empty, and extents of 64 MiB, with XNVME_USFS_SOCKET_DIR and
// XNVME_USFS_HOMI_ID set, or XNVME_USFS_BACKEND, and with no cache in the server.
//
//   xnvme-test-usfs-turns POOL MEMBERS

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

//! Runs 'request', and returns by how many bytes the counts of any two members differed at most meanwhile.
template <class F>
static uint64_t MostAhead(const std::vector<Count *> &counts, F request) {
	std::atomic<bool> ready {false}, stop {false};
	uint64_t most = 0;
	std::vector<uint64_t> before;
	for (auto *c : counts) {
		before.push_back(*c);
	}
	std::thread sampler([&] {
		while (!stop) {
			// The counts are of one moment only if the first is the same before and after reading the others
			uint64_t first = *counts[0] - before[0];
			uint64_t least = first, highest = first;
			for (size_t i = 1; i < counts.size(); i++) {
				uint64_t n = *counts[i] - before[i];
				least = std::min(least, n);
				highest = std::max(highest, n);
			}
			if (first == *counts[0] - before[0]) {
				most = std::max(most, highest - least);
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
	unsigned n_members = argc == 3 ? unsigned(strtoul(argv[2], nullptr, 10)) : 0;
	if (n_members < 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] xnvme-test-usfs-turns POOL MEMBERS\n");
		return 64;
	}
	try {
		Access access;
		access.homi_id = homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0;
		auto session = std::make_shared<Session>(argv[1], std::string(dir) + "/" + argv[1] + ".sock", access);
		uint64_t extent = session->extent_size, total = n_members * extent, command = 0;
		std::vector<Count *> writes, reads;
		for (unsigned m = 0; m < n_members; m++) {
			auto &member = session->MemberOf(MakeExtent(m, 0));
			writes.push_back(&member.stats.write_bytes);
			reads.push_back(&member.stats.read_bytes);
			command = std::max(command, uint64_t(member.CommandBytes()));
		}
		auto one_extent_each = [&](const std::vector<Count *> &counts, const std::vector<uint64_t> &before) {
			for (size_t m = 0; m < counts.size(); m++) {
				CHECK(*counts[m] - before[m] == extent);
			}
		};
		// Fewer commands an extent, and starting one extent before the next would stay within the limit too
		CHECK(extent / command >= 3 * MOST_AHEAD);

		std::vector<uint64_t> words(total / sizeof(uint64_t));
		for (size_t i = 0; i < words.size(); i++) {
			words[i] = i * 0x9e3779b97f4a7c15ULL;
		}
		auto file = session->Open("turns", OpenOptions{true, true, false});
		std::vector<uint64_t> before;
		for (auto *c : writes) {
			before.push_back(*c);
		}
		uint64_t ahead = MostAhead(writes, [&] { file->Write(words.data(), total, 0); });
		one_extent_each(writes, before);
		printf("write: at most %llu of %llu commands ahead\n", (unsigned long long)(ahead / command),
		       (unsigned long long)(extent / command));
		CHECK(ahead <= MOST_AHEAD * command);

		std::fill(words.begin(), words.end(), 0);
		before.clear();
		for (auto *c : reads) {
			before.push_back(*c);
		}
		ahead = MostAhead(reads, [&] { CHECK(file->Read(words.data(), total, 0) == total); });
		one_extent_each(reads, before);
		printf("read: at most %llu of %llu commands ahead\n", (unsigned long long)(ahead / command),
		       (unsigned long long)(extent / command));
		CHECK(ahead <= MOST_AHEAD * command);
		size_t wrong = 0;
		for (size_t i = 0; i < words.size(); i++) {
			wrong += words[i] != i * 0x9e3779b97f4a7c15ULL;
		}
		CHECK(wrong == 0);

		// Cut inside a block at both ends, so the commands are not the ones of the write
		uint64_t from = extent / 2 + 12345, n = total - extent + 54321;
		std::vector<uint8_t> part(n);
		CHECK(file->Read(part.data(), n, from) == n);
		CHECK(memcmp(part.data(), reinterpret_cast<uint8_t *>(words.data()) + from, n) == 0);
		for (auto &byte : part) {
			byte = uint8_t(~byte);
		}
		file->Write(part.data(), n, from);
		CHECK(file->Read(words.data(), total, 0) == total);
		CHECK(memcmp(part.data(), reinterpret_cast<uint8_t *>(words.data()) + from, n) == 0);
		wrong = 0;
		auto bytes = reinterpret_cast<uint8_t *>(words.data());
		for (uint64_t i = 0; i < total; i++) {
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
