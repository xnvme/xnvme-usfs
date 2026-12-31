// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "cache.hpp"
#include "protocol.hpp"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace xnvme_usfs {

class Session;

enum class Io : uint8_t { READ, WRITE };

//! One read or write of a range of a file, in flight from File::Submit until 'done'. The submitting thread's queues
//! carry it, so that thread polls it: Poll reaps without waiting, Wait blocks. A write's buffer may be reused once
//! Submit returns; a read's must stay valid until the request is done, and the request must stay in place.
struct Request {
	Io op = Io::READ;
	void *buf = nullptr;
	uint64_t nbytes = 0;
	uint64_t offset = 0;
	//! A read directly into 'buf', memory from Member::AllocDma or of a registered dma-buf; the CPU neither reads nor
	//! writes the bytes. The range must be whole blocks that the file has on the drives, with no hole and no appends
	//! held in memory, else the request fails with EINVAL. Where the file ends inside the last block, the rest of that
	//! block is what the drive holds, which need not be zeros.
	bool direct = false;
	//! A read that neither looks in the pool's cache nor fills it, as through a handle opened with
	//! 'uncached' in struct xnvme_usfs_open_opts. A write drops what it overwrites from the cache either way.
	bool uncached = false;
	//! For the caller's use; the library neither reads nor writes it.
	void *tag = nullptr;

	bool done = false;
	//! 0, or the errno of the first part that failed.
	int status = 0;
	//! The bytes read or written; a read stops at the end of the file.
	uint64_t result = 0;

	Completion completion;
	//! The members the request's commands went to, which Poll and Wait reap.
	std::vector<Member *> members;

	//! A range of a read from the drive, in pages of the cache, to put in the cache once the request completes; and
	//! where a part of the pages is the caller's, the part to copy to 'to', from 'skip' into 'pages'.
	struct Fill {
		uint32_t member;
		uint64_t offset;
		uint64_t nbytes;
		uint8_t *pages;
		std::shared_ptr<uint8_t> bounce;
		uint8_t *to;
		uint64_t skip;
		uint64_t copy;
		std::vector<uint64_t> tokens;
	};
	//! A range a write covers, to drop from the cache once the request completes.
	struct Written {
		uint32_t member;
		uint64_t offset;
		uint64_t nbytes;
	};
	Cache *cache = nullptr;
	std::vector<Fill> fills;
	std::vector<Written> written;
	//! The count of writes in flight of the file a write belongs to, for the write to leave once it completes.
	std::atomic<uint32_t> *writing = nullptr;
};

//! Reaps what has completed for 'r' without waiting; returns whether it is done.
bool Poll(Request &r);
//! Waits until 'r' is done, with PacedWait and the wait class of the request's size.
void Wait(Request &r);

//! A file open through a Session, shared by every handle an engine has on its name: one handle at the server, one
//! size and one list of extents, as POSIX gives one inode to all of a process's descriptors. Safe to use from several
//! threads; reads and writes of different ranges run concurrently.
class File {
public:
	File(std::shared_ptr<Session> session, std::string name, Opened opened);
	~File();
	File(const File &) = delete;
	File &operator=(const File &) = delete;

	//! Starts 'r': splits its range by where it lies on the members and starts every piece on its member's queue, so the
	//! pieces of a range that spans members are in flight together. A write leases the blocks it needs first. A hole, a
	//! range of the file past its last block, reads as zeros. Throws no Error; a failure completes 'r' with its errno.
	void Submit(Request &r);
	//! Submit and Wait, for callers without anything to overlap. Reads return the bytes read, fewer at the end of
	//! the file; both throw on failure. 'uncached' is Request::uncached.
	uint64_t Read(void *buffer, uint64_t nbytes, uint64_t offset, bool uncached = false);
	void Write(const void *buffer, uint64_t nbytes, uint64_t offset);
	//! Writes what the append buffer holds, throwing if that fails; a handle's close calls it, since the file
	//! itself may outlive the handle and cannot report from its destructor.
	void Flush();
	//! Flushes the members, then commits the size and extent map through the pool's server.
	void Sync();
	void Truncate(uint64_t new_size);
	//! Has the file keep the blocks that its first 'nbytes' bytes need, whatever its size, until a truncate.
	void Allocate(uint64_t nbytes);
	uint64_t Size();
	//! The name the file has now: Session::Rename changes it, on whichever thread renames.
	std::string Name();

