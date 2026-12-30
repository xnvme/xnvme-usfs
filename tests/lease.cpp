// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// A write that fails because the pool has too few extents, after the server leased a first batch of them, leaves the
// rest of a sparse file reading as zeros and not what an earlier file wrote. Run beside the server of an empty pool with
// more than 6000 extents, with XNVME_USFS_SOCKET_DIR and XNVME_USFS_HOMI_ID set.
//
//   xnvme-test-usfs-lease POOL

#include "error.hpp"
#include "session.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace xnvme_usfs;

//! More than MAX_LEASE, so that the lease of the file's extents takes two requests, of which the second fails
static constexpr uint64_t FREE = 6000;
static_assert(FREE > MAX_LEASE);

static uint64_t FreeExtents(Client &c) {
	uint64_t n = 0;
	for (auto f : c.Info().free_extents) {
		n += f;
	}
	return n;
}

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] xnvme-test-usfs-lease POOL\n");
		return 64;
	}
	auto socket = std::string(dir) + "/" + argv[1] + ".sock";
	try {
		Access access;
		access.homi_id = homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0;
		auto session = std::make_shared<Session>(argv[1], socket, access);
		auto &server = session->client;
		OpenOptions create {true, true, false};

		// The first extent of the pool holds 0xaa, and is free again once all but FREE are leased to another file
		std::vector<uint8_t> bytes(session->extent_size, 0xaa);
		auto old = session->Open("old", create);
		old->Write(bytes.data(), bytes.size(), 0);
		old->Sync();
		auto rest = server.Open("rest", create);
		for (uint64_t n; (n = FreeExtents(server)) > FREE - 1;) {
			server.Lease(rest.handle, uint32_t(std::min<uint64_t>(n - (FREE - 1), MAX_LEASE)));
		}
		session->Remove("old");
		old.reset();
		if (FreeExtents(server) != FREE) {
			fprintf(stderr, "xnvme-test-usfs-lease: %llu extents are free, not %llu\n",
			        (unsigned long long)FreeExtents(server), (unsigned long long)FREE);
			return 1;
		}

		auto sparse = session->Open("sparse", create);
		uint64_t size = (FREE + 1000) * session->extent_size;
		sparse->Truncate(size);
		int code = 0;
		try {
			sparse->Write(bytes.data(), 1, size - 1);
		} catch (Error &err) {
			code = err.Code();
		}
		if (code != ENOSPC) {
			fprintf(stderr, "xnvme-test-usfs-lease: the write gave error %d, not ENOSPC\n", code);
			return 1;
		}
		sparse->Read(bytes.data(), bytes.size(), 0);
		if (std::any_of(bytes.begin(), bytes.end(), [](uint8_t b) { return b != 0; })) {
			fprintf(stderr, "xnvme-test-usfs-lease: the file reads what an earlier file wrote\n");
			return 1;
		}
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-lease: %s\n", err.what());
		return 1;
	}
	printf("xnvme-test-usfs-lease: ok\n");
	return 0;
}
