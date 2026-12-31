// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// Requests that 'xnvme usfs serve' fails, and what they leave: a client that sends part of a request delays no other, a
// file is no directory, a size has a limit, files that grow in turns have few extents, blocks that a client leased into
// a hole and did not commit go with it, the blocks of a truncated file can be leased at once, and when the table has no
// room for another name, the files committed before can still be committed and removed. The file "spare" is left with a
// size of one block and a byte, for which the table is to have two of the eight blocks leased. Run beside the server of
// an empty pool with XNVME_USFS_SOCKET_DIR set. VIEW is where the server has its view, if it has one: a file open there
// has its new size at once when another is renamed onto it and when a client opens it with truncate.
//
//   xnvme-test-usfs-requests POOL [VIEW]

#include "error.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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

//! The errno 'call' fails with, or 0.
template <class F>
static int Code(F call) {
	try {
		call();
		return 0;
	} catch (Error &err) {
		return err.Code();
	}
}

static uint64_t FreeBlocks(Client &c) {
	uint64_t n = 0;
	for (auto f : c.Info().free_blocks) {
		n += f;
	}
	return n;
}

static void Make(Client &c, const std::string &name) {
	auto o = c.Open(name, OpenOptions{true, false, false});
	try {
		c.Commit(o.handle, 0);
	} catch (Error &) {
		c.Close(o.handle, 0);
		throw;
	}
	c.Close(o.handle, 0);
}

static void PartOfARequest(Client &c, const std::string &socket_path) {
	struct sockaddr_un addr = {};
	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path, socket_path.data(), socket_path.size());
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	CHECK(connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
	// A length of 100 bytes, and one of them
	const uint8_t part[5] = {100, 0, 0, 0, 1};
	CHECK(send(fd, part, sizeof(part), 0) == ssize_t(sizeof(part)));
	auto start = std::chrono::steady_clock::now();
	c.StatName("nothing");
	c.StatName("nothing");
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
	close(fd);
}

static void Names(Client &c) {
	Make(c, "file");
	OpenOptions create {true, false, false};
	CHECK(Code([&] { c.Open("file/below", create); }) == ENOTDIR);
	CHECK(Code([&] { c.Open("file/far/below", create); }) == ENOTDIR);
	CHECK(Code([&] { c.Mkdir("file/below"); }) == ENOTDIR);
	Make(c, "other");
	CHECK(Code([&] { c.Rename("other", "file/below"); }) == ENOTDIR);
	CHECK(Code([&] { c.Rename("file", "file/below"); }) == ENOTDIR);
	CHECK(c.StatName("other").kind == uint8_t(EntryKind::FILE));
	CHECK(Code([&] { c.Close(c.Open("file", create).handle, 0); }) == 0);
	c.Remove("file");
	c.Remove("other");
}

static void Sizes(Client &c) {
	auto o = c.Open("sized", OpenOptions{true, false, false});
	c.Lease(o.handle, 2);
	c.Commit(o.handle, c.Pool().block_size + 1);
	uint64_t most = UINT64_MAX;
	CHECK(Code([&] { c.Commit(o.handle, most); }) == EFBIG);
	CHECK(Code([&] { c.Truncate(o.handle, most); }) == EFBIG);
	CHECK(Code([&] { c.Close(o.handle, most); }) == EFBIG);
	c.Close(o.handle, c.Pool().block_size + 1);
	auto again = c.Open("sized", {});
	CHECK(Blocks(again.extents) == 2);
	c.Close(again.handle, again.size);
	c.Remove("sized");
}

//! Opens a file whose owner has just exited, which the server may learn only after this request.
static Opened OpenAfterExit(Client &c, const std::string &name) {
	for (int i = 0;; i++) {
		try {
			return c.Open(name, {});
		} catch (Error &err) {
			if (err.Code() != EBUSY || i == 1000) {
				throw;
			}
			usleep(10000);
		}
	}
}

static void Uncommitted(Client &c, const std::string &socket_path, const std::string &pool) {
	auto es = c.Pool().block_size;
	auto before = FreeBlocks(c);
	{
		Client exits(socket_path, pool);
		auto o = exits.Open("hole", OpenOptions{true, false, false});
		exits.Lease(o.handle, 1);
		// Gives back what it did not ask for, as the library does before it makes a file larger
		exits.Truncate(o.handle, es);
		exits.Truncate(o.handle, 4 * es);
		exits.Commit(o.handle, 4 * es);
		exits.Lease(o.handle, 2);
		// Another handle's close says nothing about them
		exits.Close(exits.Open("hole", {}).handle, 4 * es);
	}
	auto o = OpenAfterExit(c, "hole");
	CHECK(o.size == 4 * es);
	CHECK(Blocks(o.extents) == 1);
	c.Lease(o.handle, 2);
	c.Close(o.handle, o.size);
	o = c.Open("hole", {});
	CHECK(Blocks(o.extents) == 3);
	c.Close(o.handle, o.size);
	{
		// The truncate removes the blocks leased into the hole, and those after it are appended
		Client exits(socket_path, pool);
		auto again = exits.Open("hole", {});
		exits.Truncate(again.handle, 0);
		exits.Truncate(again.handle, 4 * es);
		exits.Lease(again.handle, 1);
		exits.Truncate(again.handle, 0);
		exits.Lease(again.handle, 3);
		exits.Truncate(again.handle, 3 * es);
	}
	o = OpenAfterExit(c, "hole");
	CHECK(Blocks(o.extents) == 3);
	c.Close(o.handle, o.size);
	c.Remove("hole");
	CHECK(FreeBlocks(c) == before);
}

