// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

#include "layout.hpp"

#include "error.hpp"
#include "per_thread.hpp"
#include "wire.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <exception>
#include <random>
#include <thread>
#include <unordered_map>

extern "C" {
#include <libxnvme.h>
#include <libxnvme_usfs.h>
#include <linux/raid/md_p.h>
#include <sys/prctl.h>
#include <unistd.h>
}

namespace xnvme_usfs {

std::string Format(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	char small[512];
	int n = vsnprintf(small, sizeof(small), fmt, ap);
	va_end(ap);
	if (n < int(sizeof(small))) {
		return std::string(small, n < 0 ? 0 : size_t(n));
	}
	std::string s(size_t(n) + 1, '\0');
	va_start(ap, fmt);
	vsnprintf(&s[0], s.size(), fmt, ap);
	va_end(ap);
	s.resize(size_t(n));
	return s;
}

void Fail(int code, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	char buf[1024];
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	throw Error(code, buf);
}

//! Slice-by-8 tables of the reflected polynomial 0xEDB88320: TABLES[0][b] is the CRC of the byte b, and TABLES[k][b]
//! that of b followed by k zero bytes, so eight bytes take eight lookups instead of 64 shifts
static constexpr std::array<std::array<uint32_t, 256>, 8> TABLES = [] {
	std::array<std::array<uint32_t, 256>, 8> t {};
	for (uint32_t b = 0; b < 256; b++) {
		uint32_t crc = b;
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
		t[0][b] = crc;
	}
	for (uint32_t b = 0; b < 256; b++) {
		for (size_t k = 1; k < 8; k++) {
			t[k][b] = (t[k - 1][b] >> 8) ^ t[0][t[k - 1][b] & 0xff];
		}
	}
	return t;
}();

uint32_t Crc32(const uint8_t *data, size_t n, uint32_t crc) {
	crc = ~crc;
	for (; n >= 8; data += 8, n -= 8) {
		uint32_t lo = crc ^ (uint32_t(data[0]) | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 |
		                     uint32_t(data[3]) << 24);
		uint32_t hi = uint32_t(data[4]) | uint32_t(data[5]) << 8 | uint32_t(data[6]) << 16 | uint32_t(data[7]) << 24;
		crc = TABLES[7][lo & 0xff] ^ TABLES[6][(lo >> 8) & 0xff] ^ TABLES[5][(lo >> 16) & 0xff] ^ TABLES[4][lo >> 24] ^
		      TABLES[3][hi & 0xff] ^ TABLES[2][(hi >> 8) & 0xff] ^ TABLES[1][(hi >> 16) & 0xff] ^ TABLES[0][hi >> 24];
	}
	for (; n; data++, n--) {
		crc = (crc >> 8) ^ TABLES[0][(crc ^ *data) & 0xff];
	}
	return ~crc;
}

static const uint8_t MAGIC[8] = {'X', 'N', 'V', 'M', 'E', 'F', 'S', 0};

static constexpr size_t OFF_VERSION = 8;
static constexpr size_t OFF_INDEX = 12;
static constexpr size_t OFF_COUNT = 16;
static constexpr size_t OFF_UUID = 24;
static constexpr size_t OFF_BLOCK = 40;
static constexpr size_t OFF_SLOT = 48;
static constexpr size_t OFF_DATA = 56;
static constexpr size_t OFF_NAME = 64;
static constexpr size_t OFF_MEMBERS = OFF_NAME + MAX_POOL_NAME;
static constexpr size_t OFF_CRC = SUPERBLOCK_SIZE - 4;
static_assert(OFF_MEMBERS + MAX_MEMBERS * MAX_MEMBER_PATH <= OFF_CRC, "members must fit before the checksum");

static void Put32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		p[i] = uint8_t(v >> (8 * i));
	}
}

static void Put64(uint8_t *p, uint64_t v) {
	for (int i = 0; i < 8; i++) {
		p[i] = uint8_t(v >> (8 * i));
	}
}

static uint16_t Get16(const uint8_t *p) {
	return uint16_t(p[0] | p[1] << 8);
}

static uint32_t Get32(const uint8_t *p) {
	return Reader(p, 4).U32();
}

static uint64_t Get64(const uint8_t *p) {
	return Reader(p, 8).U64();
}

static std::string FixedString(const uint8_t *p, size_t width) {
	return std::string(reinterpret_cast<const char *>(p), strnlen(reinterpret_cast<const char *>(p), width));
}

void Superblock::Encode(uint8_t *block) const {
	memset(block, 0, SUPERBLOCK_SIZE);
	memcpy(block, MAGIC, sizeof(MAGIC));
	Put32(block + OFF_VERSION, layout_version);
	Put32(block + OFF_INDEX, member_index);
	Put32(block + OFF_COUNT, uint32_t(members.size()));
	memcpy(block + OFF_UUID, pool_uuid, sizeof(pool_uuid));
	Put64(block + OFF_BLOCK, block_size);
	Put64(block + OFF_SLOT, slot_size);
	Put64(block + OFF_DATA, data_offset);
	memcpy(block + OFF_NAME, pool_name.data(), pool_name.size());
	for (size_t i = 0; i < members.size(); i++) {
		memcpy(block + OFF_MEMBERS + i * MAX_MEMBER_PATH, members[i].data(), members[i].size());
	}
	Put32(block + OFF_CRC, Crc32(block, OFF_CRC));
}

Superblock Superblock::Decode(const uint8_t *block, const std::string &where) {
	if (memcmp(block, MAGIC, sizeof(MAGIC)) != 0) {
		Fail(EINVAL, "xnvme usfs: %s is not a pool member: bad magic in its superblock", where.c_str());
	}
	Superblock sb;
	sb.layout_version = Get32(block + OFF_VERSION);
	if (sb.layout_version != LAYOUT_VERSION) {
		Fail(EINVAL, "xnvme usfs: %s has layout version %u, this build reads version %u", where.c_str(), sb.layout_version,
		     LAYOUT_VERSION);
	}
	if (Get32(block + OFF_CRC) != Crc32(block, OFF_CRC)) {
		Fail(EINVAL, "xnvme usfs: %s has a corrupt superblock: checksum mismatch", where.c_str());
	}
	sb.member_index = Get32(block + OFF_INDEX);
	uint32_t count = Get32(block + OFF_COUNT);
	if (count == 0 || count > MAX_MEMBERS || sb.member_index >= count) {
		Fail(EINVAL, "xnvme usfs: %s has a corrupt superblock: member %u of %u", where.c_str(), sb.member_index, count);
	}
	memcpy(sb.pool_uuid, block + OFF_UUID, sizeof(sb.pool_uuid));
	sb.block_size = Get64(block + OFF_BLOCK);
	sb.slot_size = Get64(block + OFF_SLOT);
	sb.data_offset = Get64(block + OFF_DATA);
	if (sb.block_size < MIN_BLOCK_SIZE || sb.data_offset < SUPERBLOCK_SIZE + 2 * sb.slot_size) {
		Fail(EINVAL, "xnvme usfs: %s has a corrupt superblock: inconsistent geometry", where.c_str());
	}
	sb.pool_name = FixedString(block + OFF_NAME, MAX_POOL_NAME);
	for (size_t i = 0; i < count; i++) {
		sb.members.push_back(FixedString(block + OFF_MEMBERS + i * MAX_MEMBER_PATH, MAX_MEMBER_PATH));
	}
	return sb;
}

// A table slot starts with this header; the CRC covers the header, its CRC field zeroed, and the payload.
static const uint8_t TABLE_MAGIC[8] = {'X', 'N', 'V', 'M', 'E', 'M', 'A', 'P'};
static constexpr size_t TABLE_HEADER = 64;
//! The room a slot has besides that for the pool's extents, at most one a block.
static constexpr uint64_t TABLE_NAMES = 1ULL << 20;
static constexpr size_t TOFF_CRC = 12;
static constexpr size_t TOFF_UUID = 16;
static constexpr size_t TOFF_GEN = 32;
static constexpr size_t TOFF_LEN = 40;

static uint64_t AlignUp(uint64_t v, uint64_t a) {
	return (v + a - 1) / a * a;
}

static std::vector<uint8_t> EncodeTable(const Table &table, const Superblock &sb) {
	Writer w;
	w.buf.resize(TABLE_HEADER);
	w.U32(uint32_t(table.entries.size()));
	for (auto &e : table.entries) {
		w.U8(uint8_t(e.kind));
		w.Str(e.name);
		w.U64(e.size);
		Put(w, e.extents);
	}
	auto &buf = w.buf;
	uint64_t payload = buf.size() - TABLE_HEADER;
	memcpy(buf.data(), TABLE_MAGIC, sizeof(TABLE_MAGIC));
	Put32(buf.data() + 8, LAYOUT_VERSION);
	memcpy(buf.data() + TOFF_UUID, sb.pool_uuid, sizeof(sb.pool_uuid));
	Put64(buf.data() + TOFF_GEN, table.generation);
	Put64(buf.data() + TOFF_LEN, payload);
	Put32(buf.data() + TOFF_CRC, Crc32(buf.data(), buf.size()));
	buf.resize(AlignUp(buf.size(), SUPERBLOCK_SIZE), 0);
	if (buf.size() > sb.slot_size) {
		Fail(ENOSPC, "xnvme usfs: the extent map table needs %zu bytes, a slot holds %llu", buf.size(),
		     (unsigned long long)sb.slot_size);
	}
	return buf;
}

//! False when the slot holds no table of this pool, or a torn or corrupt one.
static bool DecodeTable(std::vector<uint8_t> &slot, const Superblock &sb, Table &table) {
	uint8_t *h = slot.data();
	if (memcmp(h, TABLE_MAGIC, sizeof(TABLE_MAGIC)) != 0 || Get32(h + 8) != LAYOUT_VERSION ||
	    memcmp(h + TOFF_UUID, sb.pool_uuid, sizeof(sb.pool_uuid)) != 0) {
		return false;
	}
	uint64_t payload = Get64(h + TOFF_LEN);
	if (payload > slot.size() - TABLE_HEADER) {
		return false;
	}
	uint32_t crc = Get32(h + TOFF_CRC);
	Put32(h + TOFF_CRC, 0);
	if (Crc32(h, TABLE_HEADER + payload) != crc) {
		return false;
	}
	table.generation = Get64(h + TOFF_GEN);
	Reader r(h + TABLE_HEADER, payload);
	auto count = r.U32();
	table.entries.clear();
	for (uint32_t i = 0; i < count; i++) {
		Entry e;
		e.kind = EntryKind(r.U8());
		e.name = r.Str();
		e.size = r.U64();
		e.extents = GetExtents(r);
		table.entries.push_back(std::move(e));
	}
	return true;
}

