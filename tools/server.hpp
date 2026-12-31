// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "layout.hpp"
#include "wire.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace xnvme_usfs {

//! The server's record of a file. Not named File: the library's client class is xnvme_usfs::File, and xnvme-usfs links
//! both, through 'xnvme usfs cp'.
struct ServedFile {
	std::string name;
	//! 'size' is the size the owner last reported. 'durable' is the size of the last commit, which WriteTable writes.
	uint64_t size = 0;
	uint64_t durable = 0;
	//! From NextVersion, whenever the contents changed or may have.
	uint64_t version = 0;
	//! Whether the owner may have written since it opened the file, so that the last close gives a new version.
	bool modified = false;
	Extents extents;
	//! How many of its blocks the table on the drive names
	uint64_t stored = 0;
	//! How many of its blocks an index named, which a read lease may still refer to
	uint64_t indexed = 0;
	//! The first block leased below the file's size since the owner's last commit. Until the next, it and those after it
	//! may hold an earlier file's bytes, which the owner has yet to zero.
	uint64_t unsettled = UINT64_MAX;
	//! The extents of the file's first 'blocks' blocks, without those that may not hold the file's bytes, for those who
	//! read it without being its owner.
	Extents Settled(uint64_t blocks) const {
		return Clip(extents, std::min(unsettled, blocks));
	}
	//! How many blocks the file keeps whatever its size, from an ALLOCATE; 0 without one, and after a truncate.
	uint64_t allocated = 0;
	//! WriteTable writes the file's entry only when set. A commit or a rename sets it; FinishUnlink clears it.
	bool persistent = false;
	//! False once the file is removed from 'files'. The ServedFile exists until the last handle on it is closed.
	bool linked = true;
	int owner = -1;
	int opens = 0;
};

struct Conn {
	bool hello = false;
	std::map<uint64_t, std::shared_ptr<ServedFile>> handles;
};

//! The pool's metadata authority. Single-threaded: requests are handled one at a time, table writes included.
//! Whether a pool's view is mounted at 'dir'.
bool ViewMounted(const std::string &dir);

class Server {
public:
	explicit Server(std::unique_ptr<Pool> pool);
	~Server();

	//! When set, Handle prints a line to stderr for each OPEN, CLOSE, LEASE, ALLOCATE, COMMIT, TRUNCATE, REMOVE,
	//! RENAME and INDEX request and for each request that fails with an Error, and Disconnect prints one for each
	//! connection.
	bool trace = false;

	//! Handles one request from connection `fd` and returns the response body, or an empty body for a WATCH that is
	//! answered later, whose response TakeReplies returns.
	std::vector<uint8_t> Handle(int fd, const std::vector<uint8_t> &request);
	//! Returns the responses that Changed queued for watches, each with its connection, for the caller to send.
	std::vector<std::pair<int, std::vector<uint8_t>>> TakeReplies();
	void Connect(int fd);
	//! Closes the connection's handles and ends its read leases. A file that the connection created and never
	//! committed stays in 'files'.
	void Disconnect(int fd);

	//! Creates the pool's cache, with as many pages as fit in 'nbytes', for every client, which reads of more than
	//! 'fill_max' bytes do not fill. A page is the members' largest block, at least 4 KiB. Throws EINVAL where the
	//! pool's blocks do not start at multiples of a page.
	void EnableCache(uint64_t nbytes, uint64_t fill_max);
	//! The cache's memfd, to pass to connection 'fd' after the response to its hello; -1 where the response was not
	//! one, or the server has no cache.
	int TakeCacheFor(int fd);

	//! Mounts a read-only view of the pool at 'mountpoint', after unmounting what a server that was killed left there.
	void OpenView(const std::string &mountpoint);
	void CloseView();
	//! The view's descriptor to poll, or -1 without one.
	int ViewFd() const;
	//! Answers one request from the kernel for the view. Closes the view when reading a request fails, as it does
	//! after an unmount, and when the kernel's FUSE protocol is older than ufuse accepts.
	void ServeView();
	//! Tells the kernel to drop its cached attributes of 'name', whose size changed. Does nothing without a view.
	void ViewChanged(const std::string &name);

private:
	void Dispatch(int fd, Conn &conn, Reader &r, Writer &w);
	std::shared_ptr<ServedFile> HandleOf(Conn &conn, uint64_t handle);
	void CloseHandle(Conn &conn, uint64_t handle);