	//! A range of the file that is one range of a member, or a hole past the last block.
	struct Piece {
		bool hole;
		uint32_t index; //!< Of the member in the pool
		uint64_t at;    //!< The offset on the member
		uint64_t nbytes;
		//! What Begin has left to transfer: 'left' bytes between 'buf' and 'where' on 'member'; none for a hole, or for
		//! a piece read from the cache.
		Member *member;
		uint8_t *buf;
		uint64_t where;
		uint64_t left;
	};

private:
	//! Submit without tracing it, for Read and Write, which trace themselves.
	void Start(Request &r);
	//! Has the server give the file a new version before a write, unless it has since the last StatOpen. Called under
	//! 'lock'.
	void Modify();
	//! What the server has for the file, with the size in this process; the next write gives the file a new version.
	xnvme_usfs::Stat StatOpen();
	//! Leases blocks up to 'end', and adds them. Called under 'lock'.
	void LeaseTo(uint64_t end);
	//! Adds blocks from the server at the end of the file, and zeroes the part of them below 'size', which a truncate
	//! grew the file to: a leased block holds what an earlier file wrote. Called under 'lock'.
	void Add(const std::vector<Range> &ranges);
	//! Writes zeros over the bytes from 'from' to 'to' that lie in the file's blocks, and waits for the writes; the
	//! whole blocks with Write Zeroes where the controller has it. Called under 'lock'.
	void ZeroRange(uint64_t from, uint64_t to);
	//! Whether an append of 'nbytes' stays in the stage until a sync instead of being written at once: unless
	//! XNVME_USFS_APPEND_BUFFER is 0, and only where the append is smaller than one command.
	bool Held(uint64_t nbytes) const;
	//! Bytes past 'size' the stage holds that are not on the drive yet. Called under 'lock'.
	uint64_t Pending() const;
	//! Loads the block holding the end of the file into the stage, if it is not there. Called under 'lock'.
	void LoadStage();
	//! Copies an append into the stage, writing the stage out each time it fills. Called under 'lock'.
	void Stage(const uint8_t *bytes, uint64_t nbytes);
	//! Writes what the stage holds as whole blocks, synchronously, so two appends to one block can never complete out
	//! of order, then keeps the block holding the new end. Called under 'lock'.
	void WriteStage();
	//! Splits a range where it goes on elsewhere on the members. Called under 'lock'.
	std::vector<Piece> Pieces(uint64_t nbytes, uint64_t offset);
	//! Reads piece 'p' of 'r' into 'out' from the pool's cache where it holds all of the piece's pages, else has
	//! Begin read it from the drive, and with 'fill' has it read the pages whole and adds a Fill to 'r'.
	void ReadCached(Request &r, Piece &p, uint8_t *out, bool fill);
	//! Marks all of the piece for Begin to transfer, and adds its member to the request's.
	void Transfer(Request &r, Piece &p);
	//! Starts the transfers of the pieces. Over several members, each gets one command in turn: starting a command
	//! waits while the member's queue is full, so a whole piece at a time would leave the other members idle.
	void Begin(Request &r, std::vector<Piece> &pieces);

	friend class Session;

	std::shared_ptr<Session> session;
	uint64_t handle;
	std::mutex lock;
	//! Under 'lock'; Name() is for where it is not held.
	std::string name;
	uint64_t size;
	Extents extents;
	//! How many of the file's blocks hold zeros or data below 'size'; Add zeroes the others. Under 'lock'.
	uint64_t zeroed;
	//! Whether a sync has something to commit. The first one does, since what an earlier handle wrote and closed
	//! without a sync is not committed. Under 'lock'.
	bool dirty = true;
	//! Whether no caller has read the version that the last Modify, or the open, gave the file. Under 'lock'.
	bool modified;
	//! Whether writes were in flight at the last StatOpen. They may land after what a caller read next, so the next
	//! StatOpen gives the file a new version. Under 'lock'.
	bool raced = false;
	std::atomic<uint32_t> writing {0};
	//! DMA memory of one command's size holding the file from 'stage_at', the start of the block holding the end,
	//! for 'stage_fill' bytes: that block as on the drive, then appends past 'size' not written yet. Appends stay there
	//! unless XNVME_USFS_APPEND_BUFFER is 0, and are lost when the process exits before writing them. Zero past
	//! 'stage_fill', so a write pads with zeros. 'stage_at' is NO_STAGE when the block is not loaded. Under 'lock'.
	static constexpr uint64_t NO_STAGE = UINT64_MAX;
	uint8_t *stage = nullptr;
	uint64_t stage_nbytes = 0;
	uint64_t stage_at = NO_STAGE;
	uint64_t stage_fill = 0;
};