std::string DefaultBackend() {
	auto env = getenv("XNVME_USFS_BACKEND");
	return env && *env ? std::string(env) : std::string("upcie");
}

void ValidateBackend(const std::string &backend) {
	if (backend != "upcie" && backend != "io_uring" && backend != "io_uring_direct" && backend != "io_uring_cmd") {
		Fail(ENOTSUP,
		     "xnvme usfs: backend '%s' is not available; 'upcie', 'io_uring', 'io_uring_direct' and "
		     "'io_uring_cmd' are",
		     backend.c_str());
	}
}

void ValidateAccess(const Access &access) {
	ValidateBackend(access.backend);
	if (access.backend == "upcie" && access.homi_id == 0) {
		Fail(EINVAL, "xnvme usfs: uPCIe members are reached through HOMI; set the HOMI id");
	}
}

static std::vector<std::string> Entries(const std::string &directory) {
	std::vector<std::string> names;
	if (auto dir = opendir(directory.c_str())) {
		while (auto entry = readdir(dir)) {
			names.push_back(entry->d_name);
		}
		closedir(dir);
	}
	return names;
}

static bool IsPciAddress(const std::string &name) {
	unsigned domain, bus, device, function;
	int length = 0;
	return isxdigit((unsigned char)name[0]) &&
	       sscanf(name.c_str(), "%8x:%2x:%2x.%1x%n", &domain, &bus, &device, &function, &length) == 4 &&
	       size_t(length) == name.size();
}

std::string KernelDevice(const std::string &name, bool character, const std::string &devices) {
	if (!IsPciAddress(name)) {
		return name;
	}
	auto driver = devices + "/" + name + "/nvme";
	for (auto &controller : Entries(driver)) {
		for (auto &entry : Entries(driver + "/" + controller)) {
			unsigned drive, path, number, nsid = 0;
			int length = 0;
			// With multipath, the entry is a path to the namespace, nvme0c1n1, and the device is nvme0n1
			if ((sscanf(entry.c_str(), "nvme%un%u%n", &drive, &number, &length) != 2 &&
			     sscanf(entry.c_str(), "nvme%uc%un%u%n", &drive, &path, &number, &length) != 3) ||
			    size_t(length) != entry.size()) {
				continue;
			}
			if (auto f = fopen((driver + "/" + controller + "/" + entry + "/nsid").c_str(), "r")) {
				if (fscanf(f, "%u", &nsid) != 1) {
					nsid = 0;
				}
				fclose(f);
			}
			if (nsid == 1) {
				return (character ? "/dev/ng" : "/dev/nvme") + std::to_string(drive) + "n" + std::to_string(number);
			}
		}
	}
	Fail(ENXIO, "xnvme usfs: cannot open member '%s': the kernel's nvme driver has no namespace 1 at the PCI address",
	     name.c_str());
}

void ValidateName(const std::string &name) {
	if (name.empty() || name.size() > MAX_FILE_NAME) {
		Fail(ENAMETOOLONG, "xnvme usfs: a file name is 1 to %zu bytes", MAX_FILE_NAME);
	}
	size_t start = 0;
	while (start <= name.size()) {
		auto slash = name.find('/', start);
		auto part = name.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
		if (part.empty() || part == "." || part == "..") {
			Fail(EINVAL, "xnvme usfs: '%s' is not a file name the pool holds", name.c_str());
		}
		if (slash == std::string::npos) {
			break;
		}
		start = slash + 1;
	}
}

//! The GPT partition type Linux RAID, a19d880f-05fc-4d3b-a006-743f0f84911e, as the GPT stores it.
static constexpr uint8_t RAID_PARTITION_TYPE[16] = {0x0f, 0x88, 0x9d, 0xa1, 0xfc, 0x05, 0x3b, 0x4d,
                                                    0xa0, 0x06, 0x74, 0x3f, 0x0f, 0x84, 0x91, 0x1e};

//! One namespace, or one partition of it, opened through xNVMe and driven with NVM commands; any byte range may be
//! asked for. A member is one drive, or the drives of a stripe set.
class Drive {
public:
	//! 'raid' admits a partition of the type Linux RAID besides PARTITION_TYPE, as a drive of a stripe set.
	Drive(const std::string &path, const Access &access, Member::Stats &stats, bool raid);
	~Drive();
	Drive(const Drive &) = delete;
	Drive &operator=(const Drive &) = delete;

	void BeginRead(void *buf, uint64_t nbytes, uint64_t offset, Completion *c = nullptr);
	void BeginWrite(const void *buf, uint64_t nbytes, uint64_t offset, Completion *c = nullptr);
	void BeginFlush(Completion *c = nullptr);
	void *AllocDma(uint64_t nbytes);
	void FreeDma(void *p);
	void RegisterDmabuf(int fd, void *vaddr, uint32_t kind);
	void UnregisterDmabuf(void *vaddr);
	void BeginReadDirect(void *dma, uint64_t nbytes, uint64_t offset, Completion *c = nullptr);
	void BeginWriteDirect(const void *dma, uint64_t nbytes, uint64_t offset, Completion *c = nullptr);
	uint64_t CommandBytes() const {
		return chunk;
	}
	void Reap();
	void Finish(int cls = FINISH_CLASS);
	//! Reaps, and returns whether nothing the calling thread started is in flight. Fails as Finish does.
	bool Finished();
	void Read(void *buf, uint64_t nbytes, uint64_t offset);
	void Write(const void *buf, uint64_t nbytes, uint64_t offset);
	void Zero(uint64_t offset, uint64_t nbytes);
	//! Moves the drive's start 'skip' bytes on and makes it 'nbytes' long, as a partition or a stripe set's data area.
	void Narrow(uint64_t skip, uint64_t nbytes);

	uint32_t BlockSize() const {
		return lba_nbytes;
	}
	const std::string &Path() const {
		return path;
	}
	uint64_t Size() const {
		return size;
	}
	uint64_t Base() const {
		return base;
	}

	struct HwQueue;
	struct ThreadQueue;
	//! Waits for the commands of an exiting thread to complete, then frees the queue unless other threads share it.
	void Release(ThreadQueue *t);

private:
	//! The calling thread's place on a queue of this drive, taken on first use: on a queue made for the thread, or,
	//! where none can be made, on the queue of this process that the fewest threads share.
	ThreadQueue &Queue();
	//! A new queue, or null with 'err' set to a negative errno.
	std::unique_ptr<HwQueue> MakeQueue(int &err);
	void FreeQueues();
	void BeginDirect(uint8_t opc, void *dma, uint64_t nbytes, uint64_t offset, Completion *c);
	//! Narrows the drive to partition 'number' of the namespace's GPT.
	void OpenPartition(uint32_t number, bool raid);

	std::string path;
	xnvme_dev *dev = nullptr;
	//! Set for the kernel backends, which reach the drive through the kernel's nvme driver.
	bool kernel = false;
	//! Through a block device, whose reads and writes complete with the bytes moved rather than an NVMe status.
	bool counted = false;
	uint32_t nsid = 0;
	uint32_t lba_nbytes = 0;
	//! The largest command: MDTS, and at most the slot size of a queue.
	uint64_t chunk = 0;
	uint64_t size = 0;
	//! Where the drive starts on the namespace: a partition's first byte, then a stripe set's data offset.
	uint64_t base = 0;
	//! Distinguishes drives in each thread's table of queues, where a freed drive's address may come back.
	uint64_t id = 0;
	Member::Stats *stats;
	std::mutex queues_lock;
	std::vector<HwQueue *> queues;
	//! Held by writes that cover a block only in part, between reading the block and writing it back.
	std::mutex rmw;
};

// A queue on a drive: QUEUE_DEPTH commands of at most SLOT_MAX bytes, each with a slot of DMA memory, which under
// uPCIe comes from the HOMI server's heap. The queue has QUEUE_DEPTH slots, so a command that has a slot has a place
// in the queue. The HOMI server has one heap for all the drives it holds, and every thread of every client has
// a queue on each drive of its member, so a slot's memory is allocated when a command first needs it, not when the
// queue is made. A controller may grant fewer queues than there are threads, some consumer drives 15, and the threads
// left without one share the queues of the others.
static constexpr uint32_t QUEUE_DEPTH = 32;
static constexpr uint64_t SLOT_MAX = 256ULL << 10;
//! Slots allocated with the queue: a write covering a block in part holds one while it reads the block into another.
static constexpr uint32_t QUEUE_SLOTS_FIRST = 2;

struct Drive::HwQueue {
	struct Pending {
		HwQueue *queue;
		//! The thread that submitted the command; null once that thread has exited without the command completing.
		ThreadQueue *thread;
		uint32_t slot;
		//! Where a read's bytes go, from where in the slot, and how many; null for writes and flushes.
		uint8_t *copy_to;
		uint64_t copy_from;
		uint64_t copy_nbytes;
		Completion *completion;
	};

	//! Held for every use of the queue and of the members below, which the queue's threads share.
	std::mutex lock;
	//! The threads on the queue, more than one where the drive had no queue left. Under the drive's queues_lock.
	std::vector<ThreadQueue *> threads;
	xnvme_queue *queue = nullptr;
	//! Reads and writes complete with the bytes moved, and the end of the device as a short count, not an error.
	bool counted = false;
	//! The drive's base, added to every command's offset.
	uint64_t base = 0;
	xnvme_dev *dev = nullptr;
	//! Each slot's DMA memory, null until a command first needs it.
	uint8_t *slots[QUEUE_DEPTH] = {};
	uint64_t slot_nbytes = 0;
	std::vector<uint32_t> free_slots;
	Pending pending[QUEUE_DEPTH];
	//! Each slot's command, for the member's stats when it completes.
	uint8_t opc[QUEUE_DEPTH];
	uint64_t nbytes[QUEUE_DEPTH];
	//! A read's submission, in steady-clock nanoseconds, and its latency class.
	uint64_t submitted[QUEUE_DEPTH];
	uint8_t latency_class[QUEUE_DEPTH];
	Member::Stats *stats = nullptr;

