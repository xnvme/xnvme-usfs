// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// A client whose server is gone: it leases extents, prints "ready", and waits for a line on stdin, before which the
// server is killed and another is started. The new server may have leased the extents to another client, so every read,
// write, sync and truncate must then fail with ENOTCONN. Before that, a large write whose connection closes while it is
// submitted must fail as well. Run beside the server, with XNVME_USFS_SOCKET_DIR and
// XNVME_USFS_HOMI_ID set.
//
//   xnvme-test-usfs-orphan POOL

#include "error.hpp"
#include "session.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <vector>

using namespace xnvme_usfs;

static int failures;

template <class F>
static void MustFail(const char *what, F call) {
	int code = 0;
	try {
		call();
	} catch (Error &err) {
		code = err.Code();
	}
	if (code != ENOTCONN) {
		fprintf(stderr, "xnvme-test-usfs-orphan: %s gave error %d, not ENOTCONN\n", what, code);
		failures++;
	}
}

//! Shuts down this process's connections to the server's socket at 'path', as the server's exit does.
static void Disconnect(const std::string &path) {
	for (int fd = 0; fd < 1024; fd++) {
		sockaddr_un peer = {};
		socklen_t len = sizeof(peer);
		if (getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &len) == 0 && peer.sun_family == AF_UNIX &&
		    path == peer.sun_path) {
			shutdown(fd, SHUT_RDWR);
		}
	}
}

//! Whether a write of extents the client holds fails when its connection closes while it is submitted.
static bool StopsInTheMiddle(const char *pool, const std::string &path, const Access &access) {
	auto session = std::make_shared<Session>(pool, path, access);
	std::vector<uint8_t> bytes(64 * session->extent_size, 0xa5);
	auto large = session->Open("orphan/large", OpenOptions {true, true, false});
	large->Write(bytes.data(), bytes.size(), 0);
	std::atomic<bool> started {false};
	int code = 0;
	std::thread writer([&] {
		started = true;
		try {
			large->Write(bytes.data(), bytes.size(), 0);
		} catch (Error &err) {
			code = err.Code();
		}
	});
	while (!started) {
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(1));
	Disconnect(path);
	writer.join();
	return code == ENOTCONN;
}

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] xnvme-test-usfs-orphan POOL\n");
		return 64;
	}
	try {
		Access access;
		access.homi_id = homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0;
		auto path = std::string(dir) + "/" + argv[1] + ".sock";
		// A fast drive may take the whole write before the connection closes
		bool stopped = false;
		for (int i = 0; i < 20 && !stopped; i++) {
			stopped = StopsInTheMiddle(argv[1], path, access);
		}
		if (!stopped) {
			fprintf(stderr, "xnvme-test-usfs-orphan: a write went on after its connection closed\n");
			failures++;
		}
		auto session = std::make_shared<Session>(argv[1], path, access);
		std::vector<uint8_t> bytes(session->extent_size, 0xa5);
		OpenOptions create {true, true, false};
		// Never committed, so the table does not name their extents
		auto whole = session->Open("orphan/whole", create);
		whole->Write(bytes.data(), bytes.size(), 0);
		auto part = session->Open("orphan/part", create);
		part->Write(bytes.data(), bytes.size() / 2, 0);
		part->Write(bytes.data(), 100, part->Size());
		printf("ready\n");
		fflush(stdout);
		getchar();
		// The append in memory goes to an extent the client holds, so writing it asks nothing of the server
		MustFail("a sync of an append", [&] { part->Sync(); });
		MustFail("a write", [&] { whole->Write(bytes.data(), bytes.size(), 0); });
		MustFail("a read", [&] { whole->Read(bytes.data(), bytes.size(), 0); });
		MustFail("a truncate", [&] { whole->Truncate(1); });
		if (session->client.Alive()) {
			fprintf(stderr, "xnvme-test-usfs-orphan: the client says the server is alive\n");
			failures++;
		}
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-orphan: %s\n", err.what());
		return 1;
	}
	if (!failures) {
		printf("xnvme-test-usfs-orphan: ok\n");
	}
	return failures ? 1 : 0;
}