//! A process's connection to one pool's server, and the members it opened to do I/O on the pool itself. Engines
//! keep one per pool per process; the adapters' registries do that.
class Session : public std::enable_shared_from_this<Session> {
public:
	Session(const std::string &pool, const std::string &socket_path, const Access &access);
	~Session();

	//! Opens 'name', sharing the File already open in this process if there is one.
	std::shared_ptr<File> Open(const std::string &name, const OpenOptions &opts = {});
	//! The File open in this session under 'name', or null. Its size is the size in this process; the server has a
	//! size only as of the last commit, truncate or close.
	std::shared_ptr<File> Find(const std::string &name);
	//! What the pool has under 'name'; the size of a file open in this session is the size in this process.
	xnvme_usfs::Stat StatName(const std::string &name);
	//! These three change the names on the server and in the session with no open of a name in between. A File still
	//! open under a name removed, or renamed onto, stays usable through its handles and is no longer found by name.
	void Remove(const std::string &name);
	void Rmdir(const std::string &directory);
	void Rename(const std::string &from, const std::string &to);

	Member &MemberAt(uint32_t index) {
		return *members[index];
	}
	//! The member whose AllocDma serves the session's buffers: HOMI keeps one heap for all the members it serves.
	Member &DmaMember() {
		return *members[0];
	}
	void SyncMembers();
	//! Calls 'write', which writes 'nbytes' at 'at' of member 'index' and returns once the write has completed,
	//! dropping the range from the pool's cache before and after it.
	template <class F>
	void Overwrite(uint32_t index, uint64_t at, uint64_t nbytes, F write) {
		if (!cache) {
			return write();
		}
		cache->Drop(index, at, nbytes);
		try {
			write();
		} catch (...) {
			cache->Drop(index, at, nbytes);
			throw;
		}
		cache->Drop(index, at, nbytes);
	}

	std::string pool;
	std::string socket_path;
	Client client;
	Geometry geometry;
	//! The block in which the pool allocates space
	uint64_t block_size;
	//! The largest logical block of the members, in whole numbers of which a direct read is
	uint32_t lba_size = 0;
	//! True unless XNVME_USFS_APPEND_BUFFER is 0: files hold appends in memory until a sync, up to one command.
	bool buffer_appends = true;
	//! The pool's cache, where its server has one.
	std::unique_ptr<Cache> cache;
	//! The pieces of reads, each the part of a read that is one range of a member, that this process read from the
	//! cache and from the drive through it.
	std::atomic<uint64_t> cache_hits {0};
	std::atomic<uint64_t> cache_misses {0};

private:
	void Sample(const std::string &path);

	std::vector<std::unique_ptr<Member>> members;
	//! Runs Sample when XNVME_USFS_STATS is set, until the Session is destroyed.
	std::thread sampler;
	std::atomic<bool> stop_sampling {false};
	//! The File open under 'name', or null. Waits for one that is closing, so that what the server has for the name is
	//! what the File left. The caller holds 'files_lock' as 'guard'.
	std::shared_ptr<File> OpenUnder(const std::string &name, std::unique_lock<std::mutex> &guard);
	//! Closes the file at the server and removes it from 'files', from its destructor.
	void Closed(File &file);

	friend class File;

	struct OpenFile {
		std::weak_ptr<File> file;
		//! The File, to compare with when it closes and 'file' has expired
		const File *is;
	};
	std::mutex files_lock;
	//! Notified under 'files_lock' when a File has closed.
	std::condition_variable closed;
	std::unordered_map<std::string, OpenFile> files;
};

} // namespace xnvme_usfs
