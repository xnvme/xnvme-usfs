// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#include "session.hpp"

#include "error.hpp"
#include "trace.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <unistd.h>

namespace xnvme_usfs {

File::File(std::shared_ptr<Session> session_p, std::string name_p, Opened opened)
    : session(std::move(session_p)), handle(opened.handle), name(std::move(name_p)), size(opened.size),
      extents(std::move(opened.extents)), zeroed(Blocks(extents)), modified(opened.modified) {
}

File::~File() {
	// No other thread has the file once its last handle goes, so 'name' needs no lock here
	XNVME_USFS_TRACE("close", name, size);
	try {
		std::lock_guard<std::mutex> guard(lock);
		WriteStage();
	} catch (...) { // NOLINT: a destructor cannot report; a handle's close calls Flush, which can
	}
	if (stage) {
		session->DmaMember().FreeDma(stage);
	}
	session->Closed(*this);
}

std::string File::Name() {
	std::lock_guard<std::mutex> guard(lock);
	return name;
}

uint64_t File::Size() {
	XNVME_USFS_TRACE("size", Name());
	std::lock_guard<std::mutex> guard(lock);
	return size + Pending();
}

//! The bytes of a range that ZeroRange splits into pieces at a time
static constexpr uint64_t ZERO_WINDOW = 1ULL << 30;

std::vector<File::Piece> File::Pieces(uint64_t nbytes, uint64_t offset) {
	std::vector<Piece> pieces;
	auto bs = session->block_size;
	auto e = Find(extents, offset / bs);
	while (nbytes > 0) {
		uint64_t block = offset / bs;
		uint64_t within = offset % bs;
		if (e && block == e->logical + e->count) {
			e = e == &extents.back() ? nullptr : e + 1;
		}
		if (!e) {
			pieces.push_back({true, 0, 0, nbytes, nullptr, nullptr, 0, 0});
			break;
		}
		uint64_t n = std::min(nbytes, bs - within);
		auto place = session->geometry.Locate(e->physical + (block - e->logical));
		uint64_t at = session->client.Pool().data_offset + place.index * bs + within;
		// The blocks of a pool of one member, or of a zone of one, follow each other on it
		if (!pieces.empty() && pieces.back().index == place.member && pieces.back().at + pieces.back().nbytes == at) {
			pieces.back().nbytes += n;
		} else {
			pieces.push_back({false, place.member, at, n, nullptr, nullptr, 0, 0});
		}
		offset += n;
		nbytes -= n;
	}
	return pieces;
}

static void RequestDone(Completion *c, void *arg) {
	auto r = static_cast<Request *>(arg);
	if (r->cache) {
		for (auto &w : r->written) {
			r->cache->Drop(w.member, w.offset, w.nbytes);
		}
		uint64_t page = r->cache->Page();
		for (auto &f : r->fills) {
			if (c->status) {
				break;
			}
			for (size_t i = 0; i < f.tokens.size(); i++) {
				r->cache->Put(f.member, f.offset + i * page, f.pages + i * page, f.tokens[i]);
			}
			if (f.bounce) {
				memcpy(f.to, f.pages + f.skip, f.copy);
			}
		}
		r->fills.clear();
		r->written.clear();
	}
	if (r->writing) {
		(*r->writing)--;
		r->writing = nullptr;
	}
	r->status = c->status;
	r->done = true;
}

//! Waits until no command of the calling thread uses the request, after a failure.
static void Settle(Request &r) {
	for (auto m : r.members) {
		try {
			m->Finish();
		} catch (Error &) { // NOLINT: the caller reports the first failure
		}
	}
}

void File::Submit(Request &r) {
	XNVME_USFS_TRACE(r.op == Io::READ ? "submit_read" : "submit_write", Name(), r.offset, r.nbytes);
	Start(r);
}

void File::Start(Request &r) {
	r.done = false;
	r.status = 0;
	r.result = 0;
	r.members.clear();
	r.cache = session->cache.get();
	r.fills.clear();
	r.written.clear();
	r.writing = nullptr;
	r.completion = Completion();
	r.completion.done = RequestDone;
	r.completion.arg = &r;
	// The submission counts as one part, so the request cannot complete before every piece is started
	r.completion.outstanding = 1;
	try {
		session->client.RequireServer();
		std::vector<Piece> pieces;
		std::unique_lock<std::mutex> guard(lock);
		// Whether 'lock' is kept until the writes are started
		bool keep = false;
		{
			uint64_t bs = session->lba_size;
			if (r.op == Io::WRITE && !r.direct && r.nbytes) {
				Modify();
				writing++;
				r.writing = &writing;
			}
			if (r.direct) {
				// The block holding the end lies on the drive whole unless appends to it wait in the stage
				uint64_t end = Pending() ? size / bs * bs : (size + bs - 1) / bs * bs;
				if (r.op != Io::READ || r.offset % bs || r.nbytes % bs || r.offset + r.nbytes > end) {
					Fail(EINVAL,
					     "xnvme usfs: a direct %s of %llu bytes at %llu of '%s', of %llu bytes, is not of whole "
					     "blocks on the drives",
					     r.op == Io::READ ? "read" : "write", (unsigned long long)r.nbytes,
					     (unsigned long long)r.offset, name.c_str(), (unsigned long long)size);
				}
				pieces = Pieces(r.nbytes, r.offset);
				for (auto &p : pieces) {
					if (p.hole) {
						Fail(EINVAL, "xnvme usfs: a direct read of '%s' at %llu meets a hole", name.c_str(),
						     (unsigned long long)r.offset);
					}
				}
				r.result = r.nbytes;
			} else if (r.op == Io::READ) {
				uint64_t end = size + Pending();
				r.result = r.offset >= end ? 0 : std::min(r.nbytes, end - r.offset);
				uint64_t stored = r.offset >= size ? 0 : std::min(r.result, size - r.offset);
				pieces = Pieces(stored, r.offset);
				if (r.result > stored) {
					memcpy(static_cast<uint8_t *>(r.buf) + stored, stage + (r.offset + stored - stage_at),
					       r.result - stored);
				}
			} else if (!r.nbytes) {
				// A write of no bytes past the end does not move it
				r.result = 0;
			} else if (r.offset == size + Pending() &&
			           (Pending() || size % bs || r.nbytes % bs || Held(r.nbytes))) {
				LoadStage();
				// Leased now, so that the append fails where the pool is full, and not the sync or truncate after it
				LeaseTo(r.offset + r.nbytes);
				Stage(static_cast<const uint8_t *>(r.buf), r.nbytes);
				if (!Held(r.nbytes)) {
					WriteStage();
				}
				dirty = true;
				r.result = r.nbytes;
			} else if (r.offset + r.nbytes <= size / bs * bs) {
				// Below the block holding the end, so the stage does not hold these bytes; a truncate that grew the
				// file leased nothing for them
				LeaseTo(r.offset + r.nbytes);
				dirty = true;
				r.result = r.nbytes;
				pieces = Pieces(r.result, r.offset);
			} else {
				WriteStage();
				stage_at = NO_STAGE;
				LeaseTo(r.offset + r.nbytes);
				// The bytes between the end and a write past it are part of the file and read as zeros. The new size takes
				// effect before the write completes, so a read that races the write may return what the extents held before.
				if (r.offset > size) {
					ZeroRange(size, r.offset);
				}
				size = std::max(size, r.offset + r.nbytes);
				// An append from another thread reads the block holding the end before it adds to it, so it waits until
				// this write, which BeginWrite completes where it covers a block in part, is on the drive
				keep = (r.offset + r.nbytes) % bs != 0;
				dirty = true;
				r.result = r.nbytes;
				pieces = Pieces(r.result, r.offset);
			}
		}
		if (!keep) {
			guard.unlock();
		}
		auto bytes = static_cast<uint8_t *>(r.buf);
		uint64_t at = 0;
		for (auto &p : pieces) {
			if (p.hole) {
				memset(bytes + at, 0, p.nbytes);
			} else if (r.cache && r.op == Io::READ && !r.direct && !r.uncached) {
				ReadCached(r, p, bytes + at, r.cache->Fills(r.nbytes));
			} else {
				p.buf = bytes + at;
				p.where = p.at;
				if (r.op == Io::WRITE && r.cache) {
					r.cache->Drop(p.index, p.at, p.nbytes);
					r.written.push_back({p.index, p.at, p.nbytes});
				}
				Transfer(r, p);
			}
			at += p.nbytes;
		}
		Begin(r, pieces);
		if (keep) {
			guard.unlock();
		}
		// xNVMe's upcie queues hold a command until polled, so polling here starts the commands before the caller waits
		for (auto m : r.members) {
			m->Reap();
		}
	} catch (Error &err) {
		// The commands already started write into the caller's buffer, so they must complete before the request does
		Settle(r);
		if (!r.completion.status) {
			r.completion.status = err.Code() ? err.Code() : EIO;
			r.completion.why = err.what();
		}
	}
	if (--r.completion.outstanding == 0) {
		RequestDone(&r.completion, &r);
	}
}

void File::ReadCached(Request &r, Piece &p, uint8_t *out, bool fill) {
	auto &cache = *session->cache;
	uint64_t page = cache.Page();
	uint32_t member = p.index;
	uint64_t where = p.at;
	uint64_t lo = where / page * page;
	uint64_t hi = (where + p.nbytes + page - 1) / page * page;
	std::vector<uint64_t> tokens((hi - lo) / page);
	bool held = true;
	for (size_t i = 0; i < tokens.size(); i++) {
		uint64_t at = lo + i * page;
		if (held) {
			uint64_t from = std::max(at, where);
			uint64_t to = std::min(at + page, where + p.nbytes);
			held = cache.Get(member, at, out + (from - where), uint32_t(from - at), uint32_t(to - from), &tokens[i]);
		} else if (!fill) {
			break;
		} else {
			tokens[i] = cache.Token(member, at);
		}
	}
	if (held) {
		session->cache_hits++;
		return;
	}
	session->cache_misses++;
	Transfer(r, p);
	if (!fill) {
		p.buf = out;
		p.where = where;
		return;
	}
	// The pages are read whole, into the caller's buffer where the piece is whole pages
	Request::Fill f = {};
	f.member = member;
	f.offset = lo;
	f.nbytes = hi - lo;
	f.tokens = std::move(tokens);
	if (lo == where && hi == where + p.nbytes) {
		f.pages = out;
	} else {
		f.bounce.reset(new uint8_t[hi - lo], std::default_delete<uint8_t[]>());
		f.pages = f.bounce.get();
		f.to = out;
		f.skip = where - lo;
		f.copy = p.nbytes;
	}
	r.fills.push_back(std::move(f));
	auto &added = r.fills.back();
	p.buf = added.pages;
	p.where = added.offset;
	p.left = added.nbytes;
}

void File::Transfer(Request &r, Piece &p) {
	p.member = &session->MemberAt(p.index);
	p.left = p.nbytes;
	if (std::find(r.members.begin(), r.members.end(), p.member) == r.members.end()) {
		r.members.push_back(p.member);
	}
}

void File::Begin(Request &r, std::vector<Piece> &pieces) {
	auto begin = [&](Piece &p, uint64_t n) {
		// A large request takes long enough that the server may exit, and the next one start, while it is submitted
		session->client.RequireServer();
		if (r.direct) {
			p.member->BeginReadDirect(p.buf, n, p.where, &r.completion);
		} else if (r.op == Io::READ) {
			p.member->BeginRead(p.buf, n, p.where, &r.completion);
		} else {
			p.member->BeginWrite(p.buf, n, p.where, &r.completion);
		}
		p.buf += n;
		p.where += n;
		p.left -= n;
	};
	if (r.members.size() == 1) {
		for (auto &p : pieces) {
			if (p.left) {
				begin(p, p.left);
			}
		}
		return;
	}
	std::vector<size_t> next(r.members.size(), 0);
	for (bool more = true; more;) {
		more = false;
		for (size_t i = 0; i < next.size(); i++) {
			auto &at = next[i];
			while (at < pieces.size() && (pieces[at].member != r.members[i] || !pieces[at].left)) {
				at++;
			}
			if (at < pieces.size()) {
				auto &p = pieces[at];
				begin(p, std::min(p.left, p.member->TurnBytes(p.where)));
				more = true;
			}
		}
	}
}

void File::Modify() {
	if (!modified) {
		session->client.Modify(handle);
		modified = true;
	}
}

Stat File::StatOpen() {
	std::lock_guard<std::mutex> guard(lock);
	if (raced) {
		session->client.Modify(handle);
	}
	// Counted before the caller can read the file, so a write that lands later is not missed
	raced = writing > 0;
	modified = false;
	auto st = session->client.StatName(name);
	st.size = size + Pending();
	return st;
}

void File::LeaseTo(uint64_t end) {
	uint64_t need = (end + session->block_size - 1) / session->block_size;
	uint64_t have = Blocks(extents);
	Add(need > have ? session->client.Lease(handle, need - have) : std::vector<Range>());
}

void File::Add(const std::vector<Range> &ranges) {
	for (auto &range : ranges) {
		Append(extents, range);
	}
	if (Blocks(extents) > zeroed) {
		uint64_t kept = zeroed * session->block_size;
		try {
			ZeroRange(kept, size);
		} catch (Error &) {
			// The range has no data yet. Given back, its blocks read as zeros again and not as an earlier file
			Cut(extents, zeroed);
			session->client.Truncate(handle, kept);
			session->client.Truncate(handle, size);
			// The first of the two lowered the size that the next table has for the file, whoever has it written
			dirty = true;
			session->SyncMembers();
			session->client.Commit(handle, size);
			throw;
		}
		zeroed = Blocks(extents);
	}
}

void File::ZeroRange(uint64_t from, uint64_t to) {
	to = std::min(to, Blocks(extents) * session->block_size);
	if (from >= to) {
		return;
	}
	uint64_t bs = session->lba_size;
	uint64_t head = std::min((from + bs - 1) / bs * bs, to);
	uint64_t tail = std::max(to / bs * bs, head);
	// A part of a block is written as bytes, which keeps the rest of the block
	auto bytes = [&](uint64_t at, uint64_t end) {
		std::vector<uint8_t> zeros(end - at, 0);
		for (auto &p : Pieces(end - at, at)) {
			session->client.RequireServer();
			session->Overwrite(p.index, p.at, p.nbytes,
			                   [&]() { session->MemberAt(p.index).Write(zeros.data(), p.nbytes, p.at); });
		}
	};
	if (head > from) {
		bytes(from, head);
	}
	auto zero = [&](const Piece &p) {
		session->client.RequireServer();
		session->Overwrite(p.index, p.at, p.nbytes, [&]() { session->MemberAt(p.index).Zero(p.at, p.nbytes); });
	};
	// The blocks that a striped range has on one member follow each other there, and are zeroed as one range
	while (head < tail) {
		uint64_t n = std::min(tail - head, ZERO_WINDOW);
		std::vector<Piece> runs;
		for (auto &p : Pieces(n, head)) {
			auto run = std::find_if(runs.begin(), runs.end(), [&](const Piece &r) { return r.index == p.index; });
			if (run == runs.end()) {
				runs.push_back(p);
			} else if (run->at + run->nbytes == p.at) {
				run->nbytes += p.nbytes;
			} else {
				zero(*run);
				*run = p;
			}
		}
		for (auto &run : runs) {
			zero(run);
		}
		head += n;
	}
	if (to > tail) {
		bytes(tail, to);
	}
}

bool File::Held(uint64_t nbytes) const {
	return session->buffer_appends && nbytes < session->DmaMember().CommandBytes();
}

uint64_t File::Pending() const {
	return stage_at == NO_STAGE ? 0 : stage_at + stage_fill - size;
}

void File::LoadStage() {
	if (stage_at != NO_STAGE) {
		return;
	}
	uint64_t bs = session->lba_size;
	if (!stage) {
		auto &m = session->DmaMember();
		stage_nbytes = std::max<uint64_t>(m.CommandBytes() / bs * bs, bs);
		stage = static_cast<uint8_t *>(m.AllocDma(stage_nbytes));
	}
	uint64_t start = size / bs * bs;
	uint64_t head = size - start;
	memset(stage, 0, stage_nbytes);
	// Only a block holding bytes of the file is read, and not one a truncate grew the file to. Past the end the drive
	// may hold what an earlier file wrote, so the stage holds zeros there instead.
	if (head && start / session->block_size < Blocks(extents)) {
		auto piece = Pieces(bs, start).front();
		auto &m = session->MemberAt(piece.index);
		Completion c;
		c.outstanding = 1;
		m.BeginReadDirect(stage, bs, piece.at, &c);
		c.outstanding--;
		struct Tail {
			Member *m;
			Completion *c;
		} tail {&m, &c};
		PacedWait(
		    WaitClass(bs),
		    [](void *arg) {
			    auto t = static_cast<Tail *>(arg);
			    t->m->Reap();
			    return !t->c->outstanding;
		    },
		    &tail);
		if (c.status) {
			Fail(c.status, "xnvme usfs: reading the last block of '%s' failed: %s", name.c_str(), c.why.c_str());
		}
		memset(stage + head, 0, bs - head);
	}
	stage_at = start;
	stage_fill = head;
}

void File::Stage(const uint8_t *bytes, uint64_t nbytes) {
	while (nbytes) {
		uint64_t take = std::min(nbytes, stage_nbytes - stage_fill);
		memcpy(stage + stage_fill, bytes, take);
		stage_fill += take;
		bytes += take;
		nbytes -= take;
		if (stage_fill == stage_nbytes) {
			WriteStage();
		}
	}
}

void File::WriteStage() {
	if (!Pending()) {
		return;
	}
	session->client.RequireServer();
	uint64_t bs = session->lba_size;
	uint64_t padded = (stage_fill + bs - 1) / bs * bs;
	LeaseTo(stage_at + padded);
	Completion c;
	c.outstanding = 1;
	std::vector<Member *> used;
	uint64_t at = 0;
	auto pieces = Pieces(padded, stage_at);
	// The pool's cache drops the blocks before the write starts and again once it has completed
	auto drop = [&]() {
		for (auto &p : pieces) {
			if (session->cache) {
				session->cache->Drop(p.index, p.at, p.nbytes);
			}
		}
	};
	drop();
	try {
		for (auto &p : pieces) {
			auto &m = session->MemberAt(p.index);
			if (std::find(used.begin(), used.end(), &m) == used.end()) {
				used.push_back(&m);
			}
			m.BeginWriteDirect(stage + at, p.nbytes, p.at, &c);
			at += p.nbytes;
		}
	} catch (Error &) {
		// Commands already started report to 'c', so they must complete before 'c' goes out of scope
		for (auto m : used) {
			try {
				m->Finish();
			} catch (Error &) { // NOLINT: the first failure is the one passed on
			}
		}
		drop();
		throw;
	}
	c.outstanding--;
	struct Landing {
		std::vector<Member *> *used;
		Completion *c;
	} landing {&used, &c};
	PacedWait(
	    WaitClass(padded),
	    [](void *arg) {
		    auto l = static_cast<Landing *>(arg);
		    for (auto m : *l->used) {
			    m->Reap();
		    }
		    return !l->c->outstanding;
	    },
	    &landing);
	drop();
	if (c.status) {
		Fail(c.status, "xnvme usfs: writing %llu bytes at %llu to '%s' failed: %s", (unsigned long long)padded,
		     (unsigned long long)stage_at, name.c_str(), c.why.c_str());
	}
	size = stage_at + stage_fill;
	// The block holding the new end stays in the stage, moved to its start: a move of less than a block, once per write
	// of the stage
	uint64_t keep = size / bs * bs - stage_at;
	if (keep) {
		uint64_t head = stage_fill - keep;
		memmove(stage, stage + keep, head);
		memset(stage + head, 0, stage_fill - head);
		stage_at += keep;
		stage_fill = head;
	}
}

void File::Flush() {
	std::lock_guard<std::mutex> guard(lock);
	WriteStage();
}

bool Poll(Request &r) {
	for (auto m : r.members) {
		if (r.done) {
			break;
		}
		m->Reap();
	}
	return r.done;
}

void Wait(Request &r) {
	PacedWait(
	    WaitClass(r.nbytes), [](void *arg) { return Poll(*static_cast<Request *>(arg)); }, &r);
}

//! Wait for a request on the caller's stack: commands still in flight where polling fails would write to it later.
static void WaitOrSettle(Request &r) {
	try {
		Wait(r);
	} catch (Error &) {
		Settle(r);
		throw;
	}
}

uint64_t File::Read(void *buffer, uint64_t nbytes, uint64_t offset, bool uncached) {
	Request r;
	r.op = Io::READ;
	r.uncached = uncached;
	r.buf = buffer;
	r.nbytes = nbytes;
	r.offset = offset;
	XNVME_USFS_TRACE("read", Name(), offset, nbytes);
	Start(r);
	WaitOrSettle(r);
	if (r.status) {
		Fail(r.status, "xnvme usfs: read of %llu bytes at %llu from '%s' failed: %s", (unsigned long long)nbytes,
		     (unsigned long long)offset, Name().c_str(), r.completion.why.c_str());
	}
	return r.result;
}

void File::Write(const void *buffer, uint64_t nbytes, uint64_t offset) {
	Request r;
	r.op = Io::WRITE;
	r.buf = const_cast<void *>(buffer);
	r.nbytes = nbytes;
	r.offset = offset;
	XNVME_USFS_TRACE("write", Name(), offset, nbytes);
	Start(r);
	WaitOrSettle(r);
	if (r.status) {
		Fail(r.status, "xnvme usfs: write of %llu bytes at %llu to '%s' failed: %s", (unsigned long long)nbytes,
		     (unsigned long long)offset, Name().c_str(), r.completion.why.c_str());
	}
}

void File::Sync() {
	XNVME_USFS_TRACE("sync", Name());
	std::lock_guard<std::mutex> guard(lock);
	WriteStage();
	if (!dirty) {
		return;
	}
	// A write in flight now may land after the flush, so the next sync flushes and commits again
	bool more = writing > 0;
	// The data must be on the drive before a map that names it is.
	session->SyncMembers();
	session->client.Commit(handle, size);
	dirty = more;
}

void File::Allocate(uint64_t nbytes) {
	XNVME_USFS_TRACE("allocate", Name(), nbytes);
	std::lock_guard<std::mutex> guard(lock);
	Add(session->client.Allocate(handle, nbytes));
	dirty = true;
}

void File::Truncate(uint64_t new_size) {
	XNVME_USFS_TRACE("truncate", Name(), new_size);
	std::lock_guard<std::mutex> guard(lock);
	WriteStage();
	// The bytes past a smaller size may stay as they are: a later write past the end or a larger size zeroes them.
	// The bytes up to a larger size read as zeros.
	auto cut = [&](uint64_t to) {
		session->client.Truncate(handle, to);
		auto keep = (to + session->block_size - 1) / session->block_size;
		Cut(extents, keep);
		zeroed = std::min(zeroed, keep);
	};
	if (new_size > size) {
		// The blocks not used yet are given back, so that the added range is a hole instead of up to 64 MiB of zeros
		if (Blocks(extents) * session->block_size >= size + session->block_size) {
			cut(size);
		}
		ZeroRange(size, new_size);
	}
	cut(new_size);
	stage_at = NO_STAGE;
	size = new_size;
	dirty = true;
}

Session::Session(const std::string &pool_p, const std::string &socket_path_p, const Access &access)
    : pool(pool_p), socket_path(socket_path_p), client(socket_path_p, pool_p) {
	block_size = client.Pool().block_size;
	geometry = Geometry(client.Pool().blocks);
	for (auto &m : client.Pool().members) {
		members.push_back(std::unique_ptr<Member>(new Member(m, access)));
		lba_size = std::max(lba_size, members.back()->BlockSize());
	}
	if (client.Pool().cache_fd >= 0) {
		cache.reset(new Cache(client.Pool().cache_fd));
	}
	auto buffer = getenv("XNVME_USFS_APPEND_BUFFER");
	buffer_appends = !buffer || strcmp(buffer, "0") != 0;
	auto stats = getenv("XNVME_USFS_STATS");
	if (stats && *stats) {
		sampler = std::thread(&Session::Sample, this, std::string(stats));
	}
}

Session::~Session() {
	if (sampler.joinable()) {
		stop_sampling = true;
		sampler.join();
	}
}

//! Samples each member's commands in flight every millisecond, as the kernel's io_ticks and weighted time count the
//! drive's, and appends a line per member to 'path' every second and at the end: the time, the process, the member,
//! then since the start the samples, those with a command and with a read in flight, the commands and the reads in
//! flight summed over the samples, and the reads, writes and their bytes completed. At the end, per member, a line
//! for each read latency class follows: the time, the process, the member, 'latency', the class, then its buckets.
void Session::Sample(const std::string &path) {
	struct Sum {
		uint64_t samples = 0, busy = 0, read_busy = 0, depth = 0, read_depth = 0;
	};
	std::vector<Sum> sums(members.size());
	auto next = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	for (bool last = false; !last;) {
		last = stop_sampling;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
		for (size_t i = 0; i < members.size(); i++) {
			auto all = std::max<int64_t>(members[i]->stats.in_flight, 0);
			auto reads = std::max<int64_t>(members[i]->stats.reads_in_flight, 0);
			auto &sum = sums[i];
			sum.samples++;
			sum.busy += all > 0;
			sum.read_busy += reads > 0;
			sum.depth += uint64_t(all);
			sum.read_depth += uint64_t(reads);
		}
		if (!last && std::chrono::steady_clock::now() < next) {
			continue;
		}
		next += std::chrono::seconds(1);
		auto f = fopen(path.c_str(), "a");
		if (!f) {
			continue;
		}
		double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
		for (size_t i = 0; i < members.size(); i++) {
			auto &s = members[i]->stats;
			auto &sum = sums[i];
			fprintf(f, "%.3f %d %zu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n", now, int(getpid()), i,
			        (unsigned long long)sum.samples, (unsigned long long)sum.busy, (unsigned long long)sum.read_busy,
			        (unsigned long long)sum.depth, (unsigned long long)sum.read_depth, (unsigned long long)s.reads,
			        (unsigned long long)s.writes, (unsigned long long)s.read_bytes, (unsigned long long)s.write_bytes);
			for (int c = 0; last && c < Member::Stats::LATENCY_CLASSES; c++) {
				fprintf(f, "%.3f %d %zu latency %d", now, int(getpid()), i, c);
				for (auto &n : s.read_latency[c]) {
					fprintf(f, " %llu", (unsigned long long)n.load());
				}
				fprintf(f, "\n");
			}
		}
		fclose(f);
	}
}

std::shared_ptr<File> Session::Open(const std::string &name, const OpenOptions &opts) {
	XNVME_USFS_TRACE("open", name, Encode(opts));
	// Declared before the guard, as wherever a File is held here: the last one to go takes 'files_lock' in Closed
	std::shared_ptr<File> file;
	std::unique_lock<std::mutex> guard(files_lock);
	file = OpenUnder(name, guard);
	if (file) {
		if (opts.create && opts.exclusive) {
			Fail(EEXIST, "xnvme usfs: '%s' exists", name.c_str());
		}
		if (opts.truncate) {
			file->Truncate(0);
		}
		return file;
	}
	file = std::make_shared<File>(shared_from_this(), name, client.Open(name, opts));
	files[name] = {file, file.get()};
	return file;
}

std::shared_ptr<File> Session::OpenUnder(const std::string &name, std::unique_lock<std::mutex> &guard) {
	for (;;) {
		auto it = files.find(name);
		if (it == files.end()) {
			return nullptr;
		}
		auto file = it->second.file.lock();
		if (file) {
			return file;
		}
		// Its last handle is gone, and Closed has yet to tell the server the file's size
		closed.wait(guard);
	}
}

void Session::Closed(File &file) {
	std::lock_guard<std::mutex> guard(files_lock);
	try {
		client.Close(file.handle, file.size);
	} catch (...) { // NOLINT: a destructor cannot report; the server reclaims the handle when the connection ends
	}
	auto it = files.find(file.name);
	if (it != files.end() && it->second.is == &file) {
		files.erase(it);
	}
	closed.notify_all();
}

std::shared_ptr<File> Session::Find(const std::string &name) {
	std::unique_lock<std::mutex> guard(files_lock);
	return OpenUnder(name, guard);
}

Stat Session::StatName(const std::string &name) {
	std::shared_ptr<File> file;
	// Held over the request, so that no other thread opens the file and writes to it in between
	std::unique_lock<std::mutex> guard(files_lock);
	file = OpenUnder(name, guard);
	return file ? file->StatOpen() : client.StatName(name);
}

void Session::Remove(const std::string &name) {
	std::lock_guard<std::mutex> guard(files_lock);
	client.Remove(name);
	files.erase(name);
}

void Session::Rmdir(const std::string &directory) {
	auto prefix = directory + "/";
	std::lock_guard<std::mutex> guard(files_lock);
	client.Rmdir(directory);
	for (auto it = files.begin(); it != files.end();) {
		it = it->first.compare(0, prefix.size(), prefix) == 0 ? files.erase(it) : std::next(it);
	}
}

void Session::Rename(const std::string &from, const std::string &to) {
	std::shared_ptr<File> file;
	std::unique_lock<std::mutex> guard(files_lock);
	file = OpenUnder(from, guard);
	client.Rename(from, to);
	// A rename onto itself changes nothing, and erasing 'to' would erase the file renamed
	if (from == to) {
		return;
	}
	files.erase(to);
	if (file) {
		files.erase(from);
		files[to] = {file, file.get()};
		std::lock_guard<std::mutex> named(file->lock);
		file->name = to;
	}
}

void Session::SyncMembers() {
	std::vector<Member *> all;
	for (auto &m : members) {
		m->BeginFlush();
		all.push_back(m.get());
	}
	Member::FinishAll(all);
}

} // namespace xnvme_usfs
