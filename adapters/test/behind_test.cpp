// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: MIT
//
// The DuckDB adapter's writes behind, on a pool 'xnvme usfs serve' serves: a range written again by another thread
// while the first write is unreaped, read through the overlay and from the drive once both are reaped, the same with
// the first write's thread exiting before it reaps, and a thread exiting whose queues go before its unreaped writes.
// Run beside the server, as with-xnvme-usfs.sh does, with XNVME_USFS_SOCKET_DIR and XNVME_USFS_HOMI_ID set.
//
//   behind_test POOL

#include "xnvme_usfs.hpp"
#include "write_behind.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

using namespace duckdb::xnvme_usfs;

static constexpr uint64_t SLOT = 256 * 1024;
static int failures;

static void Expect(::xnvme::fs::File &file, bool overlay, uint8_t want, const char *what) {
	std::vector<uint8_t> got(SLOT);
	Overlay o(file, SLOT, 0);
	file.Read(got.data(), SLOT, 0);
	if (overlay) {
		o.Apply(got.data());
	}
	for (uint64_t i = 0; i < SLOT; i++) {
		if (got[i] != want) {
			fprintf(stderr, "behind_test: %s: byte %llu is '%c', want '%c'\n", what, (unsigned long long)i, got[i],
			        want);
			failures++;
			return;
		}
	}
}

static void Fill(const std::shared_ptr<::xnvme::fs::File> &file, uint8_t c) {
	std::vector<uint8_t> bytes(SLOT, c);
	WriteBehind(file, bytes.data(), SLOT, 0);
}

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] behind_test POOL\n");
		return 64;
	}
	try {
		auto session =
		    std::make_shared<::xnvme::fs::Session>(argv[1], dir, "", homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0);
		::xnvme_usfs_open_opts opts = {};
		opts.create = 1;
		opts.truncate = 1;
		auto file = session->Open("behind/data", opts);

		Fill(file, 'a');
		std::thread([&]() {
			Fill(file, 'b');
			Reap(true);
		}).join();
		Expect(*file, true, 'b', "rewritten by another thread, the first write unreaped");
		Reap(true);
		Expect(*file, false, 'b', "rewritten by another thread, both reaped");

		// The thread exits only once its write is written over, so it leaves a write to rewrite to the next to reap
		std::atomic<int> step {0};
		std::thread exiting([&]() {
			Fill(file, 'c');
			step = 1;
			while (step != 2) {
			}
		});
		while (step != 1) {
		}
		Fill(file, 'd');
		step = 2;
		exiting.join();
		Reap(true);
		Expect(*file, true, 'd', "rewritten after the first write's thread exited");
		Reap(true);
		Expect(*file, false, 'd', "rewritten after the first write's thread exited, both reaped");
		if (InFlightPast(*file, 0)) {
			fprintf(stderr, "behind_test: a write is in flight after every thread reaped\n");
			failures++;
		}

		// Reaping first makes the thread's list of writes older than its queues, so at its exit the queues go first
		// and the list's last reap finds them gone
		std::thread([&]() {
			Reap(false);
			Fill(file, 'e');
		}).join();
		Reap(true);
		Expect(*file, false, 'e', "written by a thread whose queues went before its writes were reaped");

		// A write behind that a full pool has no extent for fails in the call that makes it, and not in one on another
		// file or, after the thread has exited, nowhere
		auto rest = session->Open("behind/rest", opts);
		auto none = session->Open("behind/none", opts);
		::xnvme_usfs_open_opts again = {};
		// The last byte of a file as large as what is free leases all of it
		auto info = session->Info();
		uint64_t size = 0;
		for (auto &m : info.members) {
			size += m.free_extents * info.pool.extent_size;
		}
		rest->Truncate(size);
		rest->Write("f", 1, size - 1);
		std::thread([&]() {
			try {
				Fill(none, 'g');
				fprintf(stderr, "behind_test: a write behind to a full pool did not fail\n");
				failures++;
			} catch (duckdb::IOException &) { // NOLINT: what the test asks for
			}
			Reap(true);
		}).join();
		try {
			Overlay o(*none, SLOT, 0);
			fprintf(stderr, "behind_test: a read of a range whose write failed did not fail\n");
			failures++;
		} catch (duckdb::IOException &) { // NOLINT: what the test asks for
		}
		Overlay beside(*none, SLOT, SLOT);
		std::weak_ptr<const void> id = none->IdShare();
		none->Close();
		none.reset();
		if (id.expired()) {
			fprintf(stderr, "behind_test: the write that failed does not hold the file's Id()\n");
			failures++;
		}
		none = session->Open("behind/none", again);
		try {
			Overlay o(*none, SLOT, 0);
			fprintf(stderr, "behind_test: a handle opened later does not know of the write that failed\n");
			failures++;
		} catch (duckdb::IOException &) { // NOLINT: what the test asks for
		}
		none->Truncate(0);
		Truncated(*none, 0);
		Overlay emptied(*none, SLOT, 0);
		rest->Close();
		session->Remove("behind/rest");
		Fill(none, 'h');
		Reap(true);
		Expect(*none, true, 'h', "written after a write that failed");

		session->Mkdir("behind/dir");
		auto removed = session->Open("behind/dir/f", opts);
		session->Rmdir("behind/dir");
		session->Mkdir("behind/dir");
		auto made = session->Open("behind/dir/f", opts);
		if (made->Id() == removed->Id()) {
			fprintf(stderr, "behind_test: a file has the Id() of one removed with its directory\n");
			failures++;
		}
	} catch (std::system_error &err) {
		fprintf(stderr, "behind_test: %s\n", err.what());
		return 1;
	}
	if (failures) {
		return 1;
	}
	printf("behind_test: ok\n");
	return 0;
}
