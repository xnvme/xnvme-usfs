// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// The pool's address space: every block of every member is one block of the space, consecutive blocks of a zone are on
// consecutive members, FreeSpace gives what a bitmap of the blocks says is free, from the area it documents, and the
// extents of a file keep the order in which they were appended through merges, cuts and their encoding.

#include "error.hpp"
#include "space.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <random>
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

template <class F>
static int Code(F call) {
	try {
		call();
		return 0;
	} catch (Error &err) {
		return err.Code();
	}
}

static void Placement(const std::vector<uint64_t> &members) {
	Geometry g(members);
	uint64_t total = 0;
	std::vector<std::vector<bool>> seen;
	for (auto n : members) {
		total += n;
		seen.emplace_back(n, false);
	}
	CHECK(g.Blocks() == total);
	uint64_t smallest = *std::min_element(members.begin(), members.end());
	std::vector<std::vector<uint64_t>> below(1, std::vector<uint64_t>(members.size(), 0));
	for (uint64_t b = 0; b < g.Blocks(); b++) {
		auto p = g.Locate(b);
		CHECK(p.member < members.size() && p.index < members[p.member] && !seen[p.member][p.index]);
		seen[p.member][p.index] = true;
		if (b < smallest * members.size()) {
			CHECK(p.member == b % members.size() && p.index == b / members.size());
		} else {
			CHECK(members[p.member] > smallest);
		}
		below.push_back(below.back());
		below.back()[p.member]++;
	}
	CHECK(Code([&] { g.Locate(total); }) == EINVAL);
	for (uint64_t from = 0; from <= total; from++) {
		for (uint64_t to = from; to <= total; to++) {
			std::vector<uint64_t> counts(members.size(), 0);
			g.Count({from, to - from}, counts);
			for (size_t m = 0; m < members.size(); m++) {
				CHECK(counts[m] == below[to][m] - below[from][m]);
			}
		}
	}
}

//! The free areas of a bitmap, as (first, length)
static std::vector<Range> AreasOf(const std::vector<bool> &free) {
	std::vector<Range> areas;
	for (uint64_t i = 0; i < free.size(); i++) {
		if (!free[i]) {
			continue;
		}
		if (i && free[i - 1]) {
			areas.back().count++;
		} else {
			areas.push_back({i, 1});
		}
	}
	return areas;
}

static void Space() {
	constexpr uint64_t N = 200;
	std::mt19937_64 random(1);
	FreeSpace space;
	std::vector<bool> free(N, false);
	std::vector<Range> taken = {{0, N}};
	auto mark = [&](Range r, bool value) {
		for (uint64_t i = r.first; i < r.first + r.count; i++) {
			CHECK(free[i] != value);
			free[i] = value;
		}
	};
	for (int round = 0; round < 20000; round++) {
		uint64_t most = 1 + random() % 40;
		if (random() % 2 && !taken.empty()) {
			// A part of what is taken, so that areas grow at either end, at both and at neither
			size_t i = random() % taken.size();
			auto r = taken[i];
			taken.erase(taken.begin() + ptrdiff_t(i));
			uint64_t skip = random() % r.count;
			uint64_t n = 1 + random() % (r.count - skip);
			if (skip) {
				taken.push_back({r.first, skip});
			}
			if (skip + n < r.count) {
				taken.push_back({r.first + skip + n, r.count - skip - n});
			}
			space.Add({r.first + skip, n});
			mark({r.first + skip, n}, true);
		} else if (random() % 2 && space.Total()) {
			auto areas = AreasOf(free);
			uint64_t longest = 0, fits = UINT64_MAX;
			for (auto &a : areas) {
				longest = std::max(longest, a.count);
				if (a.count >= most) {
					fits = std::min(fits, a.count);
				}
			}
			auto r = space.Take(most);
			CHECK(r.count == std::min(most, longest));
			auto from = std::find_if(areas.begin(), areas.end(), [&](const Range &a) { return a.first == r.first; });
			CHECK(from != areas.end() && from->count == (fits == UINT64_MAX ? longest : fits));
			mark(r, false);
			taken.push_back(r);
		} else {
			uint64_t first = random() % N;
			uint64_t run = 0;
			while (first + run < N && free[first + run]) {
				run++;
			}
			if (random() % 2) {
				uint64_t n = space.TakeAt(first, most);
				CHECK(n == std::min(run, most));
				if (n) {
					mark({first, n}, false);
					taken.push_back({first, n});
				}
			} else {
				bool all = space.TakeAll({first, most});
				CHECK(all == (run >= most));
				if (all) {
					mark({first, most}, false);
					taken.push_back({first, most});
				}
			}
		}
		auto areas = AreasOf(free);
		CHECK(space.Total() == uint64_t(std::count(free.begin(), free.end(), true)));
		CHECK(space.Areas().size() == areas.size());
		auto have = space.Areas().begin();
		for (size_t i = 0; i < areas.size() && have != space.Areas().end(); i++, ++have) {
			CHECK(have->first == areas[i].first && have->second == areas[i].count);
		}
		if (failures) {
			return;
		}
	}
}

