// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: MIT
//
// ReadAsync with the request on a stack frame that is gone, and overwritten, before Poll calls back, as RocksDB's
// prefetch buffer starts its reads. The file system must call back with what it kept of the request. Takes the file
// system by TEST_FS_URI, as RocksDB's own tests do. Checks also that a directory that holds a file is not deleted, and
// that a file's modification time, which the pool does not keep, is reported as now; and that after the connection to
// the server closed, the file system fails while a LOCK file is held and works again once it is released. Checks also
// that RocksDB's preallocation of a file reaches the pool.

#include "rocksdb/convenience.h"
#include "rocksdb/env.h"
#include "rocksdb/file_system.h"

#include "xnvme_usfs.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <vector>

using namespace ROCKSDB_NAMESPACE;

static constexpr size_t SIZE = 64 << 10;
static constexpr uint64_t OFFSET = 8 << 10;
static constexpr size_t LEN = 4 << 10;

struct Seen {
	bool called = false;
	uint64_t offset = 0;
	size_t len = 0;
	std::string data;
	bool ok = false;
};

static uint8_t Pattern(uint64_t at) {
	return uint8_t(at * 7 + 3);
}

__attribute__((noinline)) static IOStatus Start(FSRandomAccessFile &file, char *scratch, Seen &seen, void **handle,
                                                IOHandleDeleter *del) {
	FSReadRequest req;
	req.offset = OFFSET;
	req.len = LEN;
	req.scratch = scratch;
	auto cb = [](FSReadRequest &r, void *arg) {
		auto s = static_cast<Seen *>(arg);
		s->called = true;
		s->offset = r.offset;
		s->len = r.len;
		s->data.assign(r.result.data(), r.result.size());
		s->ok = r.status.ok();
	};
	return file.ReadAsync(req, IOOptions(), cb, &seen, handle, del, nullptr);
}

__attribute__((noinline)) static void Clobber() {
	volatile char junk[16 << 10];
	memset(const_cast<char *>(junk), 0xA5, sizeof(junk));
}

//! Shuts down this process's connections to UNIX sockets, as the exit of the pool's server does.
static void Disconnect() {
	for (int fd = 0; fd < 1024; fd++) {
		sockaddr_un peer = {};
		socklen_t len = sizeof(peer);
		if (getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &len) == 0 && peer.sun_family == AF_UNIX &&
		    strstr(peer.sun_path, "/ci.sock")) {
			shutdown(fd, SHUT_RDWR);
		}
	}
}

static int Fail(const char *what) {
	fprintf(stderr, "async_read_test: %s\n", what);
	return 1;
}

static uint64_t FreeBytes(::xnvme::fs::Session &session) {
	auto info = session.Info();
	uint64_t n = 0;
	for (auto &m : info.members) {
		n += m.free_extents * info.pool.extent_size;
	}
	return n;
}

//! RocksDB's preallocation takes the space before the bytes are written, unless allow_fallocate is off, and the close
//! gives back what was not written.
static const char *Preallocate(FileSystem &fs, const std::string &name) {
	static constexpr uint64_t BLOCK = 256 << 20;
	auto dir = getenv("XNVME_USFS_SOCKET_DIR");
	auto homi = getenv("XNVME_USFS_HOMI_ID");
	::xnvme::fs::Session session("ci", dir && *dir ? dir : "/run/xnvme-usfs", "",
	                             homi && *homi ? uint32_t(strtoul(homi, nullptr, 10)) : 0);
	std::string bytes(SIZE, 'p');
	for (bool allow : {true, false}) {
		FileOptions options;
		options.allow_fallocate = allow;
		auto before = FreeBytes(session);
		std::unique_ptr<FSWritableFile> w;
		if (!fs.NewWritableFile(name, options, &w, nullptr).ok()) {
			return "could not open a file to preallocate";
		}
		w->SetPreallocationBlockSize(BLOCK);
		w->PrepareWrite(0, SIZE, IOOptions(), nullptr);
		auto taken = before - FreeBytes(session);
		if (allow ? taken != BLOCK : taken != 0) {
			return "a file has other space than RocksDB preallocated";
		}
		if (!w->Append(bytes, IOOptions(), nullptr).ok() || !w->Sync(IOOptions(), nullptr).ok() ||
		    !w->Close(IOOptions(), nullptr).ok() || !fs.DeleteFile(name, IOOptions(), nullptr).ok()) {
			return "could not write a preallocated file";
		}
		// The removal wrote the table, so no block waits for that
		if (FreeBytes(session) != before) {
			return "a removed file kept preallocated space";
		}
	}
	std::unique_ptr<FSWritableFile> w;
	auto before = FreeBytes(session);
	if (!fs.NewWritableFile(name, FileOptions(), &w, nullptr).ok()) {
		return "could not open a file to preallocate";
	}
	w->SetPreallocationBlockSize(BLOCK);
	w->PrepareWrite(0, SIZE, IOOptions(), nullptr);
	if (!w->Append(bytes, IOOptions(), nullptr).ok() || !w->Close(IOOptions(), nullptr).ok()) {
		return "could not write a preallocated file";
	}
	if (before - FreeBytes(session) > std::max<uint64_t>(SIZE, session.Info().pool.extent_size)) {
		return "a closed file kept preallocated space";
	}
	fs.DeleteFile(name, IOOptions(), nullptr);
	return nullptr;
}

