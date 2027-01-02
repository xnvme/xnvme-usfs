// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// A pool that stays nearly full: two clients write, append to, truncate, allocate, rename and remove files that need more
// space than is free, in an order that SEED gives, and each file is compared with a copy in memory. An operation fails
// with ENOSPC only where it needs more blocks than are free, and then leaves the file as it was; a sync, a truncate, a
// close and a removal do not fail. Once all files are removed, every block is free again. The files of a second round
// stay, synced, with their copies in DIR for the caller to compare after the server has restarted. Run beside the
// server of an empty pool of blocks of 64 KiB, with XNVME_USFS_SOCKET_DIR and XNVME_USFS_HOMI_ID set, or
// XNVME_USFS_BACKEND.
//
//   xnvme-test-usfs-full POOL DIR [SEED]

#include "error.hpp"
#include "session.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using namespace xnvme_usfs;

static constexpr uint64_t FREE = 80;
static constexpr size_t FILES = 12;
static constexpr uint64_t LARGEST = 4 << 20;
static constexpr int OPS = 3000;

static uint64_t FreeBlocks(Client &c) {
	uint64_t n = 0;
	for (auto f : c.Info().free_blocks) {
		n += f;
	}
	return n;
}

struct Copy {
	std::string name;
	std::shared_ptr<Session> session;
	std::shared_ptr<File> file;
	std::vector<uint8_t> bytes;
	//! Whether a truncate grew the file, which then may have fewer blocks than its size needs
	bool sparse = false;
};

class Churn {
public:
	Churn(std::vector<std::shared_ptr<Session>> sessions, uint32_t seed) : random(seed) {
		for (size_t i = 0; i < FILES; i++) {
			files.emplace_back();
			files[i].name = "f" + std::to_string(i);
			files[i].session = sessions[i % sessions.size()];
			Open(files[i]);
		}
	}

	void Run(int ops) {
		for (op = 0; op < ops; op++) {
			Step(files[Below(FILES)]);
		}
		for (auto &f : files) {
			Compare(f);
		}
	}

	void RemoveAll() {
		for (auto &f : files) {
			f.file.reset();
			f.session->Remove(f.name);
		}
	}

	void Keep(const std::string &dir) {
		for (auto &f : files) {
			f.file->Sync();
			f.file.reset();
			auto out = fopen((dir + "/" + f.name).c_str(), "w");
			if (!out || fwrite(f.bytes.data(), 1, f.bytes.size(), out) != f.bytes.size() || fclose(out)) {
				Fail(EIO, "cannot write the copy of %s", f.name.c_str());
			}
		}
	}

	int refused = 0;

private:
	uint64_t Below(uint64_t n) {
		return std::uniform_int_distribution<uint64_t>(0, n - 1)(random);
	}

	void Open(Copy &f) {
		f.file = f.session->Open(f.name, OpenOptions{true, false, false});
	}

	[[noreturn]] void Wrong(const Copy &f, const std::string &what) {
		Fail(EIO, "operation %d on %s, of %zu bytes: %s", op, f.name.c_str(), f.bytes.size(), what.c_str());
	}

	void Compare(Copy &f) {
		if (f.file->Size() != f.bytes.size()) {
			Wrong(f, "the file has " + std::to_string(f.file->Size()) + " bytes");
		}
		std::vector<uint8_t> got(f.bytes.size() + 1);
		if (f.file->Read(got.data(), got.size(), 0) != f.bytes.size()) {
			Wrong(f, "a read of all of the file was short");
		}
		auto at = std::mismatch(f.bytes.begin(), f.bytes.end(), got.begin()).first - f.bytes.begin();
		if (size_t(at) != f.bytes.size()) {
			Wrong(f, "byte " + std::to_string(at) + " differs");
		}
	}

	//! Calls 'call', which needs blocks for the first 'end' bytes of the file; false where it failed for want of them.
	template <class F>
	bool Needs(Copy &f, uint64_t end, F call) {
		uint64_t bs = f.session->block_size;
		auto blocks = [&](uint64_t nbytes) { return (nbytes + bs - 1) / bs; };
		uint64_t have = f.sparse ? 0 : blocks(f.bytes.size());
		uint64_t need = blocks(end) > have ? blocks(end) - have : 0;
		uint64_t free = FreeBlocks(f.session->client);
		try {
			call();
			return true;
		} catch (Error &err) {
			if (err.Code() != ENOSPC || need <= free) {
				Wrong(f, "needs " + std::to_string(need) + " blocks of " + std::to_string(free) + " free: " + err.what());
			}
		}
		refused++;
		Compare(f);
		return false;
	}