static void Growing(Client &c) {
	auto before = FreeBlocks(c);
	constexpr uint64_t N = 256;
	uint64_t es = c.Pool().block_size;
	std::vector<Opened> files;
	for (auto name : {"grows", "too"}) {
		files.push_back(c.Open(name, OpenOptions{true, false, false}));
	}
	// Each asks for a block when it has filled those it has
	for (uint64_t n = 1; n <= N; n++) {
		for (auto &o : files) {
			uint64_t have = Blocks(o.extents);
			if (have >= n) {
				continue;
			}
			uint64_t most = 1 + std::min((uint64_t(64) << 20) / es, (FreeBlocks(c) - 1) / 16);
			for (auto &range : c.Lease(o.handle, 1)) {
				Append(o.extents, range);
			}
			CHECK(Blocks(o.extents) > have && Blocks(o.extents) - have <= most);
			CHECK(have || Blocks(o.extents) == most);
		}
	}
	for (auto &o : files) {
		CHECK(Blocks(o.extents) > N / 2 && o.extents.size() <= 3);
		c.Close(o.handle, N * es);
	}
	// What was not used is free once the file is closed
	CHECK(FreeBlocks(c) == before - 2 * N);
	auto o = c.Open("grows", {});
	CHECK(Blocks(o.extents) == N);
	// No more than asked for into a hole
	c.Truncate(o.handle, 2 * N * es);
	uint64_t got = 0;
	for (auto &range : c.Lease(o.handle, 1)) {
		got += range.count;
	}
	CHECK(got == 1);
	c.Close(o.handle, 0);
	c.Remove("grows");
	c.Remove("too");
	CHECK(FreeBlocks(c) == before);
}

//! What is reserved for an open file counts as free, and another file gets it when nothing else is left.
static void Reserved(Client &c) {
	auto before = FreeBlocks(c);
	auto o = c.Open("reserves", OpenOptions{true, false, false});
	auto all = c.Open("all", OpenOptions{true, false, false});
	uint64_t got = 0;
	for (auto &range : c.Lease(o.handle, 1)) {
		got += range.count;
	}
	CHECK(FreeBlocks(c) == before - got);
	CHECK(got <= 1 + (uint64_t(64) << 20) / c.Pool().block_size);
	CHECK(Code([&] { c.Lease(all.handle, before - got); }) == 0);
	CHECK(FreeBlocks(c) == 0);
	CHECK(Code([&] { c.Lease(o.handle, 1); }) == ENOSPC);
	c.Close(all.handle, 0);
	CHECK(Code([&] { c.Lease(o.handle, 1); }) == 0);
	c.Close(o.handle, 0);
	c.Remove("reserves");
	c.Remove("all");
	CHECK(FreeBlocks(c) == before);
}

//! An allocation takes what it asks for and no more, and stays when the file is closed, until a truncate.
static void Allocated(Client &c) {
	auto before = FreeBlocks(c);
	auto es = c.Pool().block_size;
	auto o = c.Open("allocates", OpenOptions{true, false, false});
	auto next = c.Open("next", OpenOptions{true, false, false});
	auto got = c.Allocate(o.handle, 8 * es + 1);
	auto after = c.Allocate(next.handle, 4 * es);
	CHECK(got.size() == 1 && got[0].count == 9);
	CHECK(after.size() == 1 && after[0].count == 4 && after[0].first == got[0].first + 9);
	CHECK(FreeBlocks(c) == before - 13);
	CHECK(c.Allocate(o.handle, es).empty());
	CHECK(Code([&] { c.Allocate(next.handle, (before + 1) * es); }) == ENOSPC);
	CHECK(Code([&] { c.Allocate(next.handle, UINT64_MAX); }) == EFBIG);
	CHECK(FreeBlocks(c) == before - 13);
	c.Close(o.handle, es);
	auto index = c.MakeIndex();
	for (auto &f : index.files) {
		CHECK(f.name != "allocates" || Blocks(f.extents) == 1);
	}
	c.Release(index.lease);
	o = c.Open("allocates", {});
	CHECK(o.size == es && Blocks(o.extents) == 9);
	c.Truncate(o.handle, es);
	c.Close(o.handle, es);
	CHECK(FreeBlocks(c) == before - 5);
	c.Close(next.handle, 0);
	c.Remove("allocates");
	c.Remove("next");
	CHECK(FreeBlocks(c) == before);
}

