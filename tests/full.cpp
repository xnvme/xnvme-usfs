// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// A pool that stays nearly full: two clients write, append to, truncate, allocate, rename and remove files that need more
// space than is free, in an order that SEED gives, and each file is compared with a copy in memory. An operation fails
// with ENOSPC only where it needs more blocks than are free, and then leaves the file as it was; a sync, a truncate, a
// close and a removal do not fail. Once all files are removed, every block is free again. In a second round another
// client holds an index, and no block that the index names is given to another file or to another place in its file.
// Then threads write to one file while another client takes and frees blocks: a write that succeeded is in the file, and
// the range of a write that failed reads as zeros where the file continues past it. The files of a last round stay,
// synced, with their copies in DIR for the caller to compare after the server has restarted. Run beside the server of an
// empty pool of blocks of 64 KiB, with XNVME_USFS_SOCKET_DIR and XNVME_USFS_HOMI_ID set, or XNVME_USFS_BACKEND.
//
//   xnvme-test-usfs-full POOL DIR [SEED]

#include "error.hpp"
#include "session.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace xnvme_usfs;

static constexpr uint64_t FREE = 80;
static constexpr size_t FILES = 12;
static constexpr uint64_t LARGEST = 4 << 20;
static constexpr int OPS = 3000;
static constexpr int THREADS = 4;
static constexpr int THREAD_ROUNDS = 40;
static constexpr int THREAD_OPS = 40;

static uint64_t FreeBlocks(Client &c) {
	uint64_t n = 0;
	for (auto f : c.Info().free_blocks) {
		n += f;
	}
	return n;
}

static void ExpectFree(Client &c, uint64_t want) {
	auto free = FreeBlocks(c);
	if (free != want) {
		Fail(EIO, "%llu blocks are free once the files are removed, not %llu", (unsigned long long)free,
		     (unsigned long long)want);
	}
}

static std::vector<uint8_t> RandomBytes(std::mt19937 &random, uint64_t nbytes) {
	std::vector<uint8_t> bytes(nbytes);
	for (auto &b : bytes) {
		b = uint8_t(random());
	}
	return bytes;
}

//! An index that a client holds while the files change, replaced by a newer one from time to time.
class Holder {
public:
	explicit Holder(Client &client) : client(client), index(client.MakeIndex()) {
	}

	//! Compares the blocks that the index names with those of the files now, which are synced, and takes a new index.
	void Renew() {
		auto now = client.MakeIndex();
		std::map<uint64_t, std::string> owners;
		Each(now, [&](uint64_t block, const std::string &place) { owners[block] = place; });
		Each(index, [&](uint64_t block, const std::string &place) {
			auto it = owners.find(block);
			if (it != owners.end() && it->second != place) {
				Fail(EIO, "block %llu is %s in the index held, and now %s", (unsigned long long)block, place.c_str(),
				     it->second.c_str());
			}
		});
		client.Release(index.lease);
		index = std::move(now);
	}

	void Release() {
		client.Release(index.lease);
	}

private:
	template <class F>
	static void Each(const Index &index, F call) {
		for (auto &f : index.files) {
			for (auto &e : f.extents) {
				for (uint64_t i = 0; i < e.count; i++) {
					call(e.physical + i, "block " + std::to_string(e.logical + i) + " of " + f.name);
				}
			}
		}
	}