	void Write(Copy &f, uint64_t offset, uint64_t nbytes) {
		std::vector<uint8_t> bytes(nbytes);
		for (auto &b : bytes) {
			b = uint8_t(random());
		}
		if (!Needs(f, offset + nbytes, [&] { f.file->Write(bytes.data(), nbytes, offset); })) {
			return;
		}
		if (offset + nbytes > f.bytes.size()) {
			f.bytes.resize(offset + nbytes, 0);
		}
		std::copy(bytes.begin(), bytes.end(), f.bytes.begin() + ptrdiff_t(offset));
	}

	void Step(Copy &f) {
		uint64_t size = f.bytes.size();
		auto what = Below(100);
		if (what < 60 && size < LARGEST) {
			uint64_t most = Below(2) ? 5000 : 400000;
			if (what < 40) {
				Write(f, size, 1 + Below(most));
			} else if (what < 55) {
				Write(f, Below(size + 1), 1 + Below(most));
			} else {
				Write(f, size + Below(200000), 1 + Below(most));
			}
		} else if (what < 68) {
			// Most of the time to a smaller size
			uint64_t to = Below(4) ? Below(size + 1) : size + Below(300000);
			f.file->Truncate(to);
			f.sparse = to > size || (f.sparse && to);
			f.bytes.resize(to, 0);
		} else if (what < 74) {
			uint64_t to = size + Below(1000000);
			Needs(f, to, [&] { f.file->Allocate(to); });
		} else if (what < 82) {
			f.file->Sync();
		} else if (what < 90) {
			f.file->Flush();
			f.file.reset();
			Open(f);
			Compare(f);
		} else if (what < 94) {
			f.session->Remove(f.name);
			f.file.reset();
			f.bytes.clear();
			f.sparse = false;
			Open(f);
		} else if (what < 96) {
			auto to = f.name + "x";
			f.session->Rename(f.name, to);
			f.session->Rename(to, f.name);
		} else {
			Compare(f);
		}
	}

	std::mt19937 random;
	std::vector<Copy> files;
	int op = 0;
};

int main(int argc, char **argv) {
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	if (argc < 3 || argc > 4 || !dir) {
		fprintf(stderr, "usage: XNVME_USFS_SOCKET_DIR=DIR [XNVME_USFS_HOMI_ID=N] xnvme-test-usfs-full POOL DIR [SEED]\n");
		return 64;
	}
	auto socket = std::string(dir) + "/" + argv[1] + ".sock";
	auto seed = argc == 4 ? uint32_t(strtoul(argv[3], nullptr, 10)) : 1;
	try {
		Access access;
		access.homi_id = homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0;
		std::vector<std::shared_ptr<Session>> sessions;
		for (int i = 0; i < 2; i++) {
			sessions.push_back(std::make_shared<Session>(argv[1], socket, access));
		}
		auto &server = sessions[0]->client;
		auto filler = server.Open("filler", OpenOptions{true, true, false});
		uint64_t most = (FreeBlocks(server) - FREE) * sessions[0]->block_size;
		server.Allocate(filler.handle, most);
		server.Commit(filler.handle, most);
		server.Close(filler.handle, most);

		for (uint32_t round = 0; round < 2; round++) {
			Churn churn(sessions, seed + round);
			churn.Run(OPS);
			printf("xnvme-test-usfs-full: seed %u, %d of %d operations found too few blocks\n", seed + round,
			       churn.refused, OPS);
			if (churn.refused < OPS / 100) {
				Fail(EINVAL, "the pool was not nearly full");
			}
			if (round) {
				churn.Keep(argv[2]);
				break;
			}
			churn.RemoveAll();
			if (FreeBlocks(server) != FREE) {
				Fail(EIO, "%llu blocks are free once the files are removed, not %llu",
				     (unsigned long long)FreeBlocks(server), (unsigned long long)FREE);
			}
		}
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-full: seed %u: %s\n", seed, err.what());
		return 1;
	}
	printf("xnvme-test-usfs-full: ok\n");
	return 0;
}
