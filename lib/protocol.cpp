// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#include "protocol.hpp"
#include "trace.hpp"

#include "wire.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace xnvme_usfs {

static void WriteAll(int fd, const uint8_t *p, size_t n) {
	while (n > 0) {
		ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) {
			continue;
		}
		if (w <= 0) {
			Fail(w < 0 ? errno : EPIPE, "xnvme usfs: metadata socket write failed: %s", strerror(w < 0 ? errno : EPIPE));
		}
		p += w;
		n -= size_t(w);
	}
}

//! False on end of stream before the first byte; throws on one in the middle.
static bool ReadAll(int fd, uint8_t *p, size_t n) {
	size_t got = 0;
	while (got < n) {
		ssize_t r = recv(fd, p + got, n - got, 0);
		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r < 0) {
			Fail(errno, "xnvme usfs: metadata socket read failed: %s", strerror(errno));
		}
		if (r == 0) {
			if (got == 0) {
				return false;
			}
			Fail(EPROTO, "xnvme usfs: metadata socket closed inside a frame");
		}
		got += size_t(r);
	}
	return true;
}

void SendFrame(int fd, const std::vector<uint8_t> &body) {
	Writer w;
	w.U32(uint32_t(body.size()));
	w.buf.insert(w.buf.end(), body.begin(), body.end());
	WriteAll(fd, w.buf.data(), w.buf.size());
}

bool RecvFrame(int fd, std::vector<uint8_t> &body, uint32_t most) {
	uint8_t len[4];
	if (!ReadAll(fd, len, sizeof(len))) {
		return false;
	}
	uint32_t n = Reader(len, 4).U32();
	if (n > most) {
		Fail(EPROTO, "xnvme usfs: frame of %u bytes exceeds the limit", n);
	}
	body.resize(n);
	if (n > 0 && !ReadAll(fd, body.data(), n)) {
		Fail(EPROTO, "xnvme usfs: metadata socket closed inside a frame");
	}
	return true;
}

void SendFd(int fd, int pass) {
	char byte = 0;
	struct iovec iov = {&byte, 1};
	alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
	struct msghdr msg = {};
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);
	auto c = CMSG_FIRSTHDR(&msg);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &pass, sizeof(int));
	ssize_t w;
	do {
		w = sendmsg(fd, &msg, MSG_NOSIGNAL);
	} while (w < 0 && errno == EINTR);
	if (w != 1) {
		Fail(w < 0 ? errno : EPIPE, "xnvme usfs: cannot pass a descriptor on the metadata socket: %s",
		     strerror(w < 0 ? errno : EPIPE));
	}
}

int RecvFd(int fd) {
	char byte;
	struct iovec iov = {&byte, 1};
	alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
	struct msghdr msg = {};
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);
	ssize_t r;
	do {
		r = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
	} while (r < 0 && errno == EINTR);
	if (r < 0) {
		Fail(errno, "xnvme usfs: metadata socket read failed: %s", strerror(errno));
	}
	auto c = CMSG_FIRSTHDR(&msg);
	if (r != 1 || !c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
	    c->cmsg_len != CMSG_LEN(sizeof(int))) {
		Fail(EPROTO, "xnvme usfs: the server's cache came without its descriptor");
	}
	int got;
	memcpy(&got, CMSG_DATA(c), sizeof(int));
	return got;
}

static Writer Request(Op op) {
	Writer w;
	w.U8(uint8_t(op));
	return w;
}

Client::Client(const std::string &socket_path, const std::string &pool) {
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (socket_path.size() >= sizeof(addr.sun_path)) {
		Fail(ENAMETOOLONG, "xnvme usfs: socket path '%s' is too long", socket_path.c_str());
	}
	memcpy(addr.sun_path, socket_path.data(), socket_path.size());
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		Fail(errno, "xnvme usfs: cannot create a socket: %s", strerror(errno));
	}
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
		int saved = errno;
		close(fd);
		fd = -1;
		Fail(saved, "xnvme usfs: cannot reach the pool's server for pool '%s' at '%s': %s", pool.c_str(), socket_path.c_str(),
		     strerror(saved));
	}
	try {
		auto w = Request(Op::HELLO);
		w.U32(PROTOCOL_VERSION);
		w.Str(pool);
		auto body = Call(w.buf);
		Reader r(body.data(), body.size());
		hello.block_size = r.U64();
		hello.data_offset = r.U64();
		auto n = r.U32();
		for (uint32_t i = 0; i < n; i++) {
			hello.members.push_back(r.Str());
			hello.blocks.push_back(r.U64());
		}
		hello.cache_bytes = r.U64();
		if (hello.cache_bytes) {
			hello.cache_fd = RecvFd(fd);
		}
	} catch (...) {
		// The destructor does not run for a constructor that throws
		close(fd);
		throw;
	}
}

