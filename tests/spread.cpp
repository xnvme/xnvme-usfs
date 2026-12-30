// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// Where a file's bytes are on the members: a file written over the end of the pool's first zone, past which only the
// larger members have space, and one written into the gaps between other files, have the bytes written to them, from
// each member as many as the pool's Geometry says, through every client that opens them. Run beside the server of an
// empty pool with two or more members that are not all of one size, with XNVME_USFS_SOCKET_DIR and XNVME_USFS_HOMI_ID
// set, or XNVME_USFS_BACKEND, and with no cache in the server.
//
//   xnvme-test-usfs-spread POOL

#include "error.hpp"
#include "session.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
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

static std::vector<uint8_t> Bytes(uint64_t nbytes, uint64_t seed) {
	std::vector<uint8_t> bytes(nbytes);
	for (uint64_t i = 0; i < nbytes; i++) {
		bytes[i] = uint8_t(((i + seed) * 0x9e3779b97f4a7c15ULL) >> 56);
	}
	return bytes;
}

//! What the server has for the file, once no client has it open.
static Extents ExtentsOf(Client &c, const std::string &name) {
	auto o = c.Open(name, {});
	c.Close(o.handle, o.size);
	return o.extents;
}

//! Writes and reads all of the file and then parts of it, and returns how many bytes each member got from the write.
static std::vector<uint64_t> WriteAndRead(Session &session, const std::string &name, uint64_t nbytes) {
	std::vector<uint64_t> before, got;
	size_t n_members = session.client.Pool().members.size();
	for (uint32_t m = 0; m < n_members; m++) {
		before.push_back(session.MemberAt(m).stats.write_bytes);
	}
	auto bytes = Bytes(nbytes, 1);
	auto file = session.Open(name, OpenOptions{true, true, false});
	file->Write(bytes.data(), nbytes, 0);
	for (uint32_t m = 0; m < n_members; m++) {
		got.push_back(session.MemberAt(m).stats.write_bytes - before[m]);
	}
	std::vector<uint8_t> back(nbytes);
	CHECK(file->Read(back.data(), nbytes, 0) == nbytes);
	CHECK(back == bytes);
	// Cut inside a block at both ends
	uint64_t block = session.block_size, from = block / 2 + 12345, n = nbytes - 2 * block;
	auto part = Bytes(n, 99);
	file->Write(part.data(), n, from);
	std::copy(part.begin(), part.end(), bytes.begin() + ptrdiff_t(from));
	CHECK(file->Read(back.data(), nbytes, 0) == nbytes);
	CHECK(back == bytes);
	file->Sync();
	return got;
}

static std::vector<uint64_t> Expected(const Client &c, const Geometry &g, const Extents &extents) {
	std::vector<uint64_t> counts(c.Pool().members.size(), 0);
	for (auto &e : extents) {
		g.Count({e.physical, e.count}, counts);
	}
	for (auto &n : counts) {
		n *= c.Pool().block_size;
	}
	return counts;
}

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc != 2 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] xnvme-test-usfs-spread POOL\n");
		return 64;
	}
	auto socket = std::string(dir) + "/" + argv[1] + ".sock";
	try {
		Access access;
		access.homi_id = homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0;
		auto session = std::make_shared<Session>(argv[1], socket, access);
		Client other(socket, argv[1]);
		auto &blocks = session->client.Pool().blocks;
		Geometry geometry(blocks);
		uint64_t smallest = *std::min_element(blocks.begin(), blocks.end());
		uint64_t zone = smallest * blocks.size();
		constexpr uint64_t N = 64;
		if (zone == geometry.Blocks() || zone < N || FreeBlocks(other) != geometry.Blocks()) {
			fprintf(stderr, "xnvme-test-usfs-spread: the pool is not empty, or its members are of one size\n");
			return 1;
		}
		OpenOptions create {true, true, false};

		// The space before the end of the zone goes to another file, so that the file's first half is in the first zone
		auto front = other.Open("front", create);
		other.Lease(front.handle, zone - N / 2);
		other.Close(front.handle, (zone - N / 2) * session->block_size);
		auto got = WriteAndRead(*session, "over", N * session->block_size);
		auto extents = ExtentsOf(other, "over");
		CHECK(extents.size() == 1 && extents[0].physical == zone - N / 2 && extents[0].count == N);
		CHECK(got == Expected(other, geometry, extents));
		uint64_t past = 0;
		for (size_t m = 0; m < blocks.size(); m++) {
			past += blocks[m] > smallest ? got[m] : 0;
		}
		CHECK(past > N / 2 * session->block_size);
		other.Remove("front");
		session->Remove("over");
		CHECK(FreeBlocks(other) == geometry.Blocks());

		// All that is free are gaps of three blocks, each less than the file needs
		std::vector<std::string> gaps;
		for (uint64_t i = 0; i < N; i++) {
			auto gap = other.Open("gap" + std::to_string(i), create);
			other.Lease(gap.handle, 3);
			other.Close(gap.handle, 3 * session->block_size);
			gaps.push_back("gap" + std::to_string(i));
			auto keep = other.Open("keep" + std::to_string(i), create);
			other.Lease(keep.handle, 1);
			other.Close(keep.handle, session->block_size);
		}
		auto rest = other.Open("rest", create);
		other.Lease(rest.handle, FreeBlocks(other));
		for (auto &name : gaps) {
			other.Remove(name);
		}
		got = WriteAndRead(*session, "pieces", (3 * N - 1) * session->block_size);
		extents = ExtentsOf(other, "pieces");
		CHECK(extents.size() == N);
		CHECK(got == Expected(other, geometry, extents));
		CHECK(FreeBlocks(other) == 1);
		int code = 0;
		try {
			other.Lease(rest.handle, 2);
		} catch (Error &err) {
			code = err.Code();
		}
		CHECK(code == ENOSPC);
		CHECK(FreeBlocks(other) == 1);
		other.Remove("rest");
		other.Close(rest.handle, 0);
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-spread: %s\n", err.what());
		return 1;
	}
	if (failures) {
		fprintf(stderr, "xnvme-test-usfs-spread: %d failures\n", failures);
		return 1;
	}
	printf("xnvme-test-usfs-spread: ok\n");
	return 0;
}
