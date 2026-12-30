// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "wire.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace xnvme_usfs {

//! Consecutive blocks of the pool's address space.
struct Range {
	uint64_t first;
	uint64_t count;
};

inline bool operator==(const Range &a, const Range &b) {
	return a.first == b.first && a.count == b.count;
}

//! Consecutive blocks of a file that are consecutive in the pool's address space.
struct Extent {
	uint64_t logical;
	uint64_t physical;
	uint64_t count;
};

inline bool operator==(const Extent &a, const Extent &b) {
	return a.logical == b.logical && a.physical == b.physical && a.count == b.count;
}

//! A file's extents in the order of their logical blocks. The first starts at block 0 and each of the others where the
//! one before it ends, so only the end of a file can be without blocks.
using Extents = std::vector<Extent>;

//! The number of blocks the extents hold.
inline uint64_t Blocks(const Extents &extents) {
	return extents.empty() ? 0 : extents.back().logical + extents.back().count;
}
//! The extent that holds block 'logical' of the file, or null past the last.
const Extent *Find(const Extents &extents, uint64_t logical);
//! Adds the range at the end, to the last extent where the range follows it in the pool.
void Append(Extents &extents, Range range);
//! Removes the blocks from 'keep' on, and returns them.
std::vector<Range> Cut(Extents &extents, uint64_t keep);
//! The first 'keep' blocks.
Extents Clip(const Extents &extents, uint64_t keep);

//! The bytes an extent takes in the table and in a message.
constexpr uint64_t EXTENT_BYTES = 24;
void Put(Writer &w, const Extents &extents);
//! Throws EPROTO where the extents are not as Extents describes.
Extents GetExtents(Reader &r);

//! How the pool's address space, in blocks, lies on its members: striped over them block by block, as RAID 0. Where the
//! members have different sizes, the space has a zone for each size, as md RAID 0 has: the first is striped over all
//! members up to the size of the smallest, the next over the larger ones up to the size of the smallest of those, and so
//! on.
class Geometry {
public:
	struct Place {
		uint32_t member;
		//! The block's index in the member's data area
		uint64_t index;
	};

	Geometry() = default;
	//! 'members' has the number of blocks of each member.
	explicit Geometry(const std::vector<uint64_t> &members);

	uint64_t Blocks() const {
		return zones.empty() ? 0 : zones.back().end;
	}
	//! Throws EINVAL for a block past the last.
	Place Locate(uint64_t block) const;
	//! Adds to 'counts' how many blocks of the range each member has.
	void Count(Range range, std::vector<uint64_t> &counts) const;

private:
	struct Zone {
		uint64_t first;
		uint64_t end;
		//! The index on each of its members at which the zone starts
		uint64_t row;
		std::vector<uint32_t> members;
	};
	std::vector<Zone> zones;
};

//! The free blocks of the pool's address space, as areas that no other free area touches.
class FreeSpace {
public:
	uint64_t Total() const {
		return total;
	}
	const std::map<uint64_t, uint64_t> &Areas() const {
		return areas;
	}
	//! The blocks must not be free already.
	void Add(Range range);
	//! False, taking none, unless all of the range is free.
	bool TakeAll(Range range);
	//! Takes the free blocks from 'first' on, 'most' at most, and returns how many those are.
	uint64_t TakeAt(uint64_t first, uint64_t most);
	//! Takes 'most' blocks from the start of the smallest area that has them, or the largest area where none has. Some
	//! block must be free.
	Range Take(uint64_t most);

private:
	using Area = std::map<uint64_t, uint64_t>::iterator;
	Area Insert(uint64_t first, uint64_t count);
	void Erase(Area area);

	//! The length of each area by its first block, and the same areas as (length, first block)
	std::map<uint64_t, uint64_t> areas;
	std::set<std::pair<uint64_t, uint64_t>> by_length;
	uint64_t total = 0;
};

} // namespace xnvme_usfs