Client::~Client() {
	if (hello.cache_fd >= 0) {
		close(hello.cache_fd);
	}
	if (fd >= 0) {
		close(fd);
	}
}

void Client::RequireServer() {
	if (!failed) {
		int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
		                  std::chrono::steady_clock::now().time_since_epoch())
		                  .count();
		if (now - looked.load(std::memory_order_relaxed) < 1000000) {
			return;
		}
		looked.store(now, std::memory_order_relaxed);
		struct pollfd p = {fd, POLLRDHUP, 0};
		if (poll(&p, 1, 0) <= 0 || !(p.revents & (POLLRDHUP | POLLHUP | POLLERR))) {
			return;
		}
		failed = true;
	}
	Fail(ENOTCONN, "xnvme usfs: the connection to the pool's server has failed");
}

std::vector<uint8_t> Client::Call(const std::vector<uint8_t> &request) {
	std::lock_guard<std::mutex> guard(lock);
	if (failed) {
		Fail(ENOTCONN, "xnvme usfs: the connection to the pool's server has failed");
	}
	std::vector<uint8_t> body;
	try {
		SendFrame(fd, request);
		if (!RecvFrame(fd, body)) {
			Fail(ECONNRESET, "xnvme usfs: the server closed the connection");
		}
	} catch (Error &) {
		failed = true;
		// The server then closes the files of this client
		shutdown(fd, SHUT_RDWR);
		throw;
	}
	Reader r(body.data(), body.size());
	int32_t status = r.I32();
	if (status != 0) {
		throw Error(status, r.Str());
	}
	return std::vector<uint8_t>(body.begin() + 4, body.end());
}

namespace {
enum OpenBits : uint32_t {
	OPEN_CREATE = 1,
	OPEN_TRUNCATE = 2,
	OPEN_EXCLUSIVE = 4,
};
} // namespace

uint32_t Encode(const OpenOptions &opts) {
	return (opts.create ? uint32_t(OPEN_CREATE) : 0u) | (opts.truncate ? uint32_t(OPEN_TRUNCATE) : 0u) |
	       (opts.exclusive ? uint32_t(OPEN_EXCLUSIVE) : 0u);
}

OpenOptions DecodeOpen(uint32_t bits) {
	if (bits & ~uint32_t(OPEN_CREATE | OPEN_TRUNCATE | OPEN_EXCLUSIVE)) {
		Fail(EINVAL, "xnvme usfs: an open with the unknown option bits 0x%x", bits);
	}
	OpenOptions opts;
	opts.create = bits & OPEN_CREATE;
	opts.truncate = bits & OPEN_TRUNCATE;
	opts.exclusive = bits & OPEN_EXCLUSIVE;
	return opts;
}

Opened Client::Open(const std::string &name, const OpenOptions &opts) {
	auto w = Request(Op::OPEN);
	w.Str(name);
	w.U32(Encode(opts));
	auto body = Call(w.buf);
	Reader r(body.data(), body.size());
	Opened o;
	o.handle = r.U64();
	o.size = r.U64();
	o.extents = GetExtents(r);
	o.modified = r.U8() != 0;
	return o;
}

void Client::Close(uint64_t handle, uint64_t size) {
	auto w = Request(Op::CLOSE);
	w.U64(handle);
	w.U64(size);
	Call(w.buf);
}

static std::vector<Range> GetRanges(const std::vector<uint8_t> &body) {
	Reader r(body.data(), body.size());
	std::vector<Range> ranges(r.U32());
	for (auto &range : ranges) {
		range.first = r.U64();
		range.count = r.U64();
	}
	return ranges;
}

std::vector<Range> Client::Lease(uint64_t handle, uint64_t count) {
	XNVME_USFS_TRACE("lease", "", handle, count);
	auto w = Request(Op::LEASE);
	w.U64(handle);
	w.U64(count);
	return GetRanges(Call(w.buf));
}

std::vector<Range> Client::Allocate(uint64_t handle, uint64_t size) {
	XNVME_USFS_TRACE("allocate", "", handle, size);
	auto w = Request(Op::ALLOCATE);
	w.U64(handle);
	w.U64(size);
	return GetRanges(Call(w.buf));
}