	uint8_t *Slot(uint32_t slot) {
		return slots[slot];
	}
	void FreeSlots() {
		for (auto slot : slots) {
			if (slot) {
				xnvme_buf_free(dev, slot);
			}
		}
	}
};

//! A thread's place on a queue. Whichever thread of the queue finds a command completed copies a read's bytes and
//! frees the slot, so that a thread that does not poll holds up no other, and leaves the command in 'landed' of the
//! thread that submitted it. Only that thread touches its Completions, in Land.
struct Drive::ThreadQueue {
	struct Landed {
		Completion *completion;
		bool failed;
		//! The command succeeded but moved 'moved' of 'nbytes' bytes
		bool moved_less;
		//! The status field of the command's completion queue entry
		uint16_t status;
		uint64_t moved;
		uint64_t nbytes;
	};

	HwQueue *hw = nullptr;
	//! Under the queue's lock.
	std::vector<Landed> landed;
	//! The commands taken from 'landed', kept for its memory.
	std::vector<Landed> landing;
	//! The thread's commands that Land has not seen.
	uint32_t outstanding = 0;
	//! Set by a command that failed since the thread's last Finish.
	bool failed = false;
};

//! Locks the queue. A lock is held for a poll or a submission, too short to sleep for, and the threads that poll take
//! it again at once, so a thread that slept would find it taken; hence the tries first.
static std::unique_lock<std::mutex> Hold(Drive::HwQueue &q) {
	std::unique_lock<std::mutex> hold(q.lock, std::try_to_lock);
	for (int i = 0; i < 1000 && !hold.owns_lock() && !hold.try_lock(); i++) {
	}
	if (!hold.owns_lock()) {
		hold.lock();
	}
	return hold;
}

static uint64_t SteadyNs() {
	return uint64_t(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	        .count());
}

//! The bytes a read or a write through a block device moved, which xNVMe puts in dwords 0 and 1 of the completion.
static uint64_t Moved(const struct xnvme_cmd_ctx *ctx) {
	return uint64_t(ctx->cpl.dw1) << 32 | ctx->cpl.dw0;
}

