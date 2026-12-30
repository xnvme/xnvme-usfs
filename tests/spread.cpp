// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// The server gives a file extents on every member of the pool, in proportion to the members' sizes: after every lease,
// the shares of their extents that any two members have free differ by at most one extent of the smallest member, until
// the pool is full. Run beside the server of an empty pool of two or more members, of unequal sizes to tell this from
// taking the member with the most free extents, with XNVME_USFS_SOCKET_DIR and XNVME_USFS_HOMI_ID set.
//
//   xnvme-test-usfs-spread POOL

#include "error.hpp"
#include "session.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace xnvme_usfs;

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] xnvme-test-usfs-spread POOL\n");
		return 64;
	}
	try {
		Access access;
		access.homi_id = homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0;
		auto session = std::make_shared<Session>(argv[1], std::string(dir) + "/" + argv[1] + ".sock", access);
		auto &server = session->client;
		auto info = server.Info();
		uint64_t total = 0, smallest = UINT64_MAX;
		for (size_t m = 0; m < info.members.size(); m++) {
			if (info.free_extents[m] != info.members[m].extents) {
				fprintf(stderr, "xnvme-test-usfs-spread: member %zu is not empty\n", m);
				return 1;
			}
			total += info.members[m].extents;
			smallest = std::min(smallest, info.members[m].extents);
		}
		if (info.members.size() < 2) {
			fprintf(stderr, "xnvme-test-usfs-spread: the pool has one member\n");
			return 1;
		}

		auto file = server.Open("spread", OpenOptions{true, true, false});
		for (uint64_t leased = 1; leased <= total; leased++) {
			server.Lease(file.handle, 1);
			info = server.Info();
			double least = 1, most = 0;
			for (size_t m = 0; m < info.members.size(); m++) {
				double share = double(info.free_extents[m]) / double(info.members[m].extents);
				least = std::min(least, share);
				most = std::max(most, share);
			}
			if (most - least > 1.0 / double(smallest) + 1e-9) {
				fprintf(stderr, "xnvme-test-usfs-spread: after %llu of %llu extents, one member has %.3f free and another %.3f\n",
				        (unsigned long long)leased, (unsigned long long)total, most, least);
				return 1;
			}
		}
		int code = 0;
		try {
			server.Lease(file.handle, 1);
		} catch (Error &err) {
			code = err.Code();
		}
		if (code != ENOSPC) {
			fprintf(stderr, "xnvme-test-usfs-spread: a lease from the full pool gave error %d, not ENOSPC\n", code);
			return 1;
		}
		server.Remove("spread");
		server.Close(file.handle, 0);
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-spread: %s\n", err.what());
		return 1;
	}
	printf("xnvme-test-usfs-spread: ok\n");
	return 0;
}