static void Truncated(Client &c) {
	auto o = c.Open("full", OpenOptions{true, false, false});
	uint64_t all = FreeBlocks(c);
	c.Lease(o.handle, all);
	CHECK(FreeBlocks(c) == 0);
	c.Commit(o.handle, all * c.Pool().block_size);
	CHECK(Code([&] { c.Lease(o.handle, 1); }) == ENOSPC);
	c.Truncate(o.handle, 0);
	CHECK(Code([&] { c.Lease(o.handle, 1); }) == 0);
	c.Close(o.handle, 0);
	c.Remove("full");
	CHECK(FreeBlocks(c) == all);
}

static void FullTable(Client &c) {
	auto held = c.Open("held", OpenOptions{true, false, false});
	c.Lease(held.handle, 1);
	c.Commit(held.handle, 1);
	std::string longest(200, 'n');
	int made = 0;
	int code = 0;
	while (made < 100000) {
		code = Code([&] { Make(c, "many/" + longest + std::to_string(100000 + made)); });
		if (code) {
			break;
		}
		made++;
	}
	CHECK(code == ENOSPC);
	// Then the longest name there is still room for, after which there is room for none
	for (size_t n = 220; n > 0 && code; n--) {
		code = Code([&] { Make(c, std::string(n, 'p')); });
	}
	auto first = "many/" + longest + "100000";
	// The blocks of a file are not among what the names have used up
	auto free_before = FreeBlocks(c);
	CHECK(Code([&] { c.Lease(held.handle, free_before); }) == 0);
	CHECK(Code([&] { c.Commit(held.handle, 1); }) == 0);
	CHECK(Code([&] { c.Mkdir("dir" + longest); }) == ENOSPC);
	CHECK(c.StatName("dir" + longest).kind == 0);
	CHECK(Code([&] { c.Rename(first, first + std::string(30, 'x')); }) == ENOSPC);
	CHECK(c.StatName(first).kind == uint8_t(EntryKind::FILE));
	CHECK(Code([&] { c.Rename(first, "short"); }) == 0);
	c.Close(held.handle, 1);
	free_before = FreeBlocks(c);
	CHECK(Code([&] { c.Remove("held"); }) == 0);
	CHECK(FreeBlocks(c) > free_before);
	CHECK(Code([&] { c.Rmdir("many"); }) == 0);
	CHECK(Code([&] { Make(c, "after"); }) == 0);
}

//! Leaves a file of one byte with an allocation of 20 blocks in the table, for the caller to look for.
static void Keeps(Client &c) {
	auto o = c.Open("keeps", OpenOptions{true, false, false});
	c.Allocate(o.handle, 20 * c.Pool().block_size);
	c.Commit(o.handle, 1);
	c.Close(o.handle, 1);
}

//! Leaves a file that has more blocks than its committed size needs, for the caller to look for in the table: the
//! table is not written after this, since the client neither closes the file nor commits again.
static void Spare(Client &c) {
	auto o = c.Open("spare", OpenOptions{true, false, false});
	c.Lease(o.handle, 8);
	c.Commit(o.handle, c.Pool().block_size + 1);
}

static void View(Client &c, const std::string &view) {
	auto es = c.Pool().block_size;
	for (uint32_t n : {1, 2}) {
		auto o = c.Open("view" + std::to_string(n), OpenOptions{true, false, false});
		c.Lease(o.handle, n);
		c.Commit(o.handle, n * es);
		c.Close(o.handle, n * es);
	}
	int fd = open((view + "/view1").c_str(), O_RDONLY | O_CLOEXEC);
	auto size = [&]() -> uint64_t {
		struct stat st = {};
		return fstat(fd, &st) == 0 ? uint64_t(st.st_size) : UINT64_MAX;
	};
	CHECK(size() == es);
	c.Rename("view2", "view1");
	CHECK(size() == 2 * es);
	auto o = c.Open("view1", OpenOptions{false, true, false});
	CHECK(size() == 0);
	close(fd);
	c.Close(o.handle, 0);
	c.Remove("view1");
}

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	if (argc < 2 || argc > 3 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR xnvme-test-usfs-requests POOL [VIEW]\n");
		return 64;
	}
	auto socket = std::string(dir) + "/" + argv[1] + ".sock";
	try {
		Client c(socket, argv[1]);
		if (argc == 3) {
			View(c, argv[2]);
		}
		PartOfARequest(c, socket);
		Names(c);
		Sizes(c);
		Uncommitted(c, socket, argv[1]);
		Growing(c);
		Reserved(c);
		Truncated(c);
		FullTable(c);
		Allocated(c);
		Keeps(c);
		Spare(c);
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-requests: %s\n", err.what());
		return 1;
	}
	if (failures) {
		fprintf(stderr, "xnvme-test-usfs-requests: %d failures\n", failures);
		return 1;
	}
	printf("xnvme-test-usfs-requests: ok\n");
	return 0;
}