void Client::Commit(uint64_t handle, uint64_t size) {
	XNVME_USFS_TRACE("commit", "", handle, size);
	auto w = Request(Op::COMMIT);
	w.U64(handle);
	w.U64(size);
	Call(w.buf);
}

void Client::Truncate(uint64_t handle, uint64_t size) {
	auto w = Request(Op::TRUNCATE);
	w.U64(handle);
	w.U64(size);
	Call(w.buf);
}

void Client::Modify(uint64_t handle) {
	XNVME_USFS_TRACE("modify", "", handle);
	auto w = Request(Op::MODIFY);
	w.U64(handle);
	Call(w.buf);
}

Stat Client::StatName(const std::string &name) {
	XNVME_USFS_TRACE("stat", name);
	auto w = Request(Op::STAT);
	w.Str(name);
	auto body = Call(w.buf);
	Reader r(body.data(), body.size());
	Stat s;
	s.kind = r.U8();
	s.size = r.U64();
	s.version = r.U64();
	return s;
}

Listing Client::List(const std::string &directory, uint64_t offset, uint32_t max) {
	XNVME_USFS_TRACE("list", directory, offset, max);
	auto w = Request(Op::LIST);
	w.Str(directory);
	w.U64(offset);
	w.U32(max);
	auto body = Call(w.buf);
	Reader r(body.data(), body.size());
	Listing l;
	l.version = r.U64();
	l.remaining = r.U64();
	l.entries.resize(r.U32());
	for (auto &e : l.entries) {
		e.name = r.Str();
		e.kind = EntryKind(r.U8());
		e.size = r.U64();
	}
	return l;
}

void Client::Mkdir(const std::string &name) {
	XNVME_USFS_TRACE("mkdir", name);
	auto w = Request(Op::MKDIR);
	w.Str(name);
	Call(w.buf);
}

void Client::Rmdir(const std::string &name) {
	XNVME_USFS_TRACE("rmdir", name);
	auto w = Request(Op::RMDIR);
	w.Str(name);
	Call(w.buf);
}

void Client::Remove(const std::string &name) {
	XNVME_USFS_TRACE("remove", name);
	auto w = Request(Op::REMOVE);
	w.Str(name);
	Call(w.buf);
}

void Client::Rename(const std::string &from, const std::string &to) {
	XNVME_USFS_TRACE("rename", from + ">" + to);
	auto w = Request(Op::RENAME);
	w.Str(from);
	w.Str(to);
	Call(w.buf);
}

PoolStats Client::Info() {
	auto body = Call(Request(Op::INFO).buf);
	Reader r(body.data(), body.size());
	PoolStats s;
	s.name = r.Str();
	s.layout_version = r.U32();
	s.block_size = r.U64();
	s.generation = r.U64();
	s.files = r.U64();
	auto n = r.U32();
	for (uint32_t i = 0; i < n; i++) {
		MemberInfo m;
		m.path = r.Str();
		m.size = r.U64();
		m.blocks = r.U64();
		s.members.push_back(m);
		s.free_blocks.push_back(r.U64());
	}
	return s;
}

Index Client::MakeIndex() {
	auto body = Call(Request(Op::INDEX).buf);
	Reader r(body.data(), body.size());
	Index ix;
	ix.lease = r.U64();
	ix.version = r.U64();
	ix.block_size = r.U64();
	ix.data_offset = r.U64();
	ix.members.resize(r.U32());
	for (auto &m : ix.members) {
		m.path = r.Str();
		m.stripe = r.U64();
		m.blocks = r.U64();
		m.places.resize(r.U32());
		for (auto &p : m.places) {
			p.drive = r.Str();
			p.base = r.U64();
		}
	}
	ix.directories.resize(r.U32());
	for (auto &d : ix.directories) {
		d = r.Str();
	}
	ix.files.resize(r.U32());
	for (auto &f : ix.files) {
		f.name = r.Str();
		f.size = r.U64();
		f.extents = GetExtents(r);
	}
	return ix;
}

uint64_t Client::Watch(uint64_t lease) {
	auto w = Request(Op::WATCH);
	w.U64(lease);
	auto body = Call(w.buf);
	Reader r(body.data(), body.size());
	return r.U64();
}

void Client::Release(uint64_t lease) {
	auto w = Request(Op::RELEASE);
	w.U64(lease);
	Call(w.buf);
}

} // namespace xnvme_usfs
