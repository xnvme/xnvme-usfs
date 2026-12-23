// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstddef>
#include <cstdint>

namespace xnvme_usfs {

//! A cache of the pool's data in memory that every client of the pool's server maps: 'xnvme usfs serve
//! --cache-size' creates it, and the server passes it to each client with the response to its hello. A page is
//! keyed by its member and its offset on the member, not by a file, so it holds what the drive holds there whichever
//! file the extent belongs to.
//!
//! A page never holds bytes older than the drive's: a write calls Drop for its range before it starts and again
//! once it has completed, and Put takes the token that Get or Token gave before the read from the drive started, so
//! a page read while a write to its shard started or completed is not put in.
//!
//! The pages are split into shards, each under a robust process-shared mutex. A process that dies holding one leaves
//! the shard to the next process that locks it, which empties the shard, since the dead process may have been
//! halfway through changing it. Within a shard, CLOCK chooses the page to evict.
class Cache {
public:
	//! Creates a cache in a memfd, with as many pages of 'page' bytes as fit in 'nbytes', and returns the memfd. The
	//! memory is allocated here, and charged to the calling process. A read of more than 'fill_max' bytes, a scan,
	//! reads past the cache without filling it, so that it does not evict what smaller reads use again; with 0, every
	//! read fills it. Throws EINVAL where 'nbytes' holds fewer than MIN_PAGES pages.
	static int Create(uint64_t nbytes, uint32_t page, uint64_t fill_max = 0);
	static constexpr uint64_t MIN_PAGES = 16;
	//! Below DuckDB's blocks of 256 KiB and above RocksDB's of a few KiB
	static constexpr uint64_t DEFAULT_FILL_MAX = 128 << 10;

	//! Maps the cache in 'fd', from Create in this or another process. Throws EPROTO where 'fd' holds no cache.
	explicit Cache(int fd);
	~Cache();
	Cache(const Cache &) = delete;
	Cache &operator=(const Cache &) = delete;

	uint32_t Page() const;
	//! The 'fill_max' given to Create.
	uint64_t FillMax() const;
	//! Whether a read of 'nbytes' fills the cache where it misses.
	bool Fills(uint64_t nbytes) const;
	//! The bytes of all pages, at most the 'nbytes' given to Create.
	uint64_t Bytes() const;

	//! Where the cache holds the page at 'offset' of member 'member', copies 'n' bytes of it, from 'from' on, to
	//! 'dst' and returns true. Sets 'token' either way, for a Put of the page. 'offset' is a multiple of Page().
	bool Get(uint32_t member, uint64_t offset, void *dst, uint32_t from, uint32_t n, uint64_t *token);
	//! The token of the page for a Put, as Get sets it, without looking the page up.
	uint64_t Token(uint32_t member, uint64_t offset);
	//! Puts in the page at 'offset' of member 'member', Page() bytes at 'src' read from the drive, unless a Drop in
	//! its shard came after 'token'.
	void Put(uint32_t member, uint64_t offset, const void *src, uint64_t token);
	//! Removes every page that holds a byte of [offset, offset + nbytes) of member 'member'.
	void Drop(uint32_t member, uint64_t offset, uint64_t nbytes);

	//! Removes every page, as 'xnvme usfs drop-cache' does before a measurement of reads from the drive.
	void Clear();

	//! Locks the shard of the page and returns without unlocking it, for a test of a process that dies holding it.
	void HoldForTest(uint32_t member, uint64_t offset);

private:
	struct Header;
	struct Shard;
	struct Slot;

	uint64_t Key(uint32_t member, uint64_t offset) const;
	uint32_t ShardOf(uint64_t key) const;
	Shard &Lock(uint32_t shard);
	void Unlock(uint32_t shard);
	void Empty(uint32_t shard);
	int32_t Find(uint32_t shard, uint64_t key);
	void Unlink(uint32_t shard, int32_t slot);
	int32_t Take(uint32_t shard);
	int32_t *Buckets(uint32_t shard);
	Slot *Slots(uint32_t shard);
	uint8_t *Data(uint32_t shard, int32_t slot);

	void *map = nullptr;
	size_t map_bytes = 0;
	Header *header = nullptr;
};

} // namespace xnvme_usfs