static void Completed(struct xnvme_cmd_ctx *ctx, void *arg) {
	auto p = static_cast<Drive::HwQueue::Pending *>(arg);
	auto &q = *p->queue;
	bool failed = xnvme_cmd_ctx_cpl_status(ctx) != 0;
	auto opc = q.opc[p->slot];
	auto nbytes = q.nbytes[p->slot];
	bool moved_less = !failed && q.counted &&
	                  (opc == XNVME_SPEC_NVM_READ_OPCODE || opc == XNVME_SPEC_NVM_WRITE_OPCODE) && Moved(ctx) != nbytes;
	failed = failed || moved_less;
	if (!failed && p->copy_to && p->thread) {
		memcpy(p->copy_to, q.Slot(p->slot) + p->copy_from, p->copy_nbytes);
	}
	auto &s = *q.stats;
	s.in_flight--;
	if (opc == XNVME_SPEC_NVM_READ_OPCODE) {
		s.reads_in_flight--;
		if (!failed) {
			s.reads++;
			s.read_bytes += nbytes;
			uint64_t us = (SteadyNs() - q.submitted[p->slot]) / 1000;
			int bucket = 0;
			while (bucket < Member::Stats::LATENCY_BUCKETS - 1 && us >= (uint64_t(1) << bucket)) {
				bucket++;
			}
			s.read_latency[q.latency_class[p->slot]][bucket]++;
		}
	} else if (opc == XNVME_SPEC_NVM_WRITE_OPCODE) {
		s.writes_in_flight--;
		if (!failed) {
			s.writes++;
			s.write_bytes += nbytes;
		}
	}
	if (p->thread) {
		p->thread->landed.push_back(
		    {p->completion, failed, moved_less, ctx->cpl.status, moved_less ? Moved(ctx) : nbytes, nbytes});
	}
	q.free_slots.push_back(p->slot);
	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

//! Hands each command that completed on 'queue' to Completed. Returns 0, also where xnvme_queue_reap() asks to be
//! called again, or the negative errno of a failed queue.
static int ReapQueue(struct xnvme_queue *queue) {
	struct xnvme_cmd_ctx *done[QUEUE_DEPTH];
	uint32_t n = 0;
	int err = xnvme_queue_reap(queue, done, QUEUE_DEPTH, &n);
	for (uint32_t i = 0; i < n; i++) {
		Completed(done[i], xnvme_cmd_ctx_get_data(done[i]));
	}
	return err == -EINTR || err == -EAGAIN || err == -EBUSY ? 0 : err;
}

//! Reports the calling thread's commands that completed, on whichever thread, to their Completions. A command of a
//! request reports its failure to the request's Completion only. Finish reads the thread's flag, and such a request
//! never calls Finish, so the flag would make a later, unrelated Finish throw.
static void Land(Drive::ThreadQueue &t) {
	for (auto &l : t.landing) {
		t.outstanding--;
		auto c = l.completion;
		if (!c) {
			t.failed = t.failed || l.failed;
			continue;
		}
		if (l.failed && !c->status) {
			c->status = EIO;
			char why[64];
			if (l.moved_less) {
				snprintf(why, sizeof(why), "transferred %llu of %llu bytes", (unsigned long long)l.moved,
				         (unsigned long long)l.nbytes);
			} else {
				snprintf(why, sizeof(why), "NVMe status type 0x%x, code 0x%02x",
				         (unsigned)xnvme_bits_get(l.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT),
				         (unsigned)xnvme_bits_get(l.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC));
			}
			c->why = why;
		}
		if (--c->outstanding == 0 && c->done) {
			c->done(c, c->arg);
		}
	}
	t.landing.clear();
}

//! Reaps the calling thread's queue and lands the thread's commands, without waiting. Returns as ReapQueue.
static int ReapThread(Drive::ThreadQueue &t) {
	int err;
	{
		auto hold = Hold(*t.hw);
		err = ReapQueue(t.hw->queue);
		t.landing.swap(t.landed);
	}
	Land(t);
	return err;
}

//! Waits until nothing the calling thread submitted is in flight, ignoring a failed queue, before the thread leaves
//! the queue or after a submission threw
static void ReapAll(Drive::ThreadQueue &t) {
	while (t.outstanding && ReapThread(t) == 0) {
	}
}

//! Takes a free slot, polling the queue until one is free; with 'buffer', a slot with its DMA memory. Where the
//! allocation of a slot's memory fails, the slots without memory are removed from the free slots, and the queue
//! continues with the slots that have memory. The caller holds the queue's lock.
static uint32_t TakeSlot(Drive::HwQueue &q, bool buffer = true) {
	for (;;) {
		while (q.free_slots.empty()) {
			if (ReapQueue(q.queue) < 0) {
				Fail(EIO, "xnvme usfs: polling a queue failed");
			}
		}
		auto slot = q.free_slots.back();
		if (buffer && !q.slots[slot]) {
			q.slots[slot] = static_cast<uint8_t *>(xnvme_buf_alloc(q.dev, q.slot_nbytes));
			if (!q.slots[slot]) {
				auto &left = q.free_slots;
				left.erase(std::remove_if(left.begin(), left.end(), [&](uint32_t s) { return !q.slots[s]; }),
				           left.end());
				continue;
			}
		}
		q.free_slots.pop_back();
		return slot;
	}
}

static bool Spin() {
	static const bool spin = [] {
		auto poll = getenv("XNVME_USFS_POLL_MODE");
		if (!poll || strcmp(poll, "paced") == 0) {
			return false;
		}
		if (strcmp(poll, "spin") != 0) {
			Fail(EINVAL, "xnvme usfs: XNVME_USFS_POLL_MODE is '%s', not 'paced' or 'spin'", poll);
		}
		return true;
	}();
	return spin;
}

int WaitClass(uint64_t nbytes) {
	int cls = 0;
	while (cls < FINISH_CLASS - 1 && nbytes > (uint64_t(4096) << cls)) {
		cls++;
	}
	return cls;
}

void PacedWait(int cls, bool (*done)(void *arg), void *arg) {
	if (done(arg)) {
		return;
	}
	constexpr uint64_t SLEEP_FROM_NS = 10000;
	//! Per class, how long this thread's waits took, as a moving average weighted 1/8 to the latest, in ns.
	static thread_local uint64_t mean_ns[FINISH_CLASS + 1];
	//! Per class, an estimate of the 10th percentile of this thread's waits, in ns. A wait shorter than the estimate
	//! lowers it by 9/160 of it, a longer one raises it by 1/160, so the estimate settles where one wait in ten is
	//! shorter.
	static thread_local uint64_t low_ns[FINISH_CLASS + 1];
	//! Per class, how many waits this thread has timed, up to SEEN. Until then 'low_ns' is the shortest of them and is not
	//! used, so that one long first wait, as of a drive that wakes up, does not lengthen the sleeps after it.
	constexpr uint8_t SEEN = 8;
	static thread_local uint8_t seen[FINISH_CLASS + 1];
	//! How much later than asked this thread's sleeps end, as a moving average weighted 1/8 to the latest, in ns.
	static thread_local uint64_t late_ns = 0;
	static thread_local bool slack_set = false;
	auto start = std::chrono::steady_clock::now();
	auto &mean = mean_ns[cls];
	auto &low = low_ns[cls];
	bool estimated = seen[cls] == SEEN;
	// Half the average, or, for long waits that vary little, the 10th percentile less the time the thread takes to wake.
	// For a short wait, such as a 4 KiB read, waking costs too much of the wait for a longer sleep to pay
	constexpr uint64_t LONG_NS = 250000;
	uint64_t sleep = mean / 2;
	if (estimated && low >= LONG_NS && low > late_ns) {
		sleep = std::max(sleep, low - late_ns);
	}
	if (!Spin() && mean >= SLEEP_FROM_NS) {
		if (!slack_set) {
			// The default timer slack of 50 us can be longer than the sleep itself
			prctl(PR_SET_TIMERSLACK, 1000UL);
			slack_set = true;
		}
		std::this_thread::sleep_for(std::chrono::nanoseconds(sleep));
		uint64_t slept = uint64_t(
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
		uint64_t late = slept > sleep ? slept - sleep : 0;
		late_ns = late_ns ? late_ns - late_ns / 8 + late / 8 : late;
		// The wait ended before the thread woke, an unknown time earlier. Averaging in the sleep as the wait's duration
		// would keep the sleeps too long after a drive has become faster, so the average is halved instead, and the
		// wait counts as shorter than the 10th percentile
		if (done(arg)) {
			mean /= 2;
			if (estimated) {
				low -= low / 160 * 9;
			}
			return;
		}
	}
	while (!done(arg)) {
	}
	uint64_t took = uint64_t(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
	mean = mean ? mean - mean / 8 + took / 8 : took;
	if (!estimated) {
		low = low ? std::min(low, took) : took;
		seen[cls]++;
	} else if (took < low) {
		low -= low / 160 * 9;
	} else {
		low += low / 160;
	}
}

//! Waits until nothing the calling thread started is in flight. The caller does not hold the queue's lock.
static void Drain(Drive::ThreadQueue &t, int cls) {
	PacedWait(
	    cls,
	    [](void *arg) {
		    auto &mine = *static_cast<Drive::ThreadQueue *>(arg);
		    if (ReapThread(mine) < 0) {
			    Fail(EIO, "xnvme usfs: polling a queue failed");
		    }
		    return mine.outstanding == 0;
	    },
	    &t);
}

//! Runs 'issue' with the queue's lock held, and on an exception waits for the commands it left in flight before
//! rethrowing: their completions write to the caller's frame.
template <class F>
static void Issue(Drive::ThreadQueue &t, F issue) {
	try {
		auto hold = Hold(*t.hw);
		issue(hold);
	} catch (...) {
		ReapAll(t);
		throw;
	}
}

//! Submits a command on the queue, whose slot 'slot' and completion record the caller has filled. 'opc' is a read,
//! a write or a flush; reads and writes move 'nbytes' at byte 'offset' through the slot, or through 'data', DMA
//! memory of the caller's, when given. The caller holds the queue's lock.
static void Submit(Drive::ThreadQueue &t, uint32_t slot, uint8_t opc, uint32_t nsid, uint32_t lba_nbytes,
                   uint64_t offset, uint64_t nbytes, void *data = nullptr) {
	auto &q = *t.hw;
	offset += q.base;
	auto ctx = xnvme_queue_get_cmd_ctx(q.queue);
	// xNVMe hands contexts out again, and its io_uring backend writes the status only of a command that failed
	memset(&ctx->cpl, 0, sizeof(ctx->cpl));
	xnvme_cmd_ctx_set_data(ctx, &q.pending[slot]);
	if (q.pending[slot].completion) {
		q.pending[slot].completion->outstanding++;
	}
	t.outstanding++;
	q.opc[slot] = opc;
	q.nbytes[slot] = nbytes;
	q.stats->in_flight++;
	if (opc == XNVME_SPEC_NVM_READ_OPCODE) {
		auto reads = ++q.stats->reads_in_flight;
		int c = reads <= 1 ? 0 : reads <= 4 ? 1 : reads <= 16 ? 2 : 3;
		q.latency_class[slot] = uint8_t(q.stats->writes_in_flight > 0 ? c + Member::Stats::LATENCY_CLASSES / 2 : c);
		q.submitted[slot] = SteadyNs();
	} else if (opc == XNVME_SPEC_NVM_WRITE_OPCODE) {
		q.stats->writes_in_flight++;
	}
	int err;
	if (opc == XNVME_SPEC_IO_FLUSH_OPCODE) {
		xnvme_cmd_prep_io_flush_args args = {};
		args.nsid = nsid;
		err = xnvme_cmd_prep_io_flush(&ctx->cmd, &args);
		if (!err) {
			err = xnvme_cmd_pass(ctx, nullptr, 0, nullptr, 0);
		}
	} else if (opc == XNVME_SPEC_NVM_WRITE_ZEROES_OPCODE) {
		xnvme_cmd_prep_nvm_write_zeroes_args args = {};
		args.nsid = nsid;
		args.slba = offset / lba_nbytes;
		args.nlb = uint16_t(nbytes / lba_nbytes - 1);
		err = xnvme_cmd_prep_nvm_write_zeroes(&ctx->cmd, &args);
		if (!err) {
			err = xnvme_cmd_pass(ctx, nullptr, 0, nullptr, 0);
		}
	} else {
		auto nlb = uint16_t(nbytes / lba_nbytes - 1);
		uint64_t slba = offset / lba_nbytes;
		auto buf = data ? data : q.Slot(slot);
		if (opc == XNVME_SPEC_NVM_WRITE_OPCODE) {
			xnvme_cmd_prep_nvm_write_args args = {};
			args.nsid = nsid;
			args.slba = slba;
			args.nlb = nlb;
			err = xnvme_cmd_prep_nvm_write(&ctx->cmd, &args);
		} else {
			xnvme_cmd_prep_nvm_read_args args = {};
			args.nsid = nsid;
			args.slba = slba;
			args.nlb = nlb;
			err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &args);
		}
		if (!err) {
			err = xnvme_cmd_pass(ctx, buf, nbytes, nullptr, 0);
		}
	}
	if (err) {
		xnvme_queue_put_cmd_ctx(q.queue, ctx);
		q.free_slots.push_back(slot);
		if (q.pending[slot].completion) {
			q.pending[slot].completion->outstanding--;
		}
		t.outstanding--;
		q.stats->in_flight--;
		if (opc == XNVME_SPEC_NVM_READ_OPCODE) {
			q.stats->reads_in_flight--;
		} else if (opc == XNVME_SPEC_NVM_WRITE_OPCODE) {
			q.stats->writes_in_flight--;
		}
		Fail(EIO, "xnvme usfs: submitting a command of %llu bytes at %llu failed: %d", (unsigned long long)nbytes,
		     (unsigned long long)offset, err);
	}
}

static std::atomic<uint64_t> next_drive_id {1};

// Engines start and stop threads, DuckDB with every database it opens, so a thread's queue is released to its drive
// when the thread exits, not when the drive closes; a drive that closes first frees its queues itself. The registry
// tells an exiting thread which of its drives are still open. The registry is never destroyed: a drive held by a
// static object, such as an engine's registry of sessions, closes during static destruction, which may run after
// this file's.
struct DrivesOpen {
	std::mutex lock;
	std::unordered_map<uint64_t, Drive *> map;
};
static DrivesOpen &Drives() {
	static auto drives = new DrivesOpen();
	return *drives;
}

struct ThreadQueues {
	std::unordered_map<uint64_t, Drive::ThreadQueue *> map;
	~ThreadQueues() {
		auto &drives = Drives();
		std::lock_guard<std::mutex> guard(drives.lock);
		for (auto &kv : map) {
			auto d = drives.map.find(kv.first);
			if (d != drives.map.end()) {
				d->second->Release(kv.second);
			}
		}
	}
};
//! Never destroyed, since a thread can exit after the library's static objects are destroyed.
static PerThread<ThreadQueues> &Threads() {
	static auto threads = [] {
		auto made = new PerThread<ThreadQueues>();
		atexit([] { Threads().DeleteMine(); });
		return made;
	}();
	return *threads;
}

Drive::Drive(const std::string &path_p, const Access &access, Member::Stats &stats_p, bool raid)
    : path(path_p), id(next_drive_id++), stats(&stats_p) {
	std::string controller = path;
	uint32_t partition = 0;
	// Only a last component of 'p' and digits names a partition: a device path such as /dev/disk/by-path/pci-... has
	// a '/p' of its own
	auto at = path.rfind("/p");
	if (at != std::string::npos && at + 2 < path.size() && isdigit((unsigned char)path[at + 2])) {
		char *end = nullptr;
		partition = uint32_t(strtoul(path.c_str() + at + 2, &end, 10));
		if (!partition || *end) {
			Fail(EINVAL, "xnvme usfs: '%s' is not a controller or a controller's '/pN'", path.c_str());
		}
		controller = path.substr(0, at);
	}
	struct xnvme_opts opts = {};
	xnvme_opts_set_defaults(&opts);
	opts.rdwr = 1;
	if (access.backend == "upcie") {
		snprintf(opts.be, sizeof(opts.be), "%s", "upcie");
		opts.homi_id = access.homi_id;
	} else {
		// The synchronous interface must match the asynchronous one: NVMe ioctls beside buffered reads and writes
		// would bypass the page cache
		kernel = true;
		snprintf(opts.be, sizeof(opts.be), "%s", "linux");
		bool cmd = access.backend == "io_uring_cmd";
		controller = KernelDevice(controller, cmd);
		snprintf(opts.async, sizeof(opts.async), "%s", cmd ? "io_uring_cmd" : "io_uring");
		snprintf(opts.sync, sizeof(opts.sync), "%s", cmd ? "nvme" : "block");
		snprintf(opts.admin, sizeof(opts.admin), "%s", cmd ? "nvme" : "block");
		opts.direct = access.backend == "io_uring_direct" ? 1 : 0;
		counted = !cmd;
	}
	int open_err = xnvme_dev_open_uri(controller.c_str(), &opts, &dev);
	if (open_err) {
		Fail(-open_err, "xnvme usfs: cannot open member '%s' with the '%s' backend: %s", path.c_str(),
		     access.backend.c_str(), strerror(-open_err));
	}
	auto geo = xnvme_dev_get_geo(dev);
	nsid = xnvme_dev_get_nsid(dev);
	lba_nbytes = geo->lba_nbytes;
	size = geo->tbytes;
	// xNVMe opens a link named as a PCI address through the kernel without reading the geometry of the drive
	if (!lba_nbytes || !size) {
		xnvme_dev_close(dev);
		Fail(ENXIO, "xnvme usfs: cannot open member '%s' with the '%s' backend: xNVMe gives no block size or no size",
		     path.c_str(), access.backend.c_str());
	}
	// A command transfers at most 65536 blocks (nlb is 16 bits, zero-based), the controller's MDTS, and a slot's size
	chunk = std::min<uint64_t>(uint64_t(lba_nbytes) << 16, SLOT_MAX);
	if (geo->mdts_nbytes && geo->mdts_nbytes < chunk) {
		chunk = geo->mdts_nbytes;
	}
	chunk = chunk / lba_nbytes * lba_nbytes;
	if (partition) {
		try {
			OpenPartition(partition, raid);
		} catch (...) {
			// The drive is not in the registry yet, so the thread's exit would not release the queue
			Threads().Get().map.erase(id);
			FreeQueues();
			xnvme_dev_close(dev);
			throw;
		}
	}
	auto &drives = Drives();
	std::lock_guard<std::mutex> guard(drives.lock);
	drives.map[id] = this;
}

void Drive::OpenPartition(uint32_t number, bool raid) {
	// The GPT's header is in block 1 whatever the block size; the UEFI specification gives its layout
	std::vector<uint8_t> header(lba_nbytes);
	Read(header.data(), lba_nbytes, lba_nbytes);
	auto h = header.data();
	uint32_t header_nbytes = Get32(h + 12);
	if (memcmp(h, "EFI PART", 8) || header_nbytes < 92 || header_nbytes > lba_nbytes) {
		Fail(EINVAL, "xnvme usfs: '%s' holds no GPT", path.c_str());
	}
	uint32_t header_crc = Get32(h + 16);
	memset(h + 16, 0, 4);
	if (Crc32(h, header_nbytes) != header_crc) {
		Fail(EINVAL, "xnvme usfs: the GPT header of '%s' is corrupt: checksum mismatch", path.c_str());
	}
	uint64_t entries_lba = Get64(h + 72);
	uint32_t count = Get32(h + 80);
	uint32_t entry_nbytes = Get32(h + 84);
	uint32_t entries_crc = Get32(h + 88);
	if (entry_nbytes < 128 || uint64_t(count) * entry_nbytes > (64ULL << 20)) {
		Fail(EINVAL, "xnvme usfs: the GPT header of '%s' is corrupt: %u entries of %u bytes", path.c_str(), count,
		     entry_nbytes);
	}
	if (number > count) {
		Fail(ENOENT, "xnvme usfs: the GPT of '%s' has %u entries", path.c_str(), count);
	}
	uint64_t array_nbytes = uint64_t(count) * entry_nbytes;
	std::vector<uint8_t> entries((array_nbytes + lba_nbytes - 1) / lba_nbytes * lba_nbytes);
	Read(entries.data(), entries.size(), entries_lba * lba_nbytes);
	if (Crc32(entries.data(), array_nbytes) != entries_crc) {
		Fail(EINVAL, "xnvme usfs: the GPT entries of '%s' are corrupt: checksum mismatch", path.c_str());
	}
	auto e = entries.data() + uint64_t(number - 1) * entry_nbytes;
	if (raid && memcmp(e, RAID_PARTITION_TYPE, sizeof(RAID_PARTITION_TYPE)) &&
	    memcmp(e, PARTITION_TYPE, sizeof(PARTITION_TYPE))) {
		Fail(EINVAL,
		     "xnvme usfs: '%s' is not a Linux RAID or an xnvme usfs partition; its GPT type must be "
		     "a19d880f-05fc-4d3b-a006-743f0f84911e or a04faa88-135a-4457-b8f6-db8bbaf344b8",
		     path.c_str());
	}
	if (!raid && memcmp(e, PARTITION_TYPE, sizeof(PARTITION_TYPE))) {
		Fail(EINVAL,
		     "xnvme usfs: '%s' is not an xnvme usfs partition; its GPT type must be "
		     "a04faa88-135a-4457-b8f6-db8bbaf344b8",
		     path.c_str());
	}
	uint64_t first = Get64(e + 32);
	uint64_t last = Get64(e + 40);
	if (!first || last < first || (last + 1) * lba_nbytes > size) {
		Fail(EINVAL, "xnvme usfs: the GPT entry of '%s' is corrupt: blocks %llu to %llu", path.c_str(),
		     (unsigned long long)first, (unsigned long long)last);
	}
	size = (last - first + 1) * lba_nbytes;
	Narrow(first * lba_nbytes, size);
}

void Drive::Narrow(uint64_t skip, uint64_t nbytes) {
	base += skip;
	size = nbytes;
	std::lock_guard<std::mutex> guard(queues_lock);
	for (auto q : queues) {
		q->base = base;
	}
}

Drive::~Drive() {
	auto &drives = Drives();
	std::lock_guard<std::mutex> guard(drives.lock);
	drives.map.erase(id);
	FreeQueues();
	if (dev) {
		xnvme_dev_close(dev);
	}
}

void Drive::FreeQueues() {
	for (auto q : queues) {
		for (auto t : q->threads) {
			delete t;
		}
		xnvme_queue_term(q->queue);
		q->FreeSlots();
		delete q;
	}
	queues.clear();
}

void Drive::Release(ThreadQueue *t) {
	// A command still in flight would complete into a freed slot, and its request would never complete
	ReapAll(*t);
	auto q = t->hw;
	if (t->outstanding) {
		// The queue failed; should another thread still find these commands completed, no one waits for them
		auto hold = Hold(*q);
		for (auto &p : q->pending) {
			if (p.thread == t) {
				p.thread = nullptr;
			}
		}
	}
	std::lock_guard<std::mutex> guard(queues_lock);
	q->threads.erase(std::find(q->threads.begin(), q->threads.end(), t));
	delete t;
	if (q->threads.empty()) {
		queues.erase(std::find(queues.begin(), queues.end(), q));
		xnvme_queue_term(q->queue);
		q->FreeSlots();
		delete q;
	}
}

std::unique_ptr<Drive::HwQueue> Drive::MakeQueue(int &err) {
	std::unique_ptr<HwQueue> q(new HwQueue());
	q->dev = dev;
	q->counted = counted;
	q->slot_nbytes = chunk;
	q->base = base;
	q->stats = stats;
	err = 0;
	for (uint32_t s = 0; s < QUEUE_SLOTS_FIRST && !err; s++) {
		q->slots[s] = static_cast<uint8_t *>(xnvme_buf_alloc(dev, chunk));
		err = q->slots[s] ? 0 : -ENOMEM;
	}
	if (!err) {
		err = xnvme_queue_init(dev, QUEUE_DEPTH, XNVME_QUEUE_REAP, &q->queue);
	}
	if (err) {
		q->FreeSlots();
		return nullptr;
	}
	// Last in, first out: the slots with memory are taken before those without
	for (uint32_t s = QUEUE_DEPTH; s-- > 0;) {
		q->free_slots.push_back(s);
	}
	return q;
}

Drive::ThreadQueue &Drive::Queue() {
	auto &mine = Threads().Get().map;
	auto it = mine.find(id);
	if (it != mine.end()) {
		return *it->second;
	}
	std::unique_ptr<ThreadQueue> t(new ThreadQueue());
	int err;
	auto made = MakeQueue(err);
	std::lock_guard<std::mutex> guard(queues_lock);
	if (made) {
		t->hw = made.get();
		queues.push_back(made.release());
	} else if (!queues.empty()) {
		t->hw = *std::min_element(queues.begin(), queues.end(), [](const HwQueue *a, const HwQueue *b) {
			return a->threads.size() < b->threads.size();
		});
	} else {
		// A controller with no I/O queue left fails the creation without a status that says so
		Fail(-err,
		     "xnvme usfs: cannot create a queue on '%s': %s, and there is none of this client's to share; the controller, "
		     "or HOMI's limit per client over all its drives, may allow no more: cap the threads of the drive's other "
		     "clients",
		     path.c_str(), strerror(-err));
	}
	t->hw->threads.push_back(t.get());
	mine[id] = t.get();
	return *t.release();
}

void Drive::BeginRead(void *buf, uint64_t nbytes, uint64_t offset, Completion *c) {
	auto &t = Queue();
	auto &q = *t.hw;
	uint64_t start = offset / lba_nbytes * lba_nbytes;
	uint64_t end = AlignUp(offset + nbytes, lba_nbytes);
	auto out = static_cast<uint8_t *>(buf);
	Issue(t, [&](std::unique_lock<std::mutex> &) {
		for (uint64_t at = start; at < end; at += chunk) {
			uint64_t n = std::min(chunk, end - at);
			uint64_t from = std::max(at, offset);
			uint64_t to = std::min(at + n, offset + nbytes);
			auto slot = TakeSlot(q);
			q.pending[slot] = {&q, &t, slot, out + (from - offset), from - at, to - from, c};
			Submit(t, slot, XNVME_SPEC_NVM_READ_OPCODE, nsid, lba_nbytes, at, n);
		}
	});
}

void Drive::BeginWrite(const void *buf, uint64_t nbytes, uint64_t offset, Completion *c) {
	auto &t = Queue();
	auto &q = *t.hw;
	uint64_t start = offset / lba_nbytes * lba_nbytes;
	uint64_t end = AlignUp(offset + nbytes, lba_nbytes);
	bool partial = start != offset || end != offset + nbytes;
	// A write that covers a block only in part holds 'rmw' from reading the block until its own write has completed, so
	// that two such writes never merge into one block at the same time. For that reason it also waits for its commands
	// before returning.
	std::unique_lock<std::mutex> guard(rmw, std::defer_lock);
	if (partial) {
		guard.lock();
	}
	auto in = static_cast<const uint8_t *>(buf);
	Issue(t, [&](std::unique_lock<std::mutex> &hold) {
		for (uint64_t at = start; at < end; at += chunk) {
			uint64_t n = std::min(chunk, end - at);
			uint64_t from = std::max(at, offset);
			uint64_t to = std::min(at + n, offset + nbytes);
			auto slot = TakeSlot(q);
			auto bytes = q.Slot(slot);
			// A block the write covers only in part is first read into the slot, so the write keeps the block's other
			// bytes
			uint64_t head = at;
			uint64_t tail = at + n - lba_nbytes;
			try {
				for (auto block : {head, tail}) {
					if ((block == head && from > at) || (block == tail && to < at + n)) {
						auto scratch = TakeSlot(q);
						q.pending[scratch] = {&q, &t, scratch, bytes + (block - at), 0, lba_nbytes, nullptr};
						Submit(t, scratch, XNVME_SPEC_NVM_READ_OPCODE, nsid, lba_nbytes, block, lba_nbytes);
						hold.unlock();
						Drain(t, WaitClass(lba_nbytes));
						hold.lock();
						if (t.failed) {
							t.failed = false;
							Fail(EIO, "xnvme usfs: reading the block at %llu on '%s' to merge a write failed",
							     (unsigned long long)block, path.c_str());
						}
					}
				}
			} catch (...) {
				if (!hold.owns_lock()) {
					hold.lock();
				}
				q.free_slots.push_back(slot);
				throw;
			}
			memcpy(bytes + (from - at), in + (from - offset), to - from);
			q.pending[slot] = {&q, &t, slot, nullptr, 0, 0, c};
			Submit(t, slot, XNVME_SPEC_NVM_WRITE_OPCODE, nsid, lba_nbytes, at, n);
		}
		if (partial) {
			hold.unlock();
			Drain(t, WaitClass(nbytes));
		}
	});
}

void *Drive::AllocDma(uint64_t nbytes) {
	auto p = xnvme_buf_alloc(dev, nbytes);
	if (!p) {
		Fail(ENOMEM, "xnvme usfs: cannot allocate %llu bytes of DMA memory on '%s'", (unsigned long long)nbytes,
		     path.c_str());
	}
	return p;
}

void Drive::FreeDma(void *p) {
	xnvme_buf_free(dev, p);
}

void Drive::RegisterDmabuf(int fd, void *vaddr, uint32_t kind) {
#ifdef XNVME_USFS_DMABUF
	static_assert(XNVME_USFS_MEM_HOST == XNVME_MEM_KIND_HOST && XNVME_USFS_MEM_DEVICE == XNVME_MEM_KIND_DEVICE);
	struct xnvme_mem_info mem = {};
	// xNVMe registers the whole dma-buf, and the end of a dma-buf is its size
	off_t size = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
	if (size <= 0) {
		Fail(EINVAL, "xnvme usfs: cannot register %d with '%s', it is no dma-buf", fd, path.c_str());
	}
	mem.kind = kind;
	mem.va = uint64_t(uintptr_t(vaddr));
	mem.nbytes = uint64_t(size);
	mem.dmabuf_fd = fd;
	int err = xnvme_buf_register_dmabuf(dev, &mem);
	if (err) {
		Fail(-err, "xnvme usfs: cannot register a dma-buf with '%s': %s", path.c_str(), strerror(-err));
	}
#else
	(void)fd;
	(void)vaddr;
	(void)kind;
	Fail(ENOTSUP, "xnvme usfs: the xNVMe built in does not register dma-bufs");
#endif
}

void Drive::UnregisterDmabuf(void *vaddr) {
#ifdef XNVME_USFS_DMABUF
	int err = xnvme_buf_unregister(dev, vaddr);
	if (err) {
		Fail(-err, "xnvme usfs: cannot unregister a dma-buf from '%s': %s", path.c_str(), strerror(-err));
	}
#else
	(void)vaddr;
	Fail(ENOTSUP, "xnvme usfs: the xNVMe built in does not register dma-bufs");
#endif
}

void Drive::BeginDirect(uint8_t opc, void *dma, uint64_t nbytes, uint64_t offset, Completion *c) {
	if (offset % lba_nbytes || nbytes % lba_nbytes) {
		Fail(EINVAL, "xnvme usfs: a direct transfer of %llu bytes at %llu on '%s' is not whole blocks",
		     (unsigned long long)nbytes, (unsigned long long)offset, path.c_str());
	}
	auto &t = Queue();
	auto &q = *t.hw;
	Issue(t, [&](std::unique_lock<std::mutex> &) {
		for (uint64_t at = 0; at < nbytes; at += chunk) {
			auto slot = TakeSlot(q, false);
			q.pending[slot] = {&q, &t, slot, nullptr, 0, 0, c};
			Submit(t, slot, opc, nsid, lba_nbytes, offset + at, std::min(chunk, nbytes - at),
			       static_cast<uint8_t *>(dma) + at);
		}
	});
}

void Drive::BeginReadDirect(void *dma, uint64_t nbytes, uint64_t offset, Completion *c) {
	BeginDirect(XNVME_SPEC_NVM_READ_OPCODE, dma, nbytes, offset, c);
}

void Drive::BeginWriteDirect(const void *dma, uint64_t nbytes, uint64_t offset, Completion *c) {
	BeginDirect(XNVME_SPEC_NVM_WRITE_OPCODE, const_cast<void *>(dma), nbytes, offset, c);
}

void Drive::BeginFlush(Completion *c) {
	auto &t = Queue();
	auto &q = *t.hw;
	Issue(t, [&](std::unique_lock<std::mutex> &) {
		auto slot = TakeSlot(q, false);
		q.pending[slot] = {&q, &t, slot, nullptr, 0, 0, c};
		Submit(t, slot, XNVME_SPEC_IO_FLUSH_OPCODE, nsid, lba_nbytes, 0, 0);
	});
}

void Drive::Reap() {
	auto &t = Queue();
	if (ReapThread(t) < 0) {
		Fail(EIO, "xnvme usfs: polling a queue on '%s' failed", path.c_str());
	}
}

bool Drive::Finished() {
	auto &t = Queue();
	if (ReapThread(t) < 0) {
		Fail(EIO, "xnvme usfs: polling a queue on '%s' failed", path.c_str());
	}
	if (t.outstanding) {
		return false;
	}
	if (t.failed) {
		t.failed = false;
		Fail(EIO, "xnvme usfs: a command on '%s' failed", path.c_str());
	}
	return true;
}

void Drive::Finish(int cls) {
	PacedWait(
	    cls, [](void *arg) { return static_cast<Drive *>(arg)->Finished(); }, this);
}

void Drive::Zero(uint64_t offset, uint64_t nbytes) {
	auto &t = Queue();
	auto &q = *t.hw;
	// A command clears at most 65536 blocks, nlb being 16 bits and zero-based
	uint64_t most = uint64_t(lba_nbytes) << 16;
	try {
		Issue(t, [&](std::unique_lock<std::mutex> &) {
			for (uint64_t at = offset; at < offset + nbytes; at += most) {
				auto slot = TakeSlot(q, false);
				q.pending[slot] = {&q, &t, slot, nullptr, 0, 0, nullptr};
				Submit(t, slot, XNVME_SPEC_NVM_WRITE_ZEROES_OPCODE, nsid, lba_nbytes, at,
				       std::min(most, offset + nbytes - at));
			}
		});
		Finish();
	} catch (Error &) {
		// The controller may lack Write Zeroes, so the range is written with zeros instead
		std::vector<uint8_t> zeros(chunk, 0);
		for (uint64_t at = offset; at < offset + nbytes; at += chunk) {
			BeginWrite(zeros.data(), std::min(chunk, offset + nbytes - at), at);
		}
		Finish();
	}
}

void Drive::Read(void *buf, uint64_t nbytes, uint64_t offset) {
	BeginRead(buf, nbytes, offset);
	Finish(WaitClass(nbytes));
}

void Drive::Write(const void *buf, uint64_t nbytes, uint64_t offset) {
	BeginWrite(buf, nbytes, offset);
	Finish(WaitClass(nbytes));
}

// md's superblock of format 1.2 lies 4 KiB into each drive of a set; linux/raid/md_p.h gives its layout.
static constexpr uint64_t MD_SUPER_OFFSET = 4096;
#define MD_FIELD(f) offsetof(struct mdp_superblock_1, f)

//! What one drive's md superblock says about the set and the drive's place in it.
struct MdDrive {
	uint8_t set_uuid[16];
	uint32_t level, raid_disks, chunk_sectors, role;
	uint64_t events, data_offset, data_size;
};

//! The checksum md keeps in sb_csum: the sum of the superblock's little-endian 32-bit words, its own field zeroed,
//! folded to 32 bits.
static uint32_t MdChecksum(const uint8_t *sb, uint32_t nbytes) {
	uint64_t sum = 0;
	for (uint32_t at = 0; at + 4 <= nbytes; at += 4) {
		if (at != MD_FIELD(sb_csum)) {
			sum += Get32(sb + at);
		}
	}
	if (nbytes % 4 == 2) {
		sum += uint32_t(sb[nbytes - 2]) | uint32_t(sb[nbytes - 1]) << 8;
	}
	return uint32_t((sum & 0xffffffff) + (sum >> 32));
}

static MdDrive ReadMdSuperblock(Drive &drive) {
	auto where = drive.Path().c_str();
	uint8_t sb[SUPERBLOCK_SIZE];
	if (drive.Size() < MD_SUPER_OFFSET + sizeof(sb)) {
		Fail(EINVAL, "xnvme usfs: '%s' is too small to hold an md superblock", where);
	}
	drive.Read(sb, sizeof(sb), MD_SUPER_OFFSET);
	if (Get32(sb + MD_FIELD(magic)) != MD_SB_MAGIC || Get32(sb + MD_FIELD(major_version)) != 1 ||
	    Get64(sb + MD_FIELD(super_offset)) != MD_SUPER_OFFSET / 512) {
		Fail(EINVAL, "xnvme usfs: '%s' holds no md superblock of format 1.2", where);
	}
	uint32_t max_dev = Get32(sb + MD_FIELD(max_dev));
	uint32_t nbytes = uint32_t(sizeof(struct mdp_superblock_1)) + 2 * max_dev;
	if (max_dev == 0 || nbytes > sizeof(sb)) {
		Fail(EINVAL, "xnvme usfs: the md superblock of '%s' is corrupt: %u devices", where, max_dev);
	}
	if (Get32(sb + MD_FIELD(sb_csum)) != MdChecksum(sb, nbytes)) {
		Fail(EINVAL, "xnvme usfs: the md superblock of '%s' is corrupt: checksum mismatch", where);
	}
	MdDrive md;
	memcpy(md.set_uuid, sb + MD_FIELD(set_uuid), sizeof(md.set_uuid));
	md.level = Get32(sb + MD_FIELD(level));
	md.raid_disks = Get32(sb + MD_FIELD(raid_disks));
	md.chunk_sectors = Get32(sb + MD_FIELD(chunksize));
	md.events = Get64(sb + MD_FIELD(events));
	md.data_offset = Get64(sb + MD_FIELD(data_offset));
	md.data_size = Get64(sb + MD_FIELD(data_size));
	uint32_t features = Get32(sb + MD_FIELD(feature_map));
	uint32_t dev_number = Get32(sb + MD_FIELD(dev_number));
	md.role = dev_number < max_dev ? Get16(sb + MD_FIELD(dev_roles) + 2 * dev_number) : MD_DISK_ROLE_SPARE;
	if (md.level != 0) {
		Fail(ENOTSUP, "xnvme usfs: '%s' belongs to an md set of level %d; only RAID 0 is striped", where, int(md.level));
	}
	// Any feature but RAID 0's layout field changes where data lies, as a reshape in progress does
	if (features & ~uint32_t(MD_FEATURE_RAID0_LAYOUT)) {
		Fail(ENOTSUP, "xnvme usfs: '%s' belongs to an md set with features 0x%x, which xnvme usfs does not map", where,
		     features);
	}
	if (md.role >= md.raid_disks) {
		Fail(EINVAL, "xnvme usfs: '%s' is not an active drive of its md set", where);
	}
	if (md.chunk_sectors == 0 || (uint64_t(md.chunk_sectors) * 512) % drive.BlockSize()) {
		Fail(EINVAL, "xnvme usfs: the md set of '%s' has a chunk of %u sectors, not whole blocks", where,
		     md.chunk_sectors);
	}
	if ((md.data_offset + md.data_size) * 512 > drive.Size() || (md.data_offset * 512) % drive.BlockSize()) {
		Fail(EINVAL, "xnvme usfs: the md superblock of '%s' is corrupt: data at sector %llu, %llu sectors", where,
		     (unsigned long long)md.data_offset, (unsigned long long)md.data_size);
	}
	return md;
}

std::vector<std::string> MemberDrives(const std::string &path) {
	std::vector<std::string> names;
	size_t start = 0;
	while (true) {
		auto plus = path.find('+', start);
		names.push_back(path.substr(start, plus == std::string::npos ? std::string::npos : plus - start));
		if (plus == std::string::npos) {
			return names;
		}
		start = plus + 1;
	}
}

Member::Member(const std::string &path_p, const Access &access) : path(path_p) {
	ValidateAccess(access);
	auto names = MemberDrives(path);
	if (names.size() == 1) {
		drives.push_back(std::unique_ptr<Drive>(new Drive(path, access, stats, false)));
	} else {
		OpenStripe(names, access);
	}
	lba_nbytes = drives[0]->BlockSize();
	chunk = drives[0]->CommandBytes();
	for (auto &d : drives) {
		chunk = std::min(chunk, d->CommandBytes());
	}
	size = drives[0]->Size() * drives.size();
}

void Member::OpenStripe(const std::vector<std::string> &names, const Access &access) {
	std::vector<std::unique_ptr<Drive>> opened;
	std::vector<MdDrive> md;
	for (auto &name : names) {
		if (name.empty() || (access.backend == "upcie" && name.find('/') == 0)) {
			Fail(EINVAL, "xnvme usfs: member '%s' is not drives joined by '+'", path.c_str());
		}
		opened.push_back(std::unique_ptr<Drive>(new Drive(name, access, stats, true)));
		md.push_back(ReadMdSuperblock(*opened.back()));
	}
	auto &first = md[0];
	if (first.raid_disks != names.size()) {
		Fail(EINVAL, "xnvme usfs: member '%s' names %zu drives, its md set has %u", path.c_str(), names.size(),
		     first.raid_disks);
	}
	drives.resize(names.size());
	// md rounds each drive's data down to whole chunks; a set whose drives then differ in size has several zones,
	// each striped over fewer drives, which xnvme usfs does not map
	uint64_t chunk_sectors = first.chunk_sectors;
	uint64_t sectors = first.data_size / chunk_sectors * chunk_sectors;
	uint32_t block = opened[0]->BlockSize();
	for (size_t i = 0; i < names.size(); i++) {
		auto where = names[i].c_str();
		if (memcmp(md[i].set_uuid, first.set_uuid, sizeof(first.set_uuid)) || md[i].raid_disks != first.raid_disks ||
		    md[i].chunk_sectors != first.chunk_sectors) {
			Fail(EINVAL, "xnvme usfs: '%s' and '%s' belong to different md sets", names[0].c_str(), where);
		}
		if (md[i].events != first.events) {
			Fail(EINVAL, "xnvme usfs: the md superblocks of '%s' and '%s' disagree: events %llu and %llu",
			     names[0].c_str(), where, (unsigned long long)first.events, (unsigned long long)md[i].events);
		}
		if (md[i].data_size / chunk_sectors * chunk_sectors != sectors) {
			Fail(ENOTSUP, "xnvme usfs: the drives of md set '%s' differ in size, which xnvme usfs does not stripe",
			     path.c_str());
		}
		if (opened[i]->BlockSize() != block) {
			Fail(EINVAL, "xnvme usfs: the drives of md set '%s' differ in block size", path.c_str());
		}
		if (drives[md[i].role]) {
			Fail(EINVAL, "xnvme usfs: '%s' and '%s' hold the same place in their md set",
			     drives[md[i].role]->Path().c_str(), where);
		}
		opened[i]->Narrow(md[i].data_offset * 512, sectors * 512);
		drives[md[i].role] = std::move(opened[i]);
	}
	stripe = chunk_sectors * 512;
}

Member::~Member() = default;

std::vector<Member::Place> Member::Places() const {
	std::vector<Place> places;
	for (auto &d : drives) {
		places.push_back({d->Path(), d->Base()});
	}
	return places;
}

uint64_t Member::TurnBytes(uint64_t offset) const {
	if (stripe) {
		return stripe * drives.size() - offset % (stripe * drives.size());
	}
	return chunk - offset % lba_nbytes;
}

template <class F>
void Member::Split(uint64_t offset, uint64_t nbytes, F piece) {
	uint64_t done = 0;
	try {
		while (done < nbytes) {
			uint64_t at = offset + done;
			uint64_t c = at / stripe;
			uint64_t within = at % stripe;
			uint64_t n = std::min(nbytes - done, stripe - within);
			piece(*drives[c % drives.size()], c / drives.size() * stripe + within, n, done);
			done += n;
		}
	} catch (...) {
		// The pieces already started on other drives write to the caller's frame, as in Drive's Issue
		for (auto &d : drives) {
			try {
				d->Finish();
			} catch (Error &) {
			}
		}
		throw;
	}
}

void Member::BeginRead(void *buf, uint64_t nbytes, uint64_t offset, Completion *c) {
	if (!stripe) {
		return drives[0]->BeginRead(buf, nbytes, offset, c);
	}
	auto out = static_cast<uint8_t *>(buf);
	Split(offset, nbytes, [&](Drive &d, uint64_t at, uint64_t n, uint64_t done) { d.BeginRead(out + done, n, at, c); });
}

void Member::BeginWrite(const void *buf, uint64_t nbytes, uint64_t offset, Completion *c) {
	if (!stripe) {
		return drives[0]->BeginWrite(buf, nbytes, offset, c);
	}
	auto in = static_cast<const uint8_t *>(buf);
	Split(offset, nbytes, [&](Drive &d, uint64_t at, uint64_t n, uint64_t done) { d.BeginWrite(in + done, n, at, c); });
}

void Member::BeginReadDirect(void *dma, uint64_t nbytes, uint64_t offset, Completion *c) {
	if (!stripe) {
		return drives[0]->BeginReadDirect(dma, nbytes, offset, c);
	}
	auto out = static_cast<uint8_t *>(dma);
	Split(offset, nbytes,
	      [&](Drive &d, uint64_t at, uint64_t n, uint64_t done) { d.BeginReadDirect(out + done, n, at, c); });
}

void Member::BeginWriteDirect(const void *dma, uint64_t nbytes, uint64_t offset, Completion *c) {
	if (!stripe) {
		return drives[0]->BeginWriteDirect(dma, nbytes, offset, c);
	}
	auto in = static_cast<const uint8_t *>(dma);
	Split(offset, nbytes,
	      [&](Drive &d, uint64_t at, uint64_t n, uint64_t done) { d.BeginWriteDirect(in + done, n, at, c); });
}

void Member::BeginFlush(Completion *c) {
	for (auto &d : drives) {
		d->BeginFlush(c);
	}
}

void *Member::AllocDma(uint64_t nbytes) {
	return drives[0]->AllocDma(nbytes);
}

void Member::FreeDma(void *p) {
	drives[0]->FreeDma(p);
}

void Member::RegisterDmabuf(int fd, void *vaddr, uint32_t kind) {
	drives[0]->RegisterDmabuf(fd, vaddr, kind);
}

void Member::UnregisterDmabuf(void *vaddr) {
	drives[0]->UnregisterDmabuf(vaddr);
}

void Member::Reap() {
	for (auto &d : drives) {
		d->Reap();
	}
}

void Member::Finish(int cls) {
	FinishAll({this}, cls);
}

void Member::FinishAll(const std::vector<Member *> &members, int cls) {
	struct Waiting {
		std::vector<Drive *> drives;
		std::exception_ptr failed;
	} waiting;
	for (auto *m : members) {
		for (auto &d : m->drives) {
			waiting.drives.push_back(d.get());
		}
	}
	// A failure is rethrown only after every drive has finished, since commands left in flight write to the caller's
	// buffers
	PacedWait(
	    cls,
	    [](void *arg) {
		    auto &w = *static_cast<Waiting *>(arg);
		    auto finished = [&](Drive *d) {
			    try {
				    return d->Finished();
			    } catch (...) {
				    if (!w.failed) {
					    w.failed = std::current_exception();
				    }
				    return true;
			    }
		    };
		    w.drives.erase(std::remove_if(w.drives.begin(), w.drives.end(), finished), w.drives.end());
		    return w.drives.empty();
	    },
	    &waiting);
	if (waiting.failed) {
		std::rethrow_exception(waiting.failed);
	}
}

void Member::Zero(uint64_t offset, uint64_t nbytes) {
	if (!stripe) {
		return drives[0]->Zero(offset, nbytes);
	}
	// A contiguous range of the set is a contiguous range on each drive
	std::vector<uint64_t> lo(drives.size(), UINT64_MAX), hi(drives.size(), 0);
	Split(offset, nbytes, [&](Drive &d, uint64_t at, uint64_t n, uint64_t) {
		for (size_t i = 0; i < drives.size(); i++) {
			if (drives[i].get() == &d) {
				lo[i] = std::min(lo[i], at);
				hi[i] = std::max(hi[i], at + n);
			}
		}
	});
	for (size_t i = 0; i < drives.size(); i++) {
		if (hi[i]) {
			drives[i]->Zero(lo[i], hi[i] - lo[i]);
		}
	}
}

void Member::Read(void *buf, uint64_t nbytes, uint64_t offset) {
	BeginRead(buf, nbytes, offset);
	Finish(WaitClass(nbytes));
}

void Member::Write(const void *buf, uint64_t nbytes, uint64_t offset) {
	BeginWrite(buf, nbytes, offset);
	Finish(WaitClass(nbytes));
}

void Member::Sync() {
	BeginFlush();
	Finish();
}

static void CheckNames(const std::string &name, const std::vector<std::string> &members) {
	if (name.empty() || name.size() >= MAX_POOL_NAME) {
		Fail(EINVAL, "xnvme usfs: a pool name is 1 to %zu characters", MAX_POOL_NAME - 1);
	}
	for (char c : name) {
		if (!isalnum((unsigned char)c) && c != '_' && c != '-' && c != '.') {
			Fail(EINVAL, "xnvme usfs: pool name '%s' may hold only letters, digits, '_', '-' and '.'", name.c_str());
		}
	}
	if (members.empty()) {
		Fail(EINVAL, "xnvme usfs: no pool members");
	}
	if (members.size() > MAX_MEMBERS) {
		Fail(EINVAL, "xnvme usfs: a pool has at most %zu members", MAX_MEMBERS);
	}
	for (size_t i = 0; i < members.size(); i++) {
		if (members[i].empty() || members[i].size() >= MAX_MEMBER_PATH) {
			Fail(EINVAL, "xnvme usfs: a member is named by 1 to %zu characters", MAX_MEMBER_PATH - 1);
		}
		for (size_t j = 0; j < i; j++) {
			if (members[i] == members[j]) {
				Fail(EINVAL, "xnvme usfs: member '%s' is listed twice", members[i].c_str());
			}
		}
	}
}

static bool HoldsSuperblock(Member &member) {
	uint8_t block[SUPERBLOCK_SIZE];
	if (member.Size() < SUPERBLOCK_SIZE) {
		return false;
	}
	member.Read(block, SUPERBLOCK_SIZE, 0);
	return memcmp(block, MAGIC, sizeof(MAGIC)) == 0;
}

std::unique_ptr<Pool> Pool::Format(const std::string &name, const std::vector<std::string> &members,
                                   const Access &access, uint64_t block_size, bool overwrite) {
	ValidateAccess(access);
	CheckNames(name, members);
	if (block_size < MIN_BLOCK_SIZE || (block_size & (block_size - 1))) {
		Fail(EINVAL, "xnvme usfs: the block size is a power of two of at least %llu bytes",
		     (unsigned long long)MIN_BLOCK_SIZE);
	}
	auto pool = std::unique_ptr<Pool>(new Pool());
	for (auto &m : members) {
		pool->members.push_back(std::unique_ptr<Member>(new Member(m, access)));
	}
	uint64_t smallest = pool->members[0]->Size();
	for (auto &m : pool->members) {
		smallest = std::min(smallest, m->Size());
		if (!overwrite && HoldsSuperblock(*m)) {
			Fail(EEXIST, "xnvme usfs: member '%s' already holds a pool superblock; pass overwrite", m->Path().c_str());
		}
	}

	// A slot has room for an extent for every block of the pool, the most that its files can have, and 1 MiB for the
	// names and sizes.
	auto &sb = pool->superblock;
	uint64_t total_blocks = 0;
	for (auto &m : pool->members) {
		total_blocks += m->Size() / block_size;
	}
	sb.block_size = block_size;
	sb.slot_size = AlignUp(TABLE_NAMES + total_blocks * EXTENT_BYTES, SUPERBLOCK_SIZE);
	sb.data_offset = AlignUp(SUPERBLOCK_SIZE + 2 * sb.slot_size, DATA_ALIGN);
	if (smallest < sb.data_offset + block_size) {
		Fail(EINVAL, "xnvme usfs: a member of %llu bytes holds no block of %llu bytes after its metadata area",
		     (unsigned long long)smallest, (unsigned long long)block_size);
	}

	std::random_device rd;
	sb.pool_name = name;
	sb.members = members;
	for (auto &b : sb.pool_uuid) {
		b = uint8_t(rd());
	}

	// Clear both slots first, so a table left by an earlier pool on the same member cannot be read back.
	std::vector<uint8_t> zero(SUPERBLOCK_SIZE, 0);
	pool->members[0]->Write(zero.data(), zero.size(), SUPERBLOCK_SIZE);
	pool->members[0]->Write(zero.data(), zero.size(), SUPERBLOCK_SIZE + sb.slot_size);
	Table empty;
	empty.generation = 1;
	pool->WriteTable(empty);

	for (size_t i = 0; i < pool->members.size(); i++) {
		sb.member_index = uint32_t(i);
		uint8_t block[SUPERBLOCK_SIZE];
		sb.Encode(block);
		pool->members[i]->Write(block, SUPERBLOCK_SIZE, 0);
		pool->members[i]->Sync();
	}
	sb.member_index = 0;
	return pool;
}

Superblock Pool::Peek(const std::string &member, const Access &access) {
	ValidateAccess(access);
	Member m(member, access);
	std::string where = "member '" + member + "'";
	if (m.Size() < SUPERBLOCK_SIZE) {
		Fail(EINVAL, "xnvme usfs: %s is smaller than a superblock", where.c_str());
	}
	uint8_t block[SUPERBLOCK_SIZE];
	m.Read(block, SUPERBLOCK_SIZE, 0);
	return Superblock::Decode(block, where);
}

std::unique_ptr<Pool> Pool::Open(const std::string &name, const std::vector<std::string> &members,
                                 const Access &access) {
	ValidateAccess(access);
	if (members.empty()) {
		Fail(EINVAL, "xnvme usfs: no pool members");
	}
	auto pool = std::unique_ptr<Pool>(new Pool());
	for (size_t i = 0; i < members.size(); i++) {
		auto member = std::unique_ptr<Member>(new Member(members[i], access));
		std::string where = "member '" + members[i] + "'";
		if (member->Size() < SUPERBLOCK_SIZE) {
			Fail(EINVAL, "xnvme usfs: %s is smaller than a superblock", where.c_str());
		}
		uint8_t block[SUPERBLOCK_SIZE];
		member->Read(block, SUPERBLOCK_SIZE, 0);
		auto sb = Superblock::Decode(block, where);

		if (sb.pool_name != name) {
			Fail(EINVAL, "xnvme usfs: %s belongs to pool '%s', not '%s'", where.c_str(), sb.pool_name.c_str(),
			     name.c_str());
		}
		if (sb.members != members) {
			std::string have, want;
			for (auto &m : sb.members) {
				have += (have.empty() ? "" : ", ") + m;
			}
			for (auto &m : members) {
				want += (want.empty() ? "" : ", ") + m;
			}
			Fail(EINVAL, "xnvme usfs: %s lists members [%s], not [%s]", where.c_str(), have.c_str(), want.c_str());
		}
		if (sb.member_index != i) {
			Fail(EINVAL, "xnvme usfs: %s is member %u of the pool, listed as member %zu", where.c_str(), sb.member_index,
			     i);
		}
		if (i > 0) {
			auto &first = pool->superblock;
			if (memcmp(sb.pool_uuid, first.pool_uuid, sizeof(sb.pool_uuid)) != 0) {
				Fail(EINVAL, "xnvme usfs: %s belongs to another instance of pool '%s'", where.c_str(), name.c_str());
			}
			if (sb.block_size != first.block_size || sb.slot_size != first.slot_size ||
			    sb.data_offset != first.data_offset) {
				Fail(EINVAL, "xnvme usfs: %s has another geometry than member 0", where.c_str());
			}
		} else {
			pool->superblock = sb;
		}
		if (member->Size() < sb.data_offset) {
			Fail(EINVAL, "xnvme usfs: %s is smaller than its metadata area", where.c_str());
		}
		pool->members.push_back(std::move(member));
	}
	pool->superblock.member_index = 0;
	if (pool->superblock.slot_size < TABLE_NAMES + pool->Shape().Blocks() * EXTENT_BYTES) {
		Fail(EINVAL, "xnvme usfs: the table slots of pool '%s' have no room for the extents of all its blocks",
		     name.c_str());
	}
	return pool;
}

uint64_t Pool::BlocksOn(size_t member) const {
	return (members[member]->Size() - superblock.data_offset) / superblock.block_size;
}

Geometry Pool::Shape() const {
	std::vector<uint64_t> blocks;
	for (size_t m = 0; m < members.size(); m++) {
		blocks.push_back(BlocksOn(m));
	}
	return Geometry(blocks);
}

uint64_t Pool::EntryBytes(const std::string &name) {
	// As EncodeTable writes one: the kind, the name after its length, the size, and the number of extents
	return 1 + 4 + name.size() + 8 + 4;
}

uint64_t Pool::EntriesRoom() const {
	return superblock.slot_size - Shape().Blocks() * EXTENT_BYTES - TABLE_HEADER - sizeof(uint32_t);
}

std::vector<MemberInfo> Pool::Members() const {
	std::vector<MemberInfo> info;
	for (size_t i = 0; i < members.size(); i++) {
		info.push_back({members[i]->Path(), members[i]->Size(), BlocksOn(i)});
	}
	return info;
}

Table Pool::ReadTable() {
	Table best;
	bool found = false;
	for (int slot = 0; slot < 2; slot++) {
		uint64_t at = SUPERBLOCK_SIZE + slot * superblock.slot_size;
		std::vector<uint8_t> buf(SUPERBLOCK_SIZE);
		members[0]->Read(buf.data(), buf.size(), at);
		// The slot has room for far more than most tables need
		uint64_t payload = std::min(Get64(buf.data() + TOFF_LEN), superblock.slot_size - TABLE_HEADER);
		buf.resize(AlignUp(TABLE_HEADER + payload, SUPERBLOCK_SIZE));
		members[0]->Read(buf.data(), buf.size(), at);
		Table t;
		bool valid = false;
		try {
			valid = DecodeTable(buf, superblock, t);
		} catch (Error &) {
			valid = false;
		}
		if (valid && (!found || t.generation > best.generation)) {
			best = std::move(t);
			found = true;
		}
	}
	if (!found) {
		Fail(EINVAL, "xnvme usfs: pool '%s' holds no valid extent map table", superblock.pool_name.c_str());
	}
	return best;
}

void Pool::WriteTable(const Table &table) {
	auto buf = EncodeTable(table, superblock);
	uint64_t slot = table.generation % 2;
	members[0]->Write(buf.data(), buf.size(), SUPERBLOCK_SIZE + slot * superblock.slot_size);
	members[0]->Sync();
}

} // namespace xnvme_usfs
