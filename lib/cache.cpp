// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#include "cache.hpp"

#include "error.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace xnvme_usfs {

static const char MAGIC[8] = {'X', 'N', 'V', 'M', 'E', 'C', 'A', 'C'};
static constexpr uint32_t VERSION = 2;
//! The pages of a run of 2^GROUP_SHIFT share a shard, so that a read or a Drop of a range takes few locks.
static constexpr uint32_t GROUP_SHIFT = 4;
static constexpr uint32_t MAX_SHARDS = 1024;
static constexpr uint32_t PAGES_PER_SHARD = 256;
static constexpr int32_t NONE = -1;

struct Cache::Header {
	char magic[8];
	uint32_t version;
	uint32_t page;
	uint32_t shards;
	//! Per shard
	uint32_t slots;
	uint64_t map_bytes;
	uint64_t shards_at;
	uint64_t buckets_at;
	uint64_t slots_at;
	uint64_t data_at;
	//! A read of more bytes reads past the cache without filling it; 0 where every read fills it
	uint64_t fill_max;
};

struct Cache::Shard {
	pthread_mutex_t lock;
	//! Advances with every Drop in the shard and when the shard is emptied; a token is its value.
	uint64_t epoch;
	uint32_t hand;
	int32_t free;
};

struct Cache::Slot {
	uint64_t key;
	//! The next slot in the slot's bucket, or in the free list
	int32_t next;
	uint8_t used;
	uint8_t ref;
};

static uint64_t AlignUp(uint64_t v, uint64_t a) {
	return (v + a - 1) / a * a;
}

