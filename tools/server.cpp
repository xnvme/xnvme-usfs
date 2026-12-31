// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#include "server.hpp"

#include "cache.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <random>

namespace xnvme_usfs {

static uint64_t RandomU64() {
	std::random_device device;
	return std::uniform_int_distribution<uint64_t>()(device);
}

Server::Server(std::unique_ptr<Pool> pool_p)
    : pool(std::move(pool_p)), sb(pool->Super()), last_version(RandomU64()), geometry(pool->Shape()) {
	space.Add({0, geometry.Blocks()});
	auto table = pool->ReadTable();
	generation = table.generation;
	for (auto &e : table.entries) {
		if (e.kind == EntryKind::DIRECTORY) {
			dirs.insert(e.name);
			continue;
		}
		for (auto &x : e.extents) {
			if (!space.TakeAll({x.physical, x.count})) {
				Fail(EINVAL, "xnvme usfs: '%s' has %llu blocks from %llu, which are out of range or taken", e.name.c_str(),
				     (unsigned long long)x.count, (unsigned long long)x.physical);
			}
		}
		auto f = std::make_shared<ServedFile>();
		f->name = e.name;
		f->size = f->durable = e.size;
		f->extents = e.extents;
		f->stored = Blocks(e.extents);
		// WriteTable writes blocks past the size only for a file that keeps them
		f->allocated = f->stored > BlocksFor(e.size) ? f->stored : 0;
		f->persistent = true;
		f->version = NextVersion();
		files[e.name] = f;
	}
}

uint64_t Server::BlocksFor(uint64_t size) const {
	return (size + sb.block_size - 1) / sb.block_size;
}

std::map<std::string, EntryKind> Server::Children(const std::string &dir) const {
	auto prefix = dir.empty() ? dir : dir + "/";
	std::map<std::string, EntryKind> children;
	auto add = [&](const std::string &name, EntryKind kind) {
		if (name.compare(0, prefix.size(), prefix) != 0 || name.size() == prefix.size()) {
			return;
		}
		auto rest = name.substr(prefix.size());
		auto slash = rest.find('/');
		if (slash == std::string::npos) {
			children[rest] = kind;
		} else {
			children[rest.substr(0, slash)] = EntryKind::DIRECTORY;
		}
	};
	for (auto it = files.lower_bound(prefix); it != files.end() && it->first.compare(0, prefix.size(), prefix) == 0;
	     ++it) {
		add(it->first, EntryKind::FILE);
	}
	for (auto it = dirs.lower_bound(prefix); it != dirs.end() && it->compare(0, prefix.size(), prefix) == 0; ++it) {
		add(*it, EntryKind::DIRECTORY);
	}
	return children;
}

bool Server::IsDirectory(const std::string &name) const {
	if (name.empty() || dirs.count(name)) {
		return true;
	}
	auto prefix = name + "/";
	auto f = files.lower_bound(prefix);
	if (f != files.end() && f->first.compare(0, prefix.size(), prefix) == 0) {
		return true;
	}
	auto d = dirs.lower_bound(prefix);
	return d != dirs.end() && d->compare(0, prefix.size(), prefix) == 0;
}

static constexpr uint64_t RESERVATION = uint64_t(1) << 30;
//! At 10 GB/s, a growing file then asks for blocks about 150 times a second.
static constexpr uint64_t GRANT = uint64_t(64) << 20;

uint64_t Server::FreeBlocks() const {
	uint64_t n = space.Total();
	for (auto &kv : reservations) {
		n += kv.second.count;
	}
	return n;
}

void Server::Unreserve(const ServedFile &file) {
	auto it = reservations.find(&file);
	if (it != reservations.end()) {
		space.Add(it->second);
		reservations.erase(it);
	}
}

std::vector<Range> Server::Allocate(const ServedFile &file, uint64_t count, bool exact) {
	if (count > FreeBlocks() && !pending_free.empty()) {
		// The table on the drive still names these blocks, of files truncated since
		WriteTable();
	}
	uint64_t free = FreeBlocks();
	if (count > free) {
		Fail(ENOSPC, "xnvme usfs: pool '%s' has %llu free blocks, %llu asked for", sb.pool_name.c_str(),
		     (unsigned long long)free, (unsigned long long)count);
	}
	uint64_t share = exact ? 0 : (free - count) / 16;
	uint64_t grant = std::min(GRANT / sb.block_size, share);
	if (Blocks(file.extents) < BlocksFor(file.size)) {
		grant = 0;
	}
	std::vector<Range> got;
	auto it = reservations.find(&file);
	if (it != reservations.end()) {
		auto &left = it->second;
		uint64_t n = std::min(left.count, count + grant);
		got.push_back({left.first, n});
		count -= std::min(count, n);
		left = {left.first + n, left.count - n};
		if (!left.count) {
			reservations.erase(it);
		}
	}
	if (count > space.Total()) {
		for (auto &kv : reservations) {
			space.Add(kv.second);
		}
		reservations.clear();
	}
	while (count) {
		uint64_t most = count + grant;
		uint64_t want = most + std::min(RESERVATION / sb.block_size, share);
		Range range {0, 0};
		if (!got.empty() || !file.extents.empty()) {
			range.first = got.empty() ? file.extents.back().physical + file.extents.back().count
			                          : got.back().first + got.back().count;
			range.count = space.TakeAt(range.first, want);
		}
		if (!range.count) {
			range = space.Take(want);
		}
		uint64_t n = std::min(range.count, most);
		if (range.count > n) {
			reservations[&file] = {range.first + n, range.count - n};
		}
		got.push_back({range.first, n});
		count -= std::min(count, n);
	}
	return got;
}

void Server::Give(ServedFile &file, const std::vector<Range> &got, Writer &w) {
	if (!got.empty() && Blocks(file.extents) < BlocksFor(file.size)) {
		file.unsettled = std::min(file.unsettled, Blocks(file.extents));
	}
	w.U32(uint32_t(got.size()));
	for (auto &range : got) {
		Append(file.extents, range);
		w.U64(range.first);
		w.U64(range.count);
	}
}

void Server::Release(Range range) {
	if (!read_leases.empty()) {
		held.emplace_back(index_version, range);
		return;
	}
	space.Add(range);
}

void Server::FreeHeld() {
	uint64_t oldest = UINT64_MAX;
	for (auto &kv : read_leases) {
		oldest = std::min(oldest, kv.second.version);
	}
	// A lease taken at version v may name blocks released at version v or later
	auto keep = std::remove_if(held.begin(), held.end(), [&](const std::pair<uint64_t, Range> &h) {
		if (h.first < oldest) {
			space.Add(h.second);
			return true;
		}
		return false;
	});
	held.erase(keep, held.end());
}

void Server::Changed() {
	index_version++;
	for (auto &kv : read_leases) {
		auto &lease = kv.second;
		if (lease.watching) {
			Writer w;
			w.I32(0);
			w.U64(index_version);
			replies.emplace_back(lease.fd, std::move(w.buf));
			lease.watching = false;
		}
	}
}

std::vector<std::pair<int, std::vector<uint8_t>>> Server::TakeReplies() {
	std::vector<std::pair<int, std::vector<uint8_t>>> out;
	out.swap(replies);
	return out;
}

void Server::Drop(ServedFile &file, uint64_t keep) {
	if (keep < Blocks(file.extents)) {
		Unreserve(file);
	}
	for (auto &range : Cut(file.extents, std::max({keep, file.stored, file.indexed}))) {
		space.Add(range);
	}
	for (auto &range : Cut(file.extents, std::max(keep, file.stored))) {
		Release(range);
	}
	auto named = Cut(file.extents, keep);
	pending_free.insert(pending_free.end(), named.begin(), named.end());
	file.stored = std::min(file.stored, keep);
	file.allocated = std::min(file.allocated, keep);
	file.indexed = std::min(file.indexed, keep);
}

uint64_t Server::NextVersion() {
	// 0 is the version of a name that is not a file
	if (++last_version == 0) {
		last_version = 1;
	}
	return last_version;
}

void Server::TruncateFile(ServedFile &file, uint64_t size) {
	Drop(file, BlocksFor(size));
	if (Blocks(file.extents) <= file.unsettled) {
		file.unsettled = UINT64_MAX;
	}
	file.allocated = 0;
	file.size = size;
	file.durable = std::min(file.durable, size);
	file.version = NextVersion();
	file.modified = true;
}

void Server::Unlink(const std::shared_ptr<ServedFile> &file) {
	files.erase(file->name);
	names_version++;
	file->linked = false;
}

void Server::FinishUnlink(const std::shared_ptr<ServedFile> &file) {
	// The table on the drive no longer names the file, so its blocks need not wait for another write.
	file->persistent = false;
	file->stored = 0;
	if (file->opens == 0) {
		Drop(*file, 0);
	}
}

void Server::CheckParents(const std::string &name) const {
	for (auto slash = name.find('/'); slash != std::string::npos; slash = name.find('/', slash + 1)) {
		auto parent = name.substr(0, slash);
		if (files.count(parent)) {
			Fail(ENOTDIR, "xnvme usfs: '%s' is a file", parent.c_str());
		}
	}
}

void Server::CheckSize(uint64_t size) {
	if (size > uint64_t(INT64_MAX)) {
		Fail(EFBIG, "xnvme usfs: a file has at most %lld bytes, not %llu", (long long)INT64_MAX,
		     (unsigned long long)size);
	}
}

void Server::CheckRoom(uint64_t added, uint64_t removed) const {
	if (added <= removed) {
		return;
	}
	uint64_t nbytes = added - removed;
	for (auto &d : dirs) {
		nbytes += Pool::EntryBytes(d);
	}
	for (auto &kv : files) {
		nbytes += kv.second->persistent ? Pool::EntryBytes(kv.first) : 0;
	}
	if (nbytes > pool->EntriesRoom()) {
		Fail(ENOSPC, "xnvme usfs: the extent map table needs %llu bytes for names, a slot has room for %llu",
		     (unsigned long long)nbytes, (unsigned long long)pool->EntriesRoom());
	}
}

void Server::CheckOwner(const ServedFile &file, int fd) {
	if (file.owner != -1 && file.owner != fd) {
		Fail(EBUSY, "xnvme usfs: '%s' is open in another client", file.name.c_str());
	}
}

void Server::WriteTable() {
	Table t;
	t.generation = generation + 1;
	std::vector<std::pair<std::shared_ptr<ServedFile>, uint64_t>> stored;
	for (auto &d : dirs) {
		Entry e;
		e.name = d;
		e.kind = EntryKind::DIRECTORY;
		t.entries.push_back(std::move(e));
	}
	for (auto &kv : files) {
		auto &f = *kv.second;
		if (!f.persistent) {
			continue;
		}
		Entry e;
		e.name = f.name;
		e.size = f.durable;
		e.extents = f.Settled(std::max(BlocksFor(f.durable), f.allocated));
		stored.emplace_back(kv.second, Blocks(e.extents));
		t.entries.push_back(std::move(e));
	}
	try {
		pool->WriteTable(t);
	} catch (Error &err) {
		if (err.Code() == ENOSPC) {
			throw;
		}
		// Memory and drive now disagree on what is committed; restarting from the drive is the only safe course.
		fprintf(stderr, "xnvme-usfs: committing the extent map table failed, exiting: %s\n", err.what());
		exit(2);
	}
	generation = t.generation;
	for (auto &s : stored) {
		s.first->stored = s.second;
	}
	for (auto &range : pending_free) {
		Release(range);
	}
	pending_free.clear();
}

void Server::Connect(int fd) {
	conns[fd] = Conn();
}

std::shared_ptr<ServedFile> Server::HandleOf(Conn &conn, uint64_t handle) {
	auto it = conn.handles.find(handle);
	if (it == conn.handles.end()) {
		Fail(EBADF, "xnvme usfs: no open handle %llu", (unsigned long long)handle);
	}
	return it->second;
}

void Server::CloseHandle(Conn &conn, uint64_t handle) {
	auto file = HandleOf(conn, handle);
	conn.handles.erase(handle);
	if (--file->opens > 0) {
		return;
	}
	file->owner = -1;
	// A version read by name while the owner was still writing does not name what the owner left
	if (file->modified) {
		file->version = NextVersion();
		file->modified = false;
	}
	// The close of the last handle releases the blocks leased past the file's size, but for those an ALLOCATE gave it,
	// and all blocks of a removed file. An owner that exited without a commit or a close may not have zeroed all it
	// leased.
	Drop(*file, file->linked ? std::min(std::max(BlocksFor(file->size), file->allocated), file->unsettled) : 0);
	file->unsettled = UINT64_MAX;
	Unreserve(*file);
}

void Server::EnableCache(uint64_t nbytes, uint64_t fill_max) {
	uint32_t page = 4096;
	for (size_t m = 0; m < pool->MemberCount(); m++) {
		page = std::max(page, pool->GetMember(m).BlockSize());
	}
	if (sb.data_offset % page || sb.block_size % page) {
		Fail(EINVAL, "xnvme usfs: the pool's blocks of %llu bytes from %llu are not in pages of %u bytes for a cache",
		     (unsigned long long)sb.block_size, (unsigned long long)sb.data_offset, page);
	}
	cache_fd = Cache::Create(nbytes, page, fill_max);
	Cache mapped(cache_fd);
	cache_bytes = mapped.Bytes();
}

int Server::TakeCacheFor(int fd) {
	auto it = std::find(greeted.begin(), greeted.end(), fd);
	if (it == greeted.end()) {
		return -1;
	}
	greeted.erase(it);
	return cache_fd;
}

void Server::Disconnect(int fd) {
	greeted.erase(std::remove(greeted.begin(), greeted.end(), fd), greeted.end());
	auto it = conns.find(fd);
	if (it == conns.end()) {
		return;
	}
	auto &conn = it->second;
	if (trace) {
		fprintf(stderr, "xnvme-usfs: [%d] disconnect with %zu handles\n", fd, conn.handles.size());
	}
	while (!conn.handles.empty()) {
		CloseHandle(conn, conn.handles.begin()->first);
	}
	for (auto l = read_leases.begin(); l != read_leases.end();) {
		l = l->second.fd == fd ? read_leases.erase(l) : std::next(l);
	}
	FreeHeld();
	// A file that its client never committed stays in 'files' with the size the server last received, and another
	// client can open and read it. The file's extent map is then in the server's memory only, and is lost when the
	// server stops
	conns.erase(it);
}

std::vector<uint8_t> Server::Handle(int fd, const std::vector<uint8_t> &request) {
	Writer w;
	w.I32(0);
	note.clear();
	deferred = false;
	try {
		Reader r(request.data(), request.size());
		Dispatch(fd, conns.at(fd), r, w);
		if (trace && !note.empty()) {
			fprintf(stderr, "xnvme-usfs: [%d] %s\n", fd, note.c_str());
		}
	} catch (Error &err) {
		if (trace) {
			fprintf(stderr, "xnvme-usfs: [%d] failed: %s\n", fd, err.what());
		}
		Writer e;
		e.I32(err.Code() ? err.Code() : EIO);
		e.Str(err.what());
		return e.buf;
	} catch (std::exception &err) {
		Writer e;
		e.I32(EIO);
		e.Str(std::string("xnvme-usfs: ") + err.what());
		return e.buf;
	}
	if (deferred) {
		return {};
	}
	return w.buf;
}

void Server::Dispatch(int fd, Conn &conn, Reader &r, Writer &w) {
	auto op = Op(r.U8());
	if (op != Op::HELLO && !conn.hello) {
		Fail(EPROTO, "xnvme usfs: a client says hello first");
	}
	switch (op) {
	case Op::HELLO: {
		auto version = r.U32();
		auto name = r.Str();
		if (version != PROTOCOL_VERSION) {
			Fail(EPROTO, "xnvme usfs: client speaks protocol %u, the server speaks %u", version, PROTOCOL_VERSION);
		}
		if (name != sb.pool_name) {
			Fail(ENOENT, "xnvme usfs: this server serves pool '%s', not '%s'", sb.pool_name.c_str(), name.c_str());
		}
		conn.hello = true;
		w.U64(sb.block_size);
		w.U64(sb.data_offset);
		w.U32(uint32_t(sb.members.size()));
		for (size_t m = 0; m < sb.members.size(); m++) {
			w.Str(sb.members[m]);
			w.U64(pool->BlocksOn(m));
		}
		w.U64(cache_bytes);
		if (cache_fd >= 0) {
			greeted.push_back(fd);
		}
		return;
	}
	case Op::OPEN: {
		auto name = r.Str();
		auto opts = DecodeOpen(r.U32());
		ValidateName(name);
		if (IsDirectory(name)) {
			Fail(EISDIR, "xnvme usfs: '%s' is a directory", name.c_str());
		}
		auto it = files.find(name);
		std::shared_ptr<ServedFile> file;
		if (it == files.end()) {
			if (!opts.create) {
				Fail(ENOENT, "xnvme usfs: no file '%s'", name.c_str());
			}
			CheckParents(name);
			file = std::make_shared<ServedFile>();
			file->name = name;
			file->version = NextVersion();
			file->modified = true;
			files[name] = file;
			names_version++;
		} else {
			file = it->second;
			if (opts.create && opts.exclusive) {
				Fail(EEXIST, "xnvme usfs: '%s' exists", name.c_str());
			}
			CheckOwner(*file, fd);
		}
		if (opts.truncate) {
			TruncateFile(*file, 0);
		}
		bool modified = it == files.end() || opts.truncate;
		if (modified) {
			ViewChanged(name);
			Changed();
		}
		file->owner = fd;
		file->opens++;
		auto handle = next_handle++;
		conn.handles[handle] = file;
		w.U64(handle);
		w.U64(file->size);
		Put(w, file->extents);
		w.U8(modified);
		note = Format("open '%s' flags %u -> handle %llu size %llu extents %zu", name.c_str(), Encode(opts),
		              (unsigned long long)handle, (unsigned long long)file->size, file->extents.size());
		return;
	}
	case Op::CLOSE: {
		auto handle = r.U64();
		auto size = r.U64();
		auto file = HandleOf(conn, handle);
		CheckSize(size);
		note = Format("close '%s' handle %llu size %llu (was %llu, durable %llu)", file->name.c_str(),
		              (unsigned long long)handle, (unsigned long long)size, (unsigned long long)file->size,
		              (unsigned long long)file->durable);
		file->size = size;
		if (file->opens == 1) {
			file->unsettled = UINT64_MAX;
		}
		ViewChanged(file->name);
		CloseHandle(conn, handle);
		Changed();
		return;
	}
	case Op::LEASE: {
		auto file = HandleOf(conn, r.U64());
		auto count = r.U64();
		if (!count) {
			Fail(EINVAL, "xnvme usfs: a lease of no blocks");
		}
		// A leased block still holds the data of the file that had it before. The client zeroes the parts of it that
		// become part of the file without being written, see File::LeaseTo and File::ZeroRange.
		Give(*file, Allocate(*file, count, false), w);
		note = Format("lease '%s' %llu -> blocks %llu extents %zu", file->name.c_str(), (unsigned long long)count,
		              (unsigned long long)Blocks(file->extents), file->extents.size());
		return;
	}
	case Op::ALLOCATE: {
		auto file = HandleOf(conn, r.U64());
		auto size = r.U64();
		CheckSize(size);
		auto want = BlocksFor(size);
		auto have = Blocks(file->extents);
		Give(*file, want > have ? Allocate(*file, want - have, true) : std::vector<Range>(), w);
		file->allocated = std::max(file->allocated, want);
		note = Format("allocate '%s' %llu -> blocks %llu extents %zu", file->name.c_str(), (unsigned long long)size,
		              (unsigned long long)Blocks(file->extents), file->extents.size());
		return;
	}
	case Op::COMMIT: {
		auto file = HandleOf(conn, r.U64());
		// A size past the last extent is a hole at the tail, which reads as zeros.
		auto size = r.U64();
		CheckSize(size);
		if (file->linked && !file->persistent) {
			CheckRoom(Pool::EntryBytes(file->name), 0);
		}
		file->size = file->durable = size;
		file->unsettled = UINT64_MAX;
		ViewChanged(file->name);
		if (file->linked) {
			file->persistent = true;
			WriteTable();
		}
		Changed();
		note =
		    Format("commit '%s' size %llu extents %zu%s generation %llu", file->name.c_str(), (unsigned long long)size,
		           file->extents.size(), file->linked ? "" : " (unlinked)", (unsigned long long)generation);
		return;
	}
	case Op::TRUNCATE: {
		auto file = HandleOf(conn, r.U64());
		auto size = r.U64();
		CheckSize(size);
		TruncateFile(*file, size);
		ViewChanged(file->name);
		Changed();
		note = Format("truncate '%s' size %llu durable %llu extents %zu", file->name.c_str(), (unsigned long long)size,
		              (unsigned long long)file->durable, file->extents.size());
		return;
	}
	case Op::STAT: {
		auto name = r.Str();
		auto it = files.find(name);
		if (it != files.end()) {
			w.U8(uint8_t(EntryKind::FILE));
			w.U64(it->second->size);
			w.U64(it->second->version);
		} else if (IsDirectory(name)) {
			w.U8(uint8_t(EntryKind::DIRECTORY));
			w.U64(0);
			w.U64(0);
		} else {
			w.U8(0);
			w.U64(0);
			w.U64(0);
		}
		return;
	}
	case Op::LIST: {
		auto dir = r.Str();
		if (!IsDirectory(dir)) {
			Fail(ENOENT, "xnvme usfs: no directory '%s'", dir.c_str());
		}
		auto offset = r.U64();
		auto max = std::min(r.U32(), MAX_LIST);
		auto children = Children(dir);
		auto prefix = dir.empty() ? dir : dir + "/";
		uint64_t first = std::min<uint64_t>(offset, children.size());
		uint64_t n = std::min<uint64_t>(max, children.size() - first);
		w.U64(names_version);
		w.U64(children.size() - first - n);
		w.U32(uint32_t(n));
		auto it = std::next(children.begin(), ptrdiff_t(first));
		for (uint64_t i = 0; i < n; i++, ++it) {
			auto f = it->second == EntryKind::FILE ? files.find(prefix + it->first) : files.end();
			w.Str(it->first);
			w.U8(uint8_t(it->second));
			w.U64(f != files.end() ? f->second->size : 0);
		}
		return;
	}
	case Op::MKDIR: {
		auto name = r.Str();
		ValidateName(name);
		if (files.count(name)) {
			Fail(EEXIST, "xnvme usfs: '%s' is a file", name.c_str());
		}
		CheckParents(name);
		if (!dirs.count(name)) {
			CheckRoom(Pool::EntryBytes(name), 0);
			dirs.insert(name);
			names_version++;
			WriteTable();
			Changed();
		}
		return;
	}
	case Op::RMDIR: {
		auto name = r.Str();
		ValidateName(name);
		if (files.count(name)) {
			Fail(ENOTDIR, "xnvme usfs: '%s' is a file", name.c_str());
		}
		if (!IsDirectory(name)) {
			Fail(ENOENT, "xnvme usfs: no directory '%s'", name.c_str());
		}
		auto prefix = name + "/";
		std::vector<std::shared_ptr<ServedFile>> doomed;
		for (auto it = files.lower_bound(prefix); it != files.end() && it->first.compare(0, prefix.size(), prefix) == 0;
		     ++it) {
			CheckOwner(*it->second, fd);
			doomed.push_back(it->second);
		}
		for (auto &f : doomed) {
			Unlink(f);
		}
		dirs.erase(name);
		for (auto it = dirs.lower_bound(prefix); it != dirs.end() && it->compare(0, prefix.size(), prefix) == 0;) {
			it = dirs.erase(it);
		}
		names_version++;
		WriteTable();
		for (auto &f : doomed) {
			FinishUnlink(f);
		}
		Changed();
		return;
	}
	case Op::REMOVE: {
		auto name = r.Str();
		auto it = files.find(name);
		if (it == files.end()) {
			Fail(IsDirectory(name) ? EISDIR : ENOENT, "xnvme usfs: no file '%s'", name.c_str());
		}
		auto file = it->second;
		CheckOwner(*file, fd);
		Unlink(file);
		if (file->persistent) {
			WriteTable();
		}
		FinishUnlink(file);
		Changed();
		note =
		    Format("remove '%s' (open %d) generation %llu", name.c_str(), file->opens, (unsigned long long)generation);
		return;
	}
	case Op::RENAME: {
		auto from = r.Str();
		auto to = r.Str();
		ValidateName(to);
		auto it = files.find(from);
		if (it == files.end()) {
			Fail(IsDirectory(from) ? ENOTSUP : ENOENT, "xnvme usfs: no file '%s' to rename", from.c_str());
		}
		auto file = it->second;
		CheckOwner(*file, fd);
		if (from == to) {
			return;
		}
		if (IsDirectory(to)) {
			Fail(EISDIR, "xnvme usfs: '%s' is a directory", to.c_str());
		}
		CheckParents(to);
		std::shared_ptr<ServedFile> target;
		auto t = files.find(to);
		if (t != files.end()) {
			target = t->second;
			CheckOwner(*target, fd);
		}
		CheckRoom(Pool::EntryBytes(to), (file->persistent ? Pool::EntryBytes(from) : 0) +
		                                    (target && target->persistent ? Pool::EntryBytes(to) : 0));
		if (target) {
			Unlink(target);
		}
		files.erase(from);
		file->name = to;
		files[to] = file;
		names_version++;
		file->persistent = true;
		WriteTable();
		if (target) {
			FinishUnlink(target);
		}
		ViewChanged(to);
		Changed();
		note = Format("rename '%s' -> '%s' durable %llu size %llu extents %zu generation %llu", from.c_str(),
		              to.c_str(), (unsigned long long)file->durable, (unsigned long long)file->size,
		              file->extents.size(), (unsigned long long)generation);
		return;
	}
	case Op::INFO: {
		w.Str(sb.pool_name);
		w.U32(sb.layout_version);
		w.U64(sb.block_size);
		w.U64(generation);
		w.U64(files.size());
		auto members = pool->Members();
		std::vector<uint64_t> free_blocks(members.size(), 0);
		for (auto &area : space.Areas()) {
			geometry.Count({area.first, area.second}, free_blocks);
		}
		for (auto &kv : reservations) {
			geometry.Count(kv.second, free_blocks);
		}
		w.U32(uint32_t(members.size()));
		for (size_t m = 0; m < members.size(); m++) {
			w.Str(members[m].path);
			w.U64(members[m].size);
			w.U64(members[m].blocks);
			w.U64(free_blocks[m]);
		}
		return;
	}
	case Op::INDEX: {
		auto lease = next_lease++;
		read_leases[lease] = {fd, index_version, false};
		w.U64(lease);
		w.U64(index_version);
		w.U64(sb.block_size);
		w.U64(sb.data_offset);
		w.U32(uint32_t(pool->MemberCount()));
		for (size_t m = 0; m < pool->MemberCount(); m++) {
			auto &member = pool->GetMember(m);
			w.Str(member.Path());
			w.U64(member.Stripe());
			w.U64(pool->BlocksOn(m));
			auto places = member.Places();
			w.U32(uint32_t(places.size()));
			for (auto &p : places) {
				w.Str(p.drive);
				w.U64(p.base);
			}
		}
		w.U32(uint32_t(dirs.size()));
		for (auto &d : dirs) {
			w.Str(d);
		}
		w.U32(uint32_t(files.size()));
		for (auto &kv : files) {
			auto &f = *kv.second;
			w.Str(f.name);
			w.U64(f.size);
			auto named = f.Settled(BlocksFor(f.size));
			f.indexed = std::max(f.indexed, Blocks(named));
			Put(w, named);
		}
		note = Format("index -> lease %llu version %llu files %zu", (unsigned long long)lease,
		              (unsigned long long)index_version, files.size());
		return;
	}
	case Op::WATCH: {
		auto id = r.U64();
		auto it = read_leases.find(id);
		if (it == read_leases.end() || it->second.fd != fd) {
			Fail(EINVAL, "xnvme usfs: no read lease %llu on this connection", (unsigned long long)id);
		}
		if (it->second.version < index_version) {
			w.U64(index_version);
			return;
		}
		it->second.watching = true;
		deferred = true;
		return;
	}
	case Op::RELEASE: {
		auto id = r.U64();
		auto it = read_leases.find(id);
		if (it == read_leases.end() || it->second.fd != fd) {
			Fail(EINVAL, "xnvme usfs: no read lease %llu on this connection", (unsigned long long)id);
		}
		read_leases.erase(it);
		FreeHeld();
		return;
	}
	case Op::MODIFY: {
		auto file = HandleOf(conn, r.U64());
		file->version = NextVersion();
		file->modified = true;
		return;
	}
	}
	Fail(EPROTO, "xnvme usfs: unknown request %u", unsigned(op));
}

} // namespace xnvme_usfs