static void Files() {
	std::mt19937_64 random(2);
	Extents extents;
	std::vector<uint64_t> blocks;
	size_t most = 0;
	for (int round = 0; round < 5000; round++) {
		if (random() % 3) {
			uint64_t n = 1 + random() % 9;
			// Half of the time where the last extent ends, to which the range is then added
			uint64_t first = !blocks.empty() && random() % 2 ? blocks.back() + 1 : 1000 + 100 * (random() % 1000);
			bool merges = !blocks.empty() && first == blocks.back() + 1;
			auto before = extents.size();
			Append(extents, {first, n});
			CHECK(extents.size() == before + !merges);
			for (uint64_t i = 0; i < n; i++) {
				blocks.push_back(first + i);
			}
		} else {
			uint64_t keep = random() % (blocks.size() + 3);
			auto clipped = Clip(extents, keep);
			uint64_t before = blocks.size(), gone = 0;
			for (auto &r : Cut(extents, keep)) {
				for (uint64_t i = 0; i < r.count; i++) {
					CHECK(std::find(blocks.begin() + ptrdiff_t(keep), blocks.end(), r.first + i) != blocks.end());
				}
				gone += r.count;
			}
			blocks.resize(std::min<uint64_t>(keep, blocks.size()));
			CHECK(gone == before - blocks.size());
			CHECK(clipped == extents);
		}
		most = std::max(most, extents.size());
		CHECK(Blocks(extents) == blocks.size());
		for (uint64_t i = 0; i < blocks.size(); i++) {
			auto e = Find(extents, i);
			CHECK(e && e->physical + (i - e->logical) == blocks[i]);
		}
		CHECK(!Find(extents, blocks.size()));
		if (failures) {
			return;
		}
	}
	CHECK(most > 3);

	Extents some = {{0, 7, 2}, {2, 100, 5}};
	Writer w;
	Put(w, some);
	CHECK(w.buf.size() == 4 + 2 * EXTENT_BYTES);
	Reader r(w.buf.data(), w.buf.size());
	CHECK(GetExtents(r) == some && !r.Remaining());
	Reader cut(w.buf.data(), w.buf.size() - 1);
	CHECK(Code([&] { GetExtents(cut); }) == EPROTO);
	for (auto &bad : {Extents {{1, 7, 2}}, Extents {{0, 7, 0}}, Extents {{0, 7, 2}, {3, 100, 5}},
	                  Extents {{0, UINT64_MAX, 2}}}) {
		Writer b;
		Put(b, bad);
		Reader from(b.buf.data(), b.buf.size());
		CHECK(Code([&] { GetExtents(from); }) == EPROTO);
	}
}

int main() {
	for (auto &members : std::vector<std::vector<uint64_t>> {
	         {7}, {5, 5}, {4, 4, 4, 4, 4}, {3, 6}, {6, 3}, {4, 9, 2}, {5, 5, 2}, {1, 8, 4, 8, 3}}) {
		Placement(members);
	}
	Space();
	Files();
	if (failures) {
		fprintf(stderr, "xnvme-test-usfs-space: %d failures\n", failures);
		return 1;
	}
	printf("xnvme-test-usfs-space: ok\n");
	return 0;
}