	Client &client;
	Index index;
};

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

	void Run(int ops, Holder *holder = nullptr) {
		for (op = 0; op < ops; op++) {
			if (holder && !Below(50)) {
				for (auto &f : files) {
					f.file->Sync();
				}
				holder->Renew();
			}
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
		auto bytes = RandomBytes(random, nbytes);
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

//! Threads that write to one file, each to ranges of its own, while another client takes and frees blocks.
class Writers {
public:
	Writers(Session &session, Session &other, uint32_t seed) : other(other), seed(seed) {
		file = session.Open("shared", OpenOptions{true, true, false});
	}

	void Run() {
		std::mt19937 random(seed);
		for (round = 0; round < THREAD_ROUNDS; round++) {
			// Larger than all that the threads write in a round
			bytes.resize(size + uint64_t(THREADS) * THREAD_OPS * MOST, 0);
			next = end = size;
			stop = false;
			std::thread taker([&] { Guard([&] { Take(); }); });
			std::vector<std::thread> threads;
			for (int t = 0; t < THREADS; t++) {
				threads.emplace_back([&, t] { Guard([&] { Write(t); }); });
			}
			for (auto &t : threads) {
				t.join();
			}
			stop = true;
			taker.join();
			if (!error.empty()) {
				Fail(EIO, "threads, round %d: %s", round, error.c_str());
			}
			size = end;
			bytes.resize(size);
			Compare(0, size);
			// Most of the time to a smaller size
			size = random() % 4 ? random() % (size + 1) : size + random() % 300000;
			file->Truncate(size);
			bytes.resize(size, 0);
			file->Sync();
			Compare(0, size);
		}
	}

	std::atomic<int> written {0};
	std::atomic<int> refused {0};

private:
	static constexpr uint64_t MOST = 120000;

	struct Written {
		uint64_t offset;
		uint64_t nbytes;
	};

	template <class F>
	void Guard(F call) {
		try {
			call();
		} catch (Error &err) {
			std::lock_guard<std::mutex> guard(lock);
			error = err.what();
		}
	}

	//! Calls 'call'; false where it failed with ENOSPC.
	template <class F>
	static bool Fits(F call) {
		try {
			call();
			return true;
		} catch (Error &err) {
			if (err.Code() != ENOSPC) {
				throw;
			}
		}
		return false;
	}

	void Compare(uint64_t offset, uint64_t nbytes) {
		std::vector<uint8_t> got(nbytes);
		auto n = file->Read(got.data(), nbytes, offset);
		auto want = bytes.begin() + ptrdiff_t(offset);
		auto at = uint64_t(std::mismatch(got.begin(), got.end(), want).first - got.begin());
		if (n != nbytes || at != nbytes) {
			Fail(EIO, "a read of %llu bytes at %llu gave %llu, and byte %llu differs", (unsigned long long)nbytes,
			     (unsigned long long)offset, (unsigned long long)n, (unsigned long long)at);
		}
		if (offset + nbytes == size && file->Size() != size) {
			Fail(EIO, "the file has %llu bytes, not %llu", (unsigned long long)file->Size(), (unsigned long long)size);
		}
	}

	void Write(int thread) {
		std::mt19937 random(seed + uint32_t(1000 * (round + 1) + thread));
		std::vector<Written> mine;
		for (int i = 0; i < THREAD_OPS; i++) {
			auto what = random() % 100;
			if (what < 60) {
				uint64_t nbytes = 1 + random() % (random() % 2 ? 5000 : MOST);
				uint64_t offset = next.fetch_add(nbytes);
				auto data = RandomBytes(random, nbytes);
				if (!Fits([&] { file->Write(data.data(), nbytes, offset); })) {
					refused++;
					continue;
				}
				written++;
				std::copy(data.begin(), data.end(), bytes.begin() + ptrdiff_t(offset));
				mine.push_back({offset, nbytes});
				uint64_t was = end;
				while (was < offset + nbytes && !end.compare_exchange_weak(was, offset + nbytes)) {
				}
			} else if (what < 75 && !mine.empty()) {
				// The range has its blocks, so a write over it does not fail
				auto &w = mine[random() % mine.size()];
				auto data = RandomBytes(random, w.nbytes);
				file->Write(data.data(), w.nbytes, w.offset);
				std::copy(data.begin(), data.end(), bytes.begin() + ptrdiff_t(w.offset));
			} else if (what < 90 && !mine.empty()) {
				auto &w = mine[random() % mine.size()];
				Compare(w.offset, w.nbytes);
			} else if (what < 95) {
				file->Sync();
			} else {
				Fits([&] { file->Allocate(next + random() % 300000); });
			}
		}
	}

	void Take() {
		std::mt19937 random(seed + uint32_t(round));
		while (!stop) {
			auto taken = other.Open("taken", OpenOptions{true, false, false});
			Fits([&] { taken->Allocate((1 + random() % (FREE / 2)) * other.block_size); });
			taken->Truncate(0);
			taken.reset();
			other.Remove("taken");
		}
	}

	Session &other;
	std::shared_ptr<File> file;
	uint32_t seed;
	int round = 0;
	uint64_t size = 0;
	//! What the file is to hold; a thread changes only the ranges it writes
	std::vector<uint8_t> bytes;
	//! Where the next write past the end starts, and where the last one that succeeded ends
	std::atomic<uint64_t> next {0};
	std::atomic<uint64_t> end {0};
	std::atomic<bool> stop {false};
	std::mutex lock;
	std::string error;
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

		auto churn = [&](uint32_t with, Holder *holder) {
			Churn files(sessions, with);
			files.Run(OPS, holder);
			printf("xnvme-test-usfs-full: seed %u, %d of %d operations found too few blocks\n", with, files.refused, OPS);
			if (files.refused < OPS / 100) {
				Fail(EINVAL, "the pool was not nearly full");
			}
			return files;
		};
		churn(seed, nullptr).RemoveAll();
		ExpectFree(server, FREE);

		{
			Client reader(socket, argv[1]);
			Holder holder(reader);
			auto files = churn(seed + 1, &holder);
			files.RemoveAll();
			if (FreeBlocks(server) >= FREE) {
				Fail(EIO, "the index held keeps no block of the files removed");
			}
			holder.Release();
			ExpectFree(server, FREE);
		}

		{
			Writers writers(*sessions[0], *sessions[1], seed);
			writers.Run();
			printf("xnvme-test-usfs-full: threads wrote %d ranges, and found too few blocks for %d\n",
			       writers.written.load(), writers.refused.load());
			if (!writers.written || !writers.refused) {
				Fail(EINVAL, "the threads did not fill the pool");
			}
			sessions[0]->Remove("shared");
		}
		ExpectFree(server, FREE);

		churn(seed + 2, nullptr).Keep(argv[2]);
	} catch (Error &err) {
		fprintf(stderr, "xnvme-test-usfs-full: seed %u: %s\n", seed, err.what());
		return 1;
	}
	printf("xnvme-test-usfs-full: ok\n");
	return 0;
}