static uint64_t Mix(uint64_t x) {
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

int Cache::Create(uint64_t nbytes, uint32_t page, uint64_t fill_max) {
	uint64_t pages = page ? nbytes / page : 0;
	if (pages < MIN_PAGES) {
		Fail(EINVAL, "xnvme usfs: a cache of %llu bytes holds fewer than %llu pages of %u bytes",
		     (unsigned long long)nbytes, (unsigned long long)MIN_PAGES, page);
	}
	Header h = {};
	memcpy(h.magic, MAGIC, sizeof(MAGIC));
	h.version = VERSION;
	h.page = page;
	h.fill_max = fill_max;
	h.shards = uint32_t(std::min<uint64_t>(std::max<uint64_t>(pages / PAGES_PER_SHARD, 1), MAX_SHARDS));
	h.slots = uint32_t(std::min<uint64_t>(pages / h.shards, INT32_MAX));
	h.shards_at = AlignUp(sizeof(Header), 64);
	h.buckets_at = AlignUp(h.shards_at + uint64_t(h.shards) * AlignUp(sizeof(Shard), 64), 64);
	h.slots_at = AlignUp(h.buckets_at + uint64_t(h.shards) * h.slots * sizeof(int32_t), 64);
	h.data_at = AlignUp(h.slots_at + uint64_t(h.shards) * h.slots * sizeof(Slot), 4096);
	h.map_bytes = h.data_at + uint64_t(h.shards) * h.slots * page;

	int fd = memfd_create("xnvme-usfs-cache", MFD_CLOEXEC);
	if (fd < 0) {
		Fail(errno, "xnvme usfs: cannot create the cache: %s", strerror(errno));
	}
	// Allocated now, so the memory is the server's and a client never fails for want of it
	if (ftruncate(fd, off_t(h.map_bytes)) != 0 || fallocate(fd, 0, 0, off_t(h.map_bytes)) != 0) {
		int saved = errno;
		close(fd);
		Fail(saved, "xnvme usfs: cannot allocate a cache of %llu bytes: %s", (unsigned long long)h.map_bytes,
		     strerror(saved));
	}
	void *map = mmap(nullptr, h.map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		int saved = errno;
		close(fd);
		Fail(saved, "xnvme usfs: cannot map the cache: %s", strerror(saved));
	}
	auto base = static_cast<uint8_t *>(map);
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
	pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
	for (uint32_t s = 0; s < h.shards; s++) {
		auto shard = reinterpret_cast<Shard *>(base + h.shards_at + s * AlignUp(sizeof(Shard), 64));
		pthread_mutex_init(&shard->lock, &attr);
		shard->epoch = 0;
		shard->hand = 0;
		auto buckets = reinterpret_cast<int32_t *>(base + h.buckets_at) + uint64_t(s) * h.slots;
		auto slots = reinterpret_cast<Slot *>(base + h.slots_at) + uint64_t(s) * h.slots;
		for (uint32_t i = 0; i < h.slots; i++) {
			buckets[i] = NONE;
			slots[i] = {0, i + 1 < h.slots ? int32_t(i + 1) : NONE, 0, 0};
		}
		shard->free = 0;
	}
	pthread_mutexattr_destroy(&attr);
	// The header last, so memory that is not wholly made reads as no cache
	memcpy(base, &h, sizeof(h));
	munmap(map, h.map_bytes);
	return fd;
}

Cache::Cache(int fd) {
	struct stat st;
	if (fstat(fd, &st) != 0 || uint64_t(st.st_size) < sizeof(Header)) {
		Fail(EPROTO, "xnvme usfs: the cache the server passed is not one");
	}
	map_bytes = size_t(st.st_size);
	map = mmap(nullptr, map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		map = nullptr;
		Fail(errno, "xnvme usfs: cannot map the pool's cache: %s", strerror(errno));
	}
	header = static_cast<Header *>(map);
	if (memcmp(header->magic, MAGIC, sizeof(MAGIC)) != 0 || header->version != VERSION ||
	    header->map_bytes != map_bytes) {
		munmap(map, map_bytes);
		map = nullptr;
		Fail(EPROTO, "xnvme usfs: the cache the server passed is not one of version %u", VERSION);
	}
}

Cache::~Cache() {
	if (map) {
		munmap(map, map_bytes);
	}
}

uint32_t Cache::Page() const {
	return header->page;
}

uint64_t Cache::FillMax() const {
	return header->fill_max;
}

bool Cache::Fills(uint64_t nbytes) const {
	return !header->fill_max || nbytes <= header->fill_max;
}

uint64_t Cache::Bytes() const {
	return uint64_t(header->shards) * header->slots * header->page;
}

uint64_t Cache::Key(uint32_t member, uint64_t offset) const {
	return uint64_t(member) << 48 | offset / header->page;
}

uint32_t Cache::ShardOf(uint64_t key) const {
	return uint32_t(Mix(key >> GROUP_SHIFT) % header->shards);
}

int32_t *Cache::Buckets(uint32_t shard) {
	return reinterpret_cast<int32_t *>(static_cast<uint8_t *>(map) + header->buckets_at) +
	       uint64_t(shard) * header->slots;
}

Cache::Slot *Cache::Slots(uint32_t shard) {
	return reinterpret_cast<Slot *>(static_cast<uint8_t *>(map) + header->slots_at) + uint64_t(shard) * header->slots;
}

uint8_t *Cache::Data(uint32_t shard, int32_t slot) {
	return static_cast<uint8_t *>(map) + header->data_at +
	       (uint64_t(shard) * header->slots + uint64_t(slot)) * header->page;
}

Cache::Shard &Cache::Lock(uint32_t shard) {
	auto &s = *reinterpret_cast<Shard *>(static_cast<uint8_t *>(map) + header->shards_at +
	                                      shard * AlignUp(sizeof(Shard), 64));
	int rc = pthread_mutex_lock(&s.lock);
	if (rc == EOWNERDEAD) {
		Empty(shard);
		pthread_mutex_consistent(&s.lock);
	} else if (rc != 0) {
		// Only a lock that a process recovered without making it consistent is unrecoverable, which Lock never
		// leaves; a cache that cannot be locked cannot drop what a write replaces, so no process may go on with it
		fprintf(stderr, "xnvme usfs: cannot lock a shard of the pool's cache: %s\n", strerror(rc));
		abort();
	}
	return s;
}

void Cache::Unlock(uint32_t shard) {
	auto &s = *reinterpret_cast<Shard *>(static_cast<uint8_t *>(map) + header->shards_at +
	                                      shard * AlignUp(sizeof(Shard), 64));
	pthread_mutex_unlock(&s.lock);
}

void Cache::Empty(uint32_t shard) {
	auto &s = *reinterpret_cast<Shard *>(static_cast<uint8_t *>(map) + header->shards_at +
	                                      shard * AlignUp(sizeof(Shard), 64));
	auto buckets = Buckets(shard);
	auto slots = Slots(shard);
	for (uint32_t i = 0; i < header->slots; i++) {
		buckets[i] = NONE;
		slots[i] = {0, i + 1 < header->slots ? int32_t(i + 1) : NONE, 0, 0};
	}
	s.free = 0;
	s.hand = 0;
	s.epoch++;
}

int32_t Cache::Find(uint32_t shard, uint64_t key) {
	auto slots = Slots(shard);
	for (int32_t i = Buckets(shard)[Mix(key) % header->slots]; i != NONE; i = slots[i].next) {
		if (slots[i].key == key) {
			return i;
		}
	}
	return NONE;
}

void Cache::Unlink(uint32_t shard, int32_t slot) {
	auto slots = Slots(shard);
	auto *at = &Buckets(shard)[Mix(slots[slot].key) % header->slots];
	while (*at != slot) {
		at = &slots[*at].next;
	}
	*at = slots[slot].next;
	slots[slot].used = 0;
}

int32_t Cache::Take(uint32_t shard) {
	auto &s = *reinterpret_cast<Shard *>(static_cast<uint8_t *>(map) + header->shards_at +
	                                      shard * AlignUp(sizeof(Shard), 64));
	auto slots = Slots(shard);
	if (s.free != NONE) {
		auto i = s.free;
		s.free = slots[i].next;
		return i;
	}
	// Every slot is used, so the hand finds one without its reference bit within two rounds
	for (;;) {
		auto i = int32_t(s.hand);
		s.hand = (s.hand + 1) % header->slots;
		if (slots[i].ref) {
			slots[i].ref = 0;
			continue;
		}
		Unlink(shard, i);
		return i;
	}
}

bool Cache::Get(uint32_t member, uint64_t offset, void *dst, uint32_t from, uint32_t n, uint64_t *token) {
	auto key = Key(member, offset);
	auto shard = ShardOf(key);
	auto &s = Lock(shard);
	*token = s.epoch;
	auto i = Find(shard, key);
	if (i != NONE) {
		memcpy(dst, Data(shard, i) + from, n);
		Slots(shard)[i].ref = 1;
	}
	Unlock(shard);
	return i != NONE;
}

uint64_t Cache::Token(uint32_t member, uint64_t offset) {
	auto shard = ShardOf(Key(member, offset));
	auto token = Lock(shard).epoch;
	Unlock(shard);
	return token;
}

void Cache::Put(uint32_t member, uint64_t offset, const void *src, uint64_t token) {
	auto key = Key(member, offset);
	auto shard = ShardOf(key);
	auto &s = Lock(shard);
	if (s.epoch == token && Find(shard, key) == NONE) {
		auto i = Take(shard);
		auto slots = Slots(shard);
		auto &bucket = Buckets(shard)[Mix(key) % header->slots];
		slots[i] = {key, bucket, 1, 0};
		bucket = i;
		memcpy(Data(shard, i), src, header->page);
	}
	Unlock(shard);
}

void Cache::Drop(uint32_t member, uint64_t offset, uint64_t nbytes) {
	if (!nbytes) {
		return;
	}
	uint64_t first = Key(member, offset);
	uint64_t last = Key(member, offset + nbytes - 1);
	for (uint64_t key = first; key <= last;) {
		// The keys up to the end of the group share a shard, which is locked once for them
		uint64_t end = std::min(last, (key >> GROUP_SHIFT << GROUP_SHIFT) + (1U << GROUP_SHIFT) - 1);
		auto shard = ShardOf(key);
		auto &s = Lock(shard);
		for (; key <= end; key++) {
			auto i = Find(shard, key);
			if (i != NONE) {
				Unlink(shard, i);
				Slots(shard)[i].next = s.free;
				s.free = i;
			}
		}
		s.epoch++;
		Unlock(shard);
	}
}

void Cache::Clear() {
	for (uint32_t shard = 0; shard < header->shards; shard++) {
		Lock(shard);
		Empty(shard);
		Unlock(shard);
	}
}

void Cache::HoldForTest(uint32_t member, uint64_t offset) {
	Lock(ShardOf(Key(member, offset)));
}

} // namespace xnvme_usfs
