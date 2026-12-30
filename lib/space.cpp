// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#include "space.hpp"

#include "error.hpp"

#include <algorithm>
#include <cerrno>
#include <iterator>

namespace xnvme_usfs {

const Extent *Find(const Extents &extents, uint64_t logical) {
	if (logical >= Blocks(extents)) {
		return nullptr;
	}
	auto after = std::upper_bound(extents.begin(), extents.end(), logical,
	                              [](uint64_t block, const Extent &e) { return block < e.logical; });
	return &*std::prev(after);
}

void Append(Extents &extents, Range range) {
	if (!extents.empty() && extents.back().physical + extents.back().count == range.first) {
		extents.back().count += range.count;
	} else {
		extents.push_back({Blocks(extents), range.first, range.count});
	}
}

std::vector<Range> Cut(Extents &extents, uint64_t keep) {
	std::vector<Range> removed;
	while (Blocks(extents) > keep) {
		auto &e = extents.back();
		uint64_t kept = keep > e.logical ? keep - e.logical : 0;
		removed.push_back({e.physical + kept, e.count - kept});
		if (kept) {
			e.count = kept;
		} else {
			extents.pop_back();
		}
	}
	return removed;
}

Extents Clip(const Extents &extents, uint64_t keep) {
	auto last = Find(extents, keep);
	if (!last) {
		return extents;
	}
	Extents clipped(extents.data(), last);
	if (keep > last->logical) {
		clipped.push_back({last->logical, last->physical, keep - last->logical});
	}
	return clipped;
}

void Put(Writer &w, const Extents &extents) {
	w.U32(uint32_t(extents.size()));
	for (auto &e : extents) {
		w.U64(e.logical);
		w.U64(e.physical);
		w.U64(e.count);
	}
}

Extents GetExtents(Reader &r) {
	auto n = r.U32();
	if (n > r.Remaining() / EXTENT_BYTES) {
		Fail(EPROTO, "xnvme usfs: truncated message");
	}
	Extents extents(n);
	uint64_t next = 0;
	for (auto &e : extents) {
		e.logical = r.U64();
		e.physical = r.U64();
		e.count = r.U64();
		if (e.logical != next || !e.count || e.count > UINT64_MAX - next || e.count > UINT64_MAX - e.physical) {
			Fail(EPROTO, "xnvme usfs: an extent of %llu blocks at block %llu, where block %llu is next",
			     (unsigned long long)e.count, (unsigned long long)e.logical, (unsigned long long)next);
		}
		next += e.count;
	}
	return extents;
}

Geometry::Geometry(const std::vector<uint64_t> &members) {
	uint64_t row = 0;
	for (;;) {
		Zone zone = {};
		uint64_t rows = UINT64_MAX;
		for (size_t m = 0; m < members.size(); m++) {
			if (members[m] > row) {
				zone.members.push_back(uint32_t(m));
				rows = std::min(rows, members[m] - row);
			}
		}
		if (zone.members.empty()) {
			return;
		}
		zone.first = Blocks();
		zone.end = zone.first + rows * zone.members.size();
		zone.row = row;
		row += rows;
		zones.push_back(std::move(zone));
	}
}

Geometry::Place Geometry::Locate(uint64_t block) const {
	for (auto &z : zones) {
		if (block < z.end) {
			uint64_t n = z.members.size();
			uint64_t at = block - z.first;
			return {z.members[at % n], z.row + at / n};
		}
	}
	Fail(EINVAL, "xnvme usfs: block %llu is past the pool's %llu", (unsigned long long)block,
	     (unsigned long long)Blocks());
}

void Geometry::Count(Range range, std::vector<uint64_t> &counts) const {
	for (auto &z : zones) {
		uint64_t from = std::max(range.first, z.first);
		uint64_t to = std::min(range.first + range.count, z.end);
		if (from >= to) {
			continue;
		}
		uint64_t n = z.members.size();
		for (uint64_t i = 0; i < n; i++) {
			// The blocks of member i below a block of the zone
			auto below = [&](uint64_t block) { return (block - z.first + n - 1 - i) / n; };
			counts[z.members[i]] += below(to) - below(from);
		}
	}
}

FreeSpace::Area FreeSpace::Insert(uint64_t first, uint64_t count) {
	by_length.insert({count, first});
	total += count;
	return areas.emplace(first, count).first;
}

void FreeSpace::Erase(Area area) {
	by_length.erase({area->second, area->first});
	total -= area->second;
	areas.erase(area);
}

void FreeSpace::Add(Range range) {
	uint64_t first = range.first;
	uint64_t end = range.first + range.count;
	auto next = areas.lower_bound(first);
	if (next != areas.end() && next->first == end) {
		end += next->second;
		auto merged = next++;
		Erase(merged);
	}
	if (next != areas.begin()) {
		auto before = std::prev(next);
		if (before->first + before->second == first) {
			first = before->first;
			Erase(before);
		}
	}
	Insert(first, end - first);
}

uint64_t FreeSpace::TakeAt(uint64_t first, uint64_t most) {
	auto area = areas.upper_bound(first);
	if (area == areas.begin() || !most) {
		return 0;
	}
	--area;
	uint64_t start = area->first;
	uint64_t end = start + area->second;
	if (first >= end) {
		return 0;
	}
	uint64_t taken = std::min(most, end - first);
	Erase(area);
	if (first > start) {
		Insert(start, first - start);
	}
	if (first + taken < end) {
		Insert(first + taken, end - first - taken);
	}
	return taken;
}

bool FreeSpace::TakeAll(Range range) {
	auto area = areas.upper_bound(range.first);
	if (area == areas.begin()) {
		return false;
	}
	--area;
	uint64_t within = range.first - area->first;
	if (within >= area->second || range.count > area->second - within) {
		return false;
	}
	TakeAt(range.first, range.count);
	return true;
}

Range FreeSpace::Take(uint64_t most) {
	auto area = by_length.lower_bound({most, 0});
	if (area == by_length.end()) {
		--area;
	}
	uint64_t first = area->second;
	return {first, TakeAt(first, most)};
}

} // namespace xnvme_usfs