	//! The blocks that a lease can get, reserved ones included.
	uint64_t FreeBlocks() const;
	//! Takes free blocks for the end of a file: its reserved ones, then those after its last block, then the smallest
	//! free area that has the rest, or the largest areas where none has. Throws ENOSPC, and takes none, where the pool
	//! has fewer than 'count' free. Unless the file has a hole, which the client would have to zero, it gets up to
	//! GRANT bytes more. Up to RESERVATION bytes after those are then reserved for it. Both are at most a sixteenth of
	//! what is free. Where only reserved blocks are left, all reservations end.
	//! With 'exact', for a file whose size is known, takes no more than 'count' and reserves nothing.
	std::vector<Range> Allocate(const ServedFile &file, uint64_t count, bool exact);
	//! Adds 'got' to the file's extents, and to the response.
	void Give(ServedFile &file, const std::vector<Range> &got, Writer &w);
	//! Ends the file's reservation. The last close does, and a truncate that removes blocks.
	void Unreserve(const ServedFile &file);
	//! Frees blocks, or holds them while a read lease older than their release may still name them.
	void Release(Range range);
	//! Frees the held blocks no read lease can name any more.
	void FreeHeld();
	//! Increments the index version after a change to names, sizes or extents, and queues a reply to every watch.
	void Changed();
	//! Removes a file's blocks past the first `keep`. Those that the table on the drive names go to 'pending_free',
	//! which WriteTable releases after the next table write; the others are released at once. Those that no index
	//! named either, such as those of a grant that the file did not use, are free at once, whatever read leases there are.
	void Drop(ServedFile &file, uint64_t keep);
	void TruncateFile(ServedFile &file, uint64_t size);
	//! A version no file of the pool has had.
	uint64_t NextVersion();
	//! Removes the file from 'files'. FinishUnlink, called once a table without the file is on the drive, releases
	//! the file's blocks, or leaves them to the close of the file's last handle.
	void Unlink(const std::shared_ptr<ServedFile> &file);
	void FinishUnlink(const std::shared_ptr<ServedFile> &file);
	void CheckOwner(const ServedFile &file, int fd);
	//! Throws ENOTDIR where a directory of 'name' is a file.
	void CheckParents(const std::string &name) const;
	//! Throws EFBIG for a size past INT64_MAX, below which no sum of a size and a block overflows.
	static void CheckSize(uint64_t size);
	//! Throws ENOSPC where the table would have no room for the entries with 'added' bytes more and 'removed' less,
	//! besides an extent for each of the pool's blocks. Called before a request changes anything, so that the
	//! table of every accepted request fits.
	void CheckRoom(uint64_t added, uint64_t removed) const;
	//! Writes the directories and the persistent files, each file with its durable size and the extents up to it, as the
	//! next generation of the table. Rethrows ENOSPC; on any other failure prints the error and exits the process.
	void WriteTable();

	bool IsDirectory(const std::string &name) const;
	//! The names directly in 'dir', with directories implied by deeper names among them.
	std::map<std::string, EntryKind> Children(const std::string &dir) const;
	uint64_t BlocksFor(uint64_t size) const;

	std::unique_ptr<Pool> pool;
	Superblock sb;
	uint64_t generation = 0;
	//! The last version given to a file. Starts at random, since the table does not store versions: one from before a
	//! restart of the server then matches no file.
	uint64_t last_version;
	std::map<std::string, std::shared_ptr<ServedFile>> files;
	std::set<std::string> dirs;
	Geometry geometry;
	FreeSpace space;
	//! The blocks after a file's last that no other file gets while there are others. Neither the client nor the table
	//! on the drive knows of them. They are not in 'space'.
	std::map<const ServedFile *, Range> reservations;
	std::vector<Range> pending_free;
	std::map<int, Conn> conns;
	uint64_t next_handle = 1;
	int cache_fd = -1;
	uint64_t cache_bytes = 0;
	//! The connections whose hello was answered and that have not been passed the cache yet
	std::vector<int> greeted;

	struct ReadLease {
		int fd;
		uint64_t version;
		bool watching;
	};
	uint64_t index_version = 0;
	//! Advances whenever a name is added, removed or renamed; a LIST returns it, so that a client paging
	//! through a directory learns that it changed. Zero is never a version.
	uint64_t names_version = 1;
	std::map<uint64_t, ReadLease> read_leases;
	uint64_t next_lease = 1;
	//! Released blocks, each with the index version at its release, kept from reuse for older read leases.
	std::vector<std::pair<uint64_t, Range>> held;
	std::vector<std::pair<int, std::vector<uint8_t>>> replies;
	//! Set by a request that is answered later.
	bool deferred = false;
	//! What the request being handled did, for the trace.
	std::string note;

	// Defined in view.cpp, so the FUSE structs stay out of this header
	struct ViewState;
	struct ViewOps;
	struct ViewDeleter {
		void operator()(ViewState *v) const;
	};
	std::unique_ptr<ViewState, ViewDeleter> view;
};

} // namespace xnvme_usfs
