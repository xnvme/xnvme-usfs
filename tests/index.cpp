// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// The index a reader outside the engines takes of a pool 'xnvme usfs serve' serves: the files' sizes and extents as their
// writer leased and committed them, a watch answered only once another client changes the pool, and the blocks of
// a removed file kept from reuse while a read lease older than the removal is held, given back by its release or by
// its connection closing. Run beside the server with XNVME_USFS_SOCKET_DIR set.
//
//   xnvme-test-usfs-index POOL

#include "error.hpp"
#include "protocol.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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

static uint64_t FreeBlocks(Client &c) {
	uint64_t n = 0;
	for (auto f : c.Info().free_blocks) {
		n += f;
	}
	return n;
}

static const IndexedFile *Find(const Index &ix, const std::string &name) {
	for (auto &f : ix.files) {
		if (f.name == name) {
			return &f;
		}
	}
	return nullptr;
}

//! Writes 'name' with 'blocks' leased and 'size' committed, and returns what was leased.
static Extents Write(Client &c, const std::string &name, uint64_t blocks, uint64_t size) {
	auto o = c.Open(name, OpenOptions{true, true, false});
	Extents got;
	for (auto &range : c.Lease(o.handle, blocks)) {
		Append(got, range);
	}
	c.Commit(o.handle, size);
	c.Close(o.handle, size);
	return got;
}

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR xnvme-test-usfs-index POOL\n");
		return 64;
	}
	auto socket = std::string(dir) + "/" + argv[1] + ".sock";
	try {
		Client writer(socket, argv[1]);
		Client reader(socket, argv[1]);
		auto block = writer.Pool().block_size;

		// Two blocks and a bit committed: the index names three, the last one in part
		auto leased = Write(writer, "index/a", 3, 2 * block + 5);
		auto ix = reader.MakeIndex();
		auto a = Find(ix, "index/a");
		CHECK(a != nullptr);
		if (a) {
			CHECK(a->size == 2 * block + 5);
			CHECK(a->extents == Clip(leased, 3));
		}
		CHECK(ix.block_size == block);
		CHECK(ix.members.size() == writer.Pool().members.size());
		uint64_t blocks = 0;
		for (auto &m : ix.members) {
			blocks += m.blocks;
			CHECK(m.stripe == 0 ? m.places.size() == 1 && m.places[0].drive == m.path : m.places.size() > 1);
		}
		CHECK(blocks == FreeBlocks(writer) + 3);

		std::atomic<uint64_t> recalled {0};
		std::thread watch([&] { recalled = reader.Watch(ix.lease); });
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		CHECK(recalled == 0);
		Write(writer, "index/b", 1, 1);
		watch.join();
		CHECK(recalled > ix.version);
		// The read lease does not hold what the file got and did not use, since no index named it
		CHECK(FreeBlocks(writer) == blocks - 4);

		auto free_before = FreeBlocks(writer);
		writer.Remove("index/a");
		CHECK(FreeBlocks(writer) == free_before);
		reader.Release(ix.lease);
		CHECK(FreeBlocks(writer) == free_before + 3);
		try {
			reader.Watch(ix.lease);
			CHECK(!"a released lease is watched");
		} catch (Error &err) {
			CHECK(err.Code() == EINVAL);
		}

		// A lease taken after a removal holds nothing of it; one taken before holds until its connection closes
		free_before = FreeBlocks(writer);
		{
			Client gone(socket, argv[1]);
			gone.MakeIndex();
			writer.Remove("index/b");
			CHECK(FreeBlocks(writer) == free_before);
			reader.MakeIndex();
		}
		bool returned = false;
		for (int i = 0; i < 100 && !returned; i++) {
			returned = FreeBlocks(writer) == free_before + 1;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		CHECK(returned);
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-index: %s\n", err.what());
		return 1;
	}
	if (failures) {
		fprintf(stderr, "xnvme-test-usfs-index: %d failures\n", failures);
		return 1;
	}
	printf("xnvme-test-usfs-index: ok\n");
	return 0;
}
