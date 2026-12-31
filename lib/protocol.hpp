// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "error.hpp"
#include "layout.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace xnvme_usfs {

constexpr uint32_t PROTOCOL_VERSION = 5;
//! A response can have the extents of all files, 24 bytes each and at most one a block.
constexpr uint32_t MAX_FRAME = 1U << 30;
constexpr uint32_t MAX_REQUEST = 1U << 16;

//! A frame on the metadata socket is a u32 length and a body. A request body is an Op and its arguments; a
//! response body is an errno value, zero on success, then the results or, on failure, a message.
enum class Op : uint8_t {
	HELLO = 1,
	OPEN,
	CLOSE,
	LEASE,
	COMMIT,
	TRUNCATE,
	STAT,
	LIST,
	MKDIR,
	RMDIR,
	REMOVE,
	RENAME,
	INFO,
	//! INDEX, WATCH and RELEASE serve a reader that is not an engine and reads the files the engines write: INDEX
	//! returns every file's extents under a read lease, WATCH is answered once the index is stale, RELEASE ends the
	//! lease.
	INDEX,
	WATCH,
	RELEASE,
	//! Sent before a write, which the server does not see otherwise: gives the file a new version.
	MODIFY,
	//! Gives the file the blocks that a size needs, to keep until a truncate, also when the file is closed.
	ALLOCATE,
};

//! How an OPEN request opens a file. The request carries the options as bits, from Encode().
struct OpenOptions {
	bool create = false;    //!< Create the file where there is none
	bool truncate = false;  //!< Truncate the file to size 0
	bool exclusive = false; //!< With 'create', fail where the file exists
};

uint32_t Encode(const OpenOptions &opts);
//! Fails with EINVAL where 'bits' has a bit that Encode() does not set.
OpenOptions DecodeOpen(uint32_t bits);

//! What a client needs to address the pool's data itself.
struct Hello {
	uint64_t block_size;
	uint64_t data_offset;
	std::vector<std::string> members;
	//! The number of blocks of each member's data area, which a Geometry takes.
	std::vector<uint64_t> blocks;
	//! The bytes of the pool's cache, 0 where the server has none. Where it has one, the server passes the cache's
	//! memfd with the response, and the Client holds it in 'cache_fd'; every client of the pool then uses the cache.
	uint64_t cache_bytes = 0;
	int cache_fd = -1;
};

struct Opened {
	uint64_t handle;
	uint64_t size;
	Extents extents;
	//! Whether the open created or truncated the file and so gave it a version already, as MODIFY does.
	bool modified;
};

struct Stat {
	//! Zero when the name does not exist.
	uint8_t kind;
	uint64_t size;
	//! As 'version' of struct xnvme_usfs_stat; 0 where the name is not a file.
	uint64_t version;
};

struct Listed {
	std::string name;
	EntryKind kind;
	//! The size the server holds for a file, which is the last size it received; 0 for a directory.
	uint64_t size;
};

//! One page of a directory's entries, in the order of their names.
struct Listing {
	//! Advances whenever a name in the pool is added, removed or renamed, so a page of another version
	//! may skip or repeat an entry.
	uint64_t version;
	//! The entries after this page.
	uint64_t remaining;
	std::vector<Listed> entries;
};

//! The most entries the server returns for one LIST, whatever the client asks for.
constexpr uint32_t MAX_LIST = 4096;

//! A member as a reader addresses its drives itself.
struct IndexedMember {
	std::string path;
	uint64_t stripe;
	//! The number of blocks of its data area, which a Geometry takes.
	uint64_t blocks;
	std::vector<Member::Place> places;
};

struct IndexedFile {
	std::string name;
	uint64_t size;
	//! The extents holding the file's bytes, cut to the blocks its size needs.
	Extents extents;
};

//! The pool's files as one version of it has them, held by a read lease: while the lease is held, the server
//! allocates no block the index names to another file.
struct Index {
	uint64_t lease;
	uint64_t version;
	uint64_t block_size;
	uint64_t data_offset;
	std::vector<IndexedMember> members;
	std::vector<std::string> directories;
	std::vector<IndexedFile> files;
};

struct PoolStats {
	std::string name;
	uint32_t layout_version;
	uint64_t block_size;
	uint64_t generation;
	uint64_t files;
	std::vector<MemberInfo> members;
	std::vector<uint64_t> free_blocks;
};

//! Sends one frame. Throws Error on a failed or short write.
void SendFrame(int fd, const std::vector<uint8_t> &body);
//! Receives one frame of at most 'most' bytes into `body`. False on a clean end of stream before a frame starts.
bool RecvFrame(int fd, std::vector<uint8_t> &body, uint32_t most = MAX_FRAME);
//! Passes the descriptor 'pass' over the socket 'fd', with one byte, as SCM_RIGHTS.
void SendFd(int fd, int pass);
//! Receives a descriptor that SendFd passed. Throws EPROTO where the byte comes without one.
int RecvFd(int fd);

//! A connection to the pool's server. Calls are serialised, so one client may be shared between threads.
class Client {
public:
	//! Connects to `socket_path` and says hello for `pool`.
	Client(const std::string &socket_path, const std::string &pool);
	~Client();
	Client(const Client &) = delete;
	Client &operator=(const Client &) = delete;

	const Hello &Pool() const {
		return hello;
	}

	Opened Open(const std::string &name, const OpenOptions &opts);
	void Close(uint64_t handle, uint64_t size);
	//! Leases 'count' blocks to the end of the file, or more where the server expects the file to grow, and returns where
	//! they are in the pool.
	std::vector<Range> Lease(uint64_t handle, uint64_t count);
	//! Has the file keep the blocks that 'size' bytes need, and returns the ranges it did not have yet.
	std::vector<Range> Allocate(uint64_t handle, uint64_t size);
	void Commit(uint64_t handle, uint64_t size);
	void Truncate(uint64_t handle, uint64_t size);
	void Modify(uint64_t handle);
	Stat StatName(const std::string &name);
	Listing List(const std::string &directory, uint64_t offset, uint32_t max);
	void Mkdir(const std::string &name);
	void Rmdir(const std::string &name);
	void Remove(const std::string &name);
	void Rename(const std::string &from, const std::string &to);
	PoolStats Info();
	Index MakeIndex();
	//! Returns once the index of the lease is stale, with the version that made it so. Watch holds the Client's lock
	//! until then, so a client calls it on a connection it uses for nothing else.
	uint64_t Watch(uint64_t lease);
	void Release(uint64_t lease);

	//! False once the connection has failed. A failed Client does not reconnect; its owner makes a new one.
	bool Alive() const {
		return !failed;
	}
	//! Throws ENOTCONN once the server is gone. A server started after it may lease the blocks of this client's files
	//! to others, so no I/O may start on them. Looks at the socket at most once per millisecond, which is less than a
	//! server takes to start.
	void RequireServer();

private:
	std::vector<uint8_t> Call(const std::vector<uint8_t> &request);

	std::mutex lock;
	//! Open until the Client is destroyed, also after a failure, since RequireServer uses it without 'lock'.
	int fd = -1;
	std::atomic<bool> failed {false};
	//! When RequireServer last looked at the socket, in nanoseconds of the steady clock.
	std::atomic<int64_t> looked {0};
	Hello hello;
};

} // namespace xnvme_usfs