int main() {
	const char *uri = getenv("TEST_FS_URI");
	if (!uri) {
		return Fail("TEST_FS_URI is not set");
	}
	Env *env = nullptr;
	std::shared_ptr<Env> guard;
	if (!Env::CreateFromUri(ConfigOptions(), "", uri, &env, &guard).ok()) {
		return Fail("no file system for TEST_FS_URI");
	}
	auto fs = env->GetFileSystem();
	std::string dir = "/async_read_test";
	fs->CreateDirIfMissing(dir, IOOptions(), nullptr);
	std::string name = dir + "/data";

	std::vector<char> bytes(SIZE);
	for (size_t i = 0; i < SIZE; i++) {
		bytes[i] = char(Pattern(i));
	}
	std::unique_ptr<FSWritableFile> w;
	if (!fs->NewWritableFile(name, FileOptions(), &w, nullptr).ok() ||
	    !w->Append(Slice(bytes.data(), SIZE), IOOptions(), nullptr).ok() || !w->Sync(IOOptions(), nullptr).ok() ||
	    !w->Close(IOOptions(), nullptr).ok()) {
		return Fail("could not write the file");
	}

	std::unique_ptr<FSRandomAccessFile> r;
	if (!fs->NewRandomAccessFile(name, FileOptions(), &r, nullptr).ok()) {
		return Fail("could not open the file");
	}
	std::vector<char> scratch(LEN);
	Seen seen;
	void *handle = nullptr;
	IOHandleDeleter del;
	if (!Start(*r, scratch.data(), seen, &handle, &del).ok()) {
		return Fail("ReadAsync failed");
	}
	Clobber();
	std::vector<void *> handles {handle};
	if (!fs->Poll(handles, 1).ok()) {
		return Fail("Poll failed");
	}
	if (del) {
		del(handle);
	}

	if (!seen.called || !seen.ok) {
		return Fail("the read was not called back as done");
	}
	if (seen.offset != OFFSET || seen.len != LEN || seen.data.size() != LEN) {
		return Fail("the callback's request is not the one started");
	}
	for (size_t i = 0; i < LEN; i++) {
		if (uint8_t(seen.data[i]) != Pattern(OFFSET + i)) {
			return Fail("the callback's result does not hold the file's bytes");
		}
	}
	uint64_t mtime = 0;
	auto before = uint64_t(time(nullptr));
	if (!fs->GetFileModificationTime(name, IOOptions(), &mtime, nullptr).ok() || mtime < before) {
		return Fail("a file's modification time is not now");
	}
	if (!fs->GetFileModificationTime(dir + "/none", IOOptions(), &mtime, nullptr).IsPathNotFound()) {
		return Fail("a file that does not exist has a modification time");
	}
	if (fs->DeleteDir(dir, IOOptions(), nullptr).ok() || !fs->FileExists(name, IOOptions(), nullptr).ok()) {
		return Fail("a directory that holds a file was deleted");
	}
	fs->DeleteFile(name, IOOptions(), nullptr);
	if (auto what = Preallocate(*fs, name)) {
		return Fail(what);
	}
	if (!fs->DeleteDir(dir, IOOptions(), nullptr).ok()) {
		return Fail("an empty directory was not deleted");
	}

	r.reset();
	std::string lock_name = dir + "/LOCK";
	FileLock *lock = nullptr;
	if (!fs->CreateDirIfMissing(dir, IOOptions(), nullptr).ok() ||
	    !fs->LockFile(lock_name, IOOptions(), &lock, nullptr).ok()) {
		return Fail("could not lock a file");
	}
	Disconnect();
	// The first call notes that the session failed, so the second would get a new one
	for (int i = 0; i < 2; i++) {
		if (fs->FileExists(lock_name, IOOptions(), nullptr).ok()) {
			return Fail("a call succeeded in a new session while a lock of the failed one is held");
		}
	}
	fs->UnlockFile(lock, IOOptions(), nullptr);
	if (!fs->LockFile(lock_name, IOOptions(), &lock, nullptr).ok()) {
		return Fail("could not lock the file in a new session");
	}
	fs->UnlockFile(lock, IOOptions(), nullptr);
	fs->DeleteFile(lock_name, IOOptions(), nullptr);
	fs->DeleteDir(dir, IOOptions(), nullptr);
	printf("async_read_test: ok\n");
	return 0;
}
