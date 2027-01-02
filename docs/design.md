<!--
SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>

SPDX-License-Identifier: CC-BY-4.0
-->

# xnvme usfs design

This page describes why xnvme usfs is built the way it is. The pages under
Concepts specify the parts in detail: [pools](concepts/pools.md),
[extents](concepts/extents.md), [leases and commits](concepts/leases.md), the
[server and its protocol](concepts/server.md), the [view](concepts/view.md),
[access to the drives](concepts/access.md), [the cache](concepts/cache.md) and
[md RAID 0 members](concepts/md-raid0.md). The last section lists what the
design names and the code does not implement.

## Goals

1. DuckDB's database, write-ahead log and temporary (spill) files are stored
   on raw NVMe through DuckDB's `FileSystem` interface, with no change to
   DuckDB.
2. The drives run at their bandwidth: each thread has a deep asynchronous
   queue on each drive, spill writes are written behind, and threads share
   a queue only when the drive has none left.
3. A pool has several drives from the start. Blocks of 256 KiB are striped across the
   drives, so that bandwidth grows with the number of drives.
4. A block can be read into memory other than host memory. A read can
   transfer a block from a drive to an accelerator's memory peer to peer, so
   that a scan operator on a GPU needs no new storage layer.
5. Correctness comes before speed: the write-ahead log is durable, the layout
   is consistent after a crash, and a test suite runs in CI without NVMe
   hardware.

## Non-goals

The following are not goals: a general-purpose file system, Parquet and CSV
files on the drives (they stay on a regular file system), engines other than
DuckDB and RocksDB, a writable FUSE view, and drives other than NVMe drives.

## Architecture: AiSIO with HOMI

xnvme usfs demonstrates the AiSIO architecture. In AiSIO, several independent
processes share NVMe controllers. One process owns each controller, and every
process submits commands on I/O queues of its own.

xnvme usfs builds against the branch `wip` of safl/xnvme, whose
uPCIe backend has that control plane. `xnvme homi serve BDF --be upcie --homi-id N` owns a
controller: the device, its DMA memory and its admin queue. The HOMI server
serves clients on `/tmp/xnvme-homi-N.sock`. A client opens the same device
with `--be upcie --homi-id N` and gets queues of its own. The open fails with
`ENOENT` when no HOMI server serves the device.

Three kinds of process take part:

| Process | Unit | Role |
|---|---|---|
| HOMI | `xnvme-homi@<id>` (xNVMe) | owns the controllers through vfio and the IOMMU; creates I/O queues for its clients |
| `xnvme usfs serve` | `xnvme-usfs@<pool>` | HOMI client; the only process that changes the pool's metadata: superblock, extent maps, leases; serves the metadata socket and a read-only FUSE view |
| DuckDB or RocksDB with its adapter (the DuckDB extension `xnvme_usfs`, the RocksDB plugin `xnvme_usfs`) | the application | HOMI client for data, with I/O queues of its own per thread; client of the socket of `xnvme usfs serve` for metadata |

### Why not the kernel's file systems

AiSIO can interoperate with a kernel file system. That takes four parts:
HOMI, qublk (a block device for the kernel), XFS, and xal (a library that
resolves files to LBAs, as FIEMAP does).
xnvme usfs takes the other approach. xnvme usfs defines the on-drive layout
itself, and no kernel driver handles its I/O. `xnvme usfs serve` shows the
pool's files through a read-only FUSE mount, which is a view for management
and not an overlay on an existing file system. xnvme usfs needs neither qublk
nor xal.

### Clients are database instances

The clients are DuckDB and RocksDB. The two engines have opposite access
patterns. DuckDB does analytics, with large block reads and bursts of spill
writes. RocksDB is an LSM store, with log appends, many immutable files and
background compaction. Supporting both shows that the design is not fitted to
one engine.

Each engine uses xnvme usfs through its own pluggable file layer, and is not
modified: DuckDB through its file system extension interface, RocksDB through
a `FileSystem` plugin that RocksDB loads by URI. Each instance has its own
files and extents. `xnvme usfs serve` divides a pool between the instances with
leases, and allows one process at a time to have a given file open. RocksDB's
`LOCK` file relies on that rule to lock a database across processes. An
engine that requires `mmap` or the kernel page cache cannot use xnvme usfs.

### The metadata socket

`xnvme usfs serve` listens on a Unix socket, `/run/xnvme-usfs/<pool>.sock`.
Neither engine's file interface has extents, only files and byte offsets;
extents belong to xnvme usfs. The socket carries a small file service that both
adapters use. Its operations are hello, open, close, lease, commit, truncate,
stat, list, mkdir, rmdir, remove, rename, info and modify, and for read leases
index, watch and release.

The adapter runs inside the engine's process. Through `libxnvme-usfs`, the
adapter opens and closes files on the socket, leases blocks (256 KiB
each by default), maps the engine's file offsets to the members
itself, commits a file's size and extent map when the engine syncs the file,
and removes files. Reads and writes of file data do not use the socket.

RocksDB uses more of the service than DuckDB does: renames (for its `CURRENT`
file), directory listings and syncs, a `LOCK` file, and the creation and
removal of many files as compaction runs.

`xnvme usfs serve` writes the table of maps on its own queues. Each write is
copy-on-write to one of two alternating slots, and carries a generation
number.

### The FUSE view

`xnvme usfs serve --view /mnt/aisio/<pool>` mounts the pool read-only and lists
its files: the databases, their write-ahead logs and their spill files. Each
file has the size that `xnvme usfs serve` last received from the file's client,
at a commit, a truncate, an open with truncate or a close.

A read in the view goes through the queues of `xnvme usfs serve`, while DuckDB
does I/O on the same controller. The view opens files for direct I/O, so the
kernel caches no pages of a file that an engine changes.

`xnvme usfs serve` handles the FUSE protocol on `/dev/fuse` itself, with ufuse
(github.com/safl/ufuse, the meson wrap `subprojects/ufuse.wrap` at v0.4.0).
ufuse is a header-only library that depends only on the kernel's
`<linux/fuse.h>`. The descriptor of `/dev/fuse` is one more descriptor in the
poll loop of `xnvme usfs serve`, so a read through the view delays metadata
requests for the duration of the read. One read is at most 128 KiB. Mounting
the view needs `CAP_SYS_ADMIN`.

### Readers outside the engines

A process other than an engine can read the files the engines write. An
example is xal indexing a pool. Such a reader requests an index on the
socket. The index holds every file's size and extents, and where each
member's drives start on their namespaces. The server grants the index under
a read lease. The reader addresses the drives itself through HOMI.

While a read lease is held, `xnvme usfs serve` allocates no block that the
index names to another file. A block that a truncate or a removal frees
stays allocated until every read lease taken at or before that moment is
released, or the connection that holds the lease closes.

A reader sends a watch request for its lease on a connection of its own.
`xnvme usfs serve` answers the watch when a change to names, sizes or extents
makes the index stale. The reader then discards its index and requests a new
one.

Bytes that an engine overwrites in place change under the reader without an
answer to the watch, as they would under a reader of a kernel file system.
The read lease protects blocks, not their contents.

### Failure

When DuckDB exits or crashes, its connection closes. `xnvme usfs serve` then
closes DuckDB's files, and frees the blocks leased past the size it last
received for each file. Files that DuckDB never synced, its spill files among
them, stay in the server's namespace with their blocks until they are
removed or the server stops. The table does not name these files, so a
restarted server does not have them and their blocks are free.

When `xnvme usfs serve` exits or crashes, the table on the drive is
authoritative. A restarted server reads the table, and DuckDB's next open
goes through the restarted server. The restarted server does not have the
blocks leased since the last table write, and may lease them again. The
library therefore fails reads and writes of the files it opened before with
`ENOTCONN` once the server's socket is closed. The library checks this before
each piece of a request, so the commands for the current piece still complete
after the server exits.

### Trust

A queue from HOMI can address the whole namespace. A client is trusted to
write only to the blocks it has leased. Restricting a client to its blocks
would need one namespace per client or support from the IOMMU, and is outside
the design.

## A model for the kernel

xnvme usfs also models what a kernel file system would need to offer for AiSIO
to do I/O on its files directly:

* regions assigned to clients
* extents granted under a lease, which stay in place while the lease is held
* allocation ahead of writes
* maps committed at a sync
* leases that the file system can reclaim or recall

A process gets that information today from FIEMAP, which is advisory, or by
parsing on-disk metadata, as xal does for XFS. XFS's layout leases for pNFS
block layouts are a related mechanism. This design has not been compared with
them.

## Names

"xnvme usfs" names the parts that do not depend on an engine: `xnvme usfs serve`,
the on-drive layout, the socket protocol and the FUSE view. The binding of an
engine is an adapter: the DuckDB extension `xnvme_usfs` and the RocksDB
`FileSystem` plugin `xnvme_usfs`.

"AiSIO" names the architecture that xnvme usfs demonstrates. Once the mapping
from a file's bytes to blocks on the drives is known, any process can do I/O
on those blocks directly, and can inspect the files through an ordinary
mounted view.

## Where xnvme usfs plugs into DuckDB

DuckDB routes the database, the write-ahead log, temporary files and external
files through its `VirtualFileSystem`. `RegisterSubSystem` adds a file system
to the `VirtualFileSystem` (`common/virtual_file_system.cpp`). Requests are
synchronous `pread` and `pwrite` calls on the calling thread
(`common/local_file_system.cpp`). Database blocks are 256 KiB and spill
blocks are 32 to 256 KiB. DuckDB does no read-ahead for spill files. The file
references are to DuckDB v2.0.0.

xnvme usfs registers for the prefix `xnvme-usfs://`. `ATTACH
'xnvme-usfs://pool0/tpch.db'` stores a database on the pool `pool0`, and `SET
temp_directory = 'xnvme-usfs://pool0/tmp'` stores the spill files there.

## Layout

A *pool* is one or more NVMe namespaces, its *members*. Each member starts
with a superblock that names the pool, its members, its layout version (2),
its block size (default 256 KiB) and its geometry. Two table slots follow the
superblock, and the data area follows the slots. The data area is divided
into blocks. Only the slots of member 0 are used. Every member reserves the
space for the slots, so all members have the same data offset.

The *table* holds the pool's namespace and extent maps: every directory, and
every file with its durable size and its extents in file-offset order. An extent is a first logical
block, a first physical block and a number of blocks, with no maximum length.
`xnvme usfs serve` writes the whole table, copy-on-write, to the slot that the
table's generation selects, and flushes the member. The table's header
carries the pool's UUID and a CRC-32. A torn write fails the checksum, and a
table that an earlier pool left on the same drive has another UUID, so
`xnvme usfs serve` reads neither back. On start, `xnvme usfs serve` takes the
valid slot with the higher generation.

### Striping and extents

A pool that striped its files over the drives in the unit in which it allocated
space, and stored the address of each unit, had to choose between bandwidth and
the cost of a sync. The server writes the whole table at every sync. Measured on
two Samsung 980 PRO through HOMI, with one thread:

| Unit | Read 1 MiB, 8 in flight | Write 1 MiB, 8 in flight | 4 KiB write and sync, 1 TB in the pool |
|---|--:|--:|--:|
| 256 KiB | 13.8 GB/s | 9.7 GB/s | 159 ms |
| 4 MiB | 13.8 GB/s | 9.7 GB/s | 8.7 ms |
| 64 MiB | 7.6 GB/s | 5.5 GB/s | 3.8 ms |

xnvme usfs therefore stripes below the files. The pool is one address space,
striped in blocks of 256 KiB, and a file is a list of extents in that space. A
range of any length takes 24 bytes in the table, whatever the number of drives
it is spread over. The address space of a pool with drives of different sizes
ends with a part that only the larger drives have, which has their bandwidth
only.

Files that grow at the same time would otherwise take turns at every block, so
the server reserves the 1 GiB after a growing file for it, or a sixteenth of the
free space when that is less. Other files get reserved blocks when no others are
free, so a reservation never causes `ENOSPC`. The client gets the blocks in
grants of up to 64 MiB, and a grant can cause `ENOSPC`: the server cannot take it
back while the file is open, since the client may be writing to it, and an engine
may keep a file open for as long as it runs. A file that is opened and closed
without a write gets neither.

A reservation is a guess and lasts no longer than the file is open. A program
that knows the size of a file calls `xnvme_usfs_fallocate()`, which allocates
exactly that, in the smallest free area that holds it. RocksDB does this for its
logs and for the output of compactions.

The table is large where the free space is fragmented and files consist of many
short extents. The worst case, an extent for each block, is 92 MB for 1 TB of
data, all of which a sync writes. xnvme usfs does not defragment.
[Extents and striping](concepts/extents.md) specifies the mapping and the
allocation.

### Which files are in the table

xnvme usfs has one kind of file. DuckDB's database, its write-ahead log and its
spill files differ in when DuckDB syncs them, and the syncs alone decide
which files are in the table:

| File | Synced by DuckDB | In the table |
|---|---|---|
| database | at checkpoint | from its first sync, with the size of its last |
| write-ahead log | at every commit | the same |
| spill file | never | never; stays in the server's namespace until removed or the server stops |

A file enters the table at its first commit, or when a rename gives it a new
name. A file leaves the table when it is removed. The size of a file in the
table is the size at its last commit, not at its last write.

A file that was never committed remains after the client that wrote it has
gone, and the next client can read it, as a closed file remains in the
kernel's page cache. The file is lost when `xnvme usfs serve` stops, as a crash
of a kernel loses a file that was never synced.

When a truncate or a removal takes blocks from a file in the table, the
blocks become free only after `xnvme usfs serve` has written a table without
them.

### Zeros past the end of a file

`xnvme usfs serve` leases a block as it is on the drive, holding what an
earlier file wrote there. The bytes of a file below its size that nothing
wrote must read as zeros, and the library zeroes them when they become part
of the file: the gap between the end of a file and a write that starts past
it, the range up to a larger size that a truncate sets, and the part of a
newly leased block that lies below the size, where a truncate made the file
larger than its blocks. The whole logical blocks of such a range are cleared with
the Write Zeroes command where the controller has it. The bytes past the end
of a file are not zeroed, and a truncate that makes a file smaller writes
nothing.

A client can exit after such a lease and before it has zeroed the blocks. The
blocks that a client leases below the size of a file therefore do not count as
part of the file until the client's next commit or close: the table, the index
and the FUSE view omit them, and `xnvme usfs serve` frees them when the client
exits. The data that the client wrote there since its last sync is then lost.

An append, the common case, starts at the end of the file and leaves no gap,
so it costs no zeroing. Zeroing a block when it is leased, as the server
did before, writes each block twice on a drive without Write Zeroes: once
with zeros, and once with the file's data.

A write past the end sets the new size when it is submitted. A read that
races such a write can return what the blocks held before, which may be the
data of an earlier file.

### Appends

An open file keeps the block that holds its end in memory. An append that
starts or ends inside a block, such as a log record, is written from that
copy as whole blocks, without first reading the block from the drive. The copy
holds zeros past the end of the file.

The file writes such an append before the call returns, while holding the
file's lock, so two appends to one block reach the drive in order. The block
and the appends after it are kept in DMA memory of the size of one command,
called the stage. An append is copied once, into the stage, and written from
the stage.

Unless `XNVME_USFS_APPEND_BUFFER` is `0`, a file keeps appends smaller than one
command in the stage and serves reads of them from the stage. The file writes
the staged appends as one command at a sync, a truncate, the file's close, a
write that reaches the block holding the file's end, or when the stage is full.
An append of one command or more is written when it is made. Buffering issues
fewer commands. A process that exits or crashes loses the appends in the stage,
and a failure to write them is reported by the handle's close. The file leases
the blocks for an append before it copies the append into the stage. In a full
pool the append itself therefore fails and changes nothing, and a later sync or
truncate needs no blocks for the stage.

## I/O

Each thread that does I/O gets an xNVMe queue of its own on each drive of
each member, created at the thread's first use of the drive, for as long as the
drive has queues left. Threads with queues of their own do not wait for each
other to submit.

DuckDB's calls stay synchronous. A read or a write of a database file or the
write-ahead log waits on the calling thread, with every command of the request
in flight at once over the members, up to the depth of each queue. Writes to
spill files are written behind: the adapter copies the bytes, submits the write
asynchronously on the calling thread and reaps it later. A read of a spill file
copies the bytes of the writes still in flight over the bytes that the drives
returned.

A request that covers blocks on several members is submitted one command per
member in turn. A member's queue holds 32 commands, and submitting to a full
queue waits. A thread that submitted all that one member has of a large request before
the rest would therefore leave the other members idle for most of the request.

### Threads share queues when a drive has none left

In the kernel, blk-mq maps per-CPU software queues onto the hardware queues
that the controller grants, however many those are, so an application does
not depend on that number. xnvme usfs gives each thread a queue of its own on
each drive while the controller grants them. Controllers differ in how many
I/O queues they grant: a Samsung 9100 PRO grants 15, and RocksDB opens the files
of a database with 16 threads by default. HOMI's server keeps one queue of each
controller for itself, which leaves 14 of the 15 for clients. HOMI also limits the number of queue
pairs of one client over all its controllers.

A thread that cannot create a queue shares the queue of another thread of the
same client, the one that the fewest threads use. Each queue has a lock, which
a thread holds while it submits or polls. Whichever thread finds a command
completed copies a read's bytes to their destination and frees the command's
slot, so a thread that does not poll holds up no other thread on its queue. The
thread that submitted the request finishes it, so the code above the queues does
not change with sharing. A thread takes the lock of a queue that it does not
share too, since another thread may join the queue at any time. On a 9100 PRO, one thread
that keeps 32 reads of 4 KiB in flight reads 2% fewer blocks per second than
without the lock and the hand-over between threads. A spin lock halves that cost
but nearly doubles the CPU time per read where 64 threads, each with 32 reads in
flight, share the 14 queues, so the lock is a mutex.

The queues still limit the number of clients: a client that finds no queue left
for its first thread fails with an error that names the drive. A client with
many threads can take every queue of a drive, so on a drive with few queues,
limit the threads of a client that starts before others. HOMI multiplexing
clients onto fewer hardware queues would remove this limit and is not
implemented.

### Backends

xnvme usfs is designed for xNVMe's uPCIe backend through HOMI. The drives are
bound to vfio-pci and owned by HOMI. DuckDB's threads and `xnvme usfs serve`
submit commands on queues of their own as HOMI clients, and no kernel driver
is in the data path.

The same library also reaches the drives through the kernel's nvme driver,
selected with `Access.backend` or `XNVME_USFS_BACKEND`. The three kernel
backends exist for comparison, and each differs from the previous one in one
respect:

| Backend | How it reaches the drive |
|---|---|
| `io_uring` | reads and writes the namespace's block device through the page cache |
| `io_uring_direct` | reads and writes the block device without the page cache |
| `io_uring_cmd` | passes the NVMe commands that xnvme usfs builds for HOMI through the namespace's character device |

With `io_uring_cmd`, the difference from uPCIe is only which component owns
the queues.

On the kernel backends, xnvme usfs waits for completions as it does on HOMI, by
paced polling of its queues, so the backend is the only difference between
runs. The reads and writes of `io_uring` cannot express Write Zeroes, so
xnvme usfs writes zeros instead, and a sync is an `fsync` of the device.

md sets remain usable on the kernel backends. mdadm creates and inspects a
set on the block devices, and xnvme usfs maps the set through the character
devices. The kernel's array must not be assembled for writing at the same
time.

### Waiting for completions

`Wait` polls without interrupts, and paces the polling. A thread keeps a
moving average of how long its waits took, per class of request size. A
request that is not done at the first poll sleeps for half of the average of
its class before the thread polls again, as the kernel's hybrid polling
sleeps before it polls. A thread that reads therefore does not occupy its
core for the whole wait on the drive. Flushes, and the writes of a stage,
wait the same way with averages of their own. For a class whose waits take
250 microseconds or more at the 10th percentile, mostly flushes, the thread
sleeps instead for that percentile less the time it takes to wake, when that
is longer. A flush varies little in duration, so the thread then polls for a
small part of it. `XNVME_USFS_POLL_MODE=spin` makes
every wait poll without sleeping, which uses more CPU time per request.

Polling on the kernel backends does not use what the kernel offers there. The
kernel handles the drive's interrupt and can wake a waiting thread, through
an eventfd on the ring or through io_uring's own wait for completions.

## Partitions, mkfs and mount

A pool member is a controller that HOMI owns, such as `0000:84:00.0`, or one
partition of the controller's GPT, such as `0000:84:00.0/p2`. xnvme usfs
follows the conventions of Linux file systems. The drive is partitioned with
`sgdisk`, `fdisk` or `parted` while the kernel's nvme driver has the drive.
The xnvme usfs partition has the type `a04faa88-135a-4457-b8f6-db8bbaf344b8`,
and `lsblk` shows it beside the other partitions.

Once HOMI owns the controller, xnvme usfs reads the GPT itself and checks both
of the GPT's checksums. xnvme usfs fails with an error for a partition of any
other type, so a mistyped partition number does not format a partition that
holds another file system. xnvme usfs adds the partition's start to the LBA of
every command.

`mkfs.xnvme-usfs` and `mount.xnvme-usfs` are the program `xnvme-usfs` installed
under the names that `mkfs(8)` and `mount(8)` look for. Under those names the
program takes the command lines that `mkfs(8)` and `mount(8)` pass:

```
mkfs.xnvme-usfs -L pool 0000:84:00.0/p2
mount.xnvme-usfs 0000:84:00.0/p2 /mnt/pool       # or: mount -t xnvme-usfs ...
umount /mnt/pool
```

`mount.xnvme-usfs` reads the pool's name and its other members from the
superblock of the member it is given. It starts a server for the pool with
the read-only view at the mount point, and returns once the view is mounted.
The server logs to `/run/xnvme-usfs/POOL.log` and stops when the view is
unmounted.

xnvme usfs does not change the other partitions of the drive. The kernel cannot
reach them while HOMI owns the controller, so the controller cannot be the
one that holds the system's root file system. The same applies to any device
that HOMI serves, local or behind NVMe/TCP or NVMe/RDMA: xnvme usfs opens the
device it is given.

## Stripe sets

A member may also be an md RAID 0 set. The member is named by the set's
drives joined by `+`, as in `0000:82:00.0+0000:83:00.0`. Each drive is a
controller or a partition of the type Linux RAID. The set is created and
inspected with the kernel's tools while the kernel's nvme driver has the
drives, and is given to HOMI once mdadm has stopped the set:

```
mdadm --create /dev/md0 --level=0 --raid-devices=2 /dev/nvme0n1 /dev/nvme1n1
mdadm --stop /dev/md0
mkfs.xnvme-usfs -L pool 0000:82:00.0+0000:83:00.0
```

xnvme usfs reads md's superblock, format 1.2, from each drive. It checks the
superblock's checksum and that all drives belong to one set, and orders the
drives by their roles. It maps chunk c of the array to chunk c / N of drive
c % N, as the kernel's md driver does. Each thread has a queue of its own on
each drive, so a request that spans chunks has commands in flight on every
drive it covers at once.

xnvme usfs fails with an error for a set that it cannot map exactly as md does:
another RAID level, a reshape in progress, drives that differ in size after
rounding to whole chunks, and any other md feature. With HOMI stopped, the
kernel assembles the set again and reads the pool's bytes where xnvme usfs
wrote them.

The pool stripes blocks over its members, each of which may be a stripe set, so
a file is spread over all drives of all sets. An accelerator that is to read
only from the drives under its PCIe switch needs a pool of those drives.

The kernel does not offer the composite mapping in one place. On XFS over md,
FIEMAP returns offsets in the array. Turning the offsets into drives and
blocks also needs md's geometry, and both XFS and md may move blocks.

## Small appends and the page cache

Without the server's cache, xnvme usfs does direct I/O: every read and every
write goes to the drive, except the appends that the append buffer holds. An
engine on a kernel file
system uses the page cache by default, and the page cache hides the drive's
latency from the engine. An engine that relies on the page cache does not cache
that data itself. On xnvme usfs the file layer buffers appends by default, and
`XNVME_USFS_APPEND_BUFFER=0` turns the buffering off.

The engines append to their logs in records that can be much smaller than a
block. A kernel file system copies such an append into its page cache and
returns. The drive receives the data at the next sync or when the kernel
writes it back. xnvme usfs has no page cache, so each append is a write to the
drive: whole blocks from the block kept in memory, but still one command and
its completion. A kernel file system also serves reads from the page cache.
When a database fits in the host's memory, those reads need no command, while
every read on xnvme usfs that the engine's own cache does not serve is a command
to the drive.

Small appends also amplify writes. Without the block kept in memory, an
append of a record smaller than a block is a read-modify-write: one block
read and one block written for the record. The block kept in memory removes
the read but not the rewrite. Each record rewrites the whole 4 KiB block that
holds it, so a block is written once per record until it is full. Buffering
until a sync writes each block once.

For writes, xnvme usfs offers the one part of a page cache that a log needs.
By default, a file keeps its appends in memory and writes them at a sync, a
truncate, the file's close, a write that reaches the block holding the file's
end, or once they fill one command. Reads of the buffered appends are served
from memory. Writes below the block holding the file's end go to the drive
directly. An append of one command or more is written when it is made. The
buffer has the size of one command, so that writing the buffer out is a single
write.

The append buffer keeps the engine's durability at a sync, as the page cache
does. It differs from the page cache in one respect: a process that exits or
crashes loses what it buffered, where the kernel would still write the pages
back. The buffer is on by default, because an engine on a kernel file system
gets the same deferral of its appends from the page cache. An engine that must
not lose an append when its process crashes syncs it, or runs with
`XNVME_USFS_APPEND_BUFFER=0`. The append buffer caches nothing for reads. An
engine's own cache, RocksDB's block cache or DuckDB's buffer pool, serves
those, and the server's cache where it has one.

## The cache

For reads, `xnvme usfs serve --cache-size` offers the part of a page cache that
an engine needs where its own cache does not hold the data. The io_uring
backend reads through the block device's page cache; on HOMI and io_uring_cmd
nothing else caches, so a read that misses the engine's cache is a command to
the drive where a kernel file system would serve it from memory. The cache
is off by default and sized by the server, so that the memory an engine runs
with does not change unless the pool's operator asks for it.

The cache is shared by every client of the server, not kept per process. The
data of a file survives the process that read it, as the page cache's does, so
the next process that opens the file finds it cached, and all clients share
one budget of memory. A page is keyed by its place on the member rather than
by a file, so the cache needs no invalidation when the server frees a block
and leases it to another file: every write removes what it overwrites, and a
page always holds what the drive holds. [The cache](concepts/cache.md)
specifies the cache, its tokens and its locks.

The cache is memory every client maps, so a client that dies can leave it
halfway through a change. Each shard of the cache has a robust mutex, and the
next process to lock the shard of a dead holder empties that shard. The server
allocates the cache's memory when it starts, so a client's memory limit does
not count it and a client cannot fail for want of it. A read of a page the
cache misses costs one copy more than a direct read, from the read's buffer
into the cache; a hit is one copy and no command.

A read of more than `--cache-fill-max` bytes does not fill the cache. Without
the limit, a scan by an engine with a cache of its own, such as DuckDB's reads
of 256 KiB blocks, copies every block into the cache and evicts pages that
smaller reads use again.

`uncached` in `struct xnvme_usfs_open_opts` bypasses the cache per handle, as
`O_DIRECT` bypasses the page cache. An engine with a cache of its own, such as
DuckDB's buffer pool, holds each page twice with the server's cache on, and an
engine asks for direct I/O to avoid that.

## Memory and peer-to-peer

The C API has three calls for memory other than the caller's.
`xnvme_usfs_dma_alloc()` returns DMA memory from HOMI's heap.
`xnvme_usfs_register_dmabuf()` registers memory given as a dma-buf, which holds
another device's memory or system memory, and the caller says which.
`xnvme_usfs_submit_direct()` reads whole blocks of a file into memory from
either call without the CPU accessing the bytes. Every other read and
write goes through the DMA buffers of the thread's queue and the caller's
host memory. DuckDB's own calls always use host buffers.

An accelerator's buffer comes from the accelerator's driver as a dma-buf of
device memory in the card's BAR. The card stays in the iommufd context of the
driver's device server. The client passes the dma-buf to HOMI. HOMI maps the
dma-buf with `IOMMU_IOAS_MAP_FILE` into the one IOAS that its controllers
share, so a drive's DMA to the buffer's IOVA reaches the device memory. HOMI
removes the mapping when the client unregisters the dma-buf or exits. The
client must unregister before the driver frees the buffer, since the driver
cannot revoke a dma-buf it has exported.

`xnvme_usfs_register_dmabuf()` returns `-ENOTSUP` when xnvme usfs was built with
an xNVMe that does not register dma-bufs. The commit of xNVMe that xnvme usfs
builds against registers them, with `xnvme_buf_register_dmabuf()`.

## The library and the programs

The library under `lib/` does not depend on an engine and has everything an
adapter needs: a session with the `xnvme usfs serve` of a pool, the members
that the session opened, and files that are shared by every handle a process
has on one name.

The interface is asynchronous at its core. `File::Submit` starts a request, a
read or a write of a range of a file. `File::Submit` splits the range where it
continues on another member and starts every piece on the queue of its member, so a range that
spans members has commands in flight on all of them, and then returns. The
thread that submitted the request reaps it with `Poll`, which does not wait, or
with `Wait`. The library has no background thread for I/O. Every submission and
every poll takes the lock of its queue. `File::Read` and `File::Write` are
`Submit` followed by `Wait`. `libxnvme_usfs.h` offers the same interface to C,
as POSIX-like calls that return a negative errno.

A member is driven with NVM read, write and flush commands in whole blocks. A
write that covers a block in part reads the block, merges the bytes and
writes the block back. A thread's queue on a drive is created at first use
and terminated when the thread exits. A queue holds 32 commands of at most
256 KiB, each with a buffer of DMA memory, so a request larger than one
command has all of its commands in flight at once.

`xnvme usfs` is the program `xnvme-usfs`, which the meson project at the top of
the repository builds. `xnvme usfs mkfs --pool NAME --member MEMBER...
--homi-id N` formats a pool. `xnvme usfs serve` serves the pool on
`/run/xnvme-usfs/NAME.sock`, or on the path that `--socket` names. `xnvme usfs
info` prints the pool's superblock and table.

`xnvme usfs serve` and `xnvme usfs mkfs` lock each drive of each member through a
file named for the drive under `/run/lock`, so two processes cannot format or
serve one controller at the same time. `xnvme usfs serve` handles one request
at a time, table writes included. It exits when a table write fails for a
reason other than a full table slot, since its memory and the drive then
disagree and the drive is authoritative.

`xnvme-usfs-bench` drives the library as the engines do, synchronously or with
a chosen number of requests in flight. With `--verify`, it writes each
sector's own file offset into the sector and checks the offset on reads.

### Tracing

With `XNVME_USFS_TRACE` naming a file, the library appends one line to the file
for every operation an engine requests, through either adapter: open, read,
write, an asynchronous read or write submitted, sync, truncate, size, close,
stat, list, mkdir, rmdir, remove and rename, and the lease, commit and modify
requests that those operations cause on the socket. A line holds the time,
the process and thread, the operation, the name, an offset or size, and the
number of bytes.

## The adapters

[Adapters](adapters/index.md) describes both adapters with their code. This
section gives the design decisions.

### DuckDB

The extension finds the socket through the setting `xnvme_usfs_socket_dir`,
which defaults to `XNVME_USFS_SOCKET_DIR` and then to `/run/xnvme-usfs`. The
extension opens the members that `xnvme usfs serve` names, through uPCIe by
default. A member is a controller named by its PCI address and owned by
`xnvme homi serve`. Every process that uses the pool, `xnvme usfs serve`,
`xnvme usfs mkfs` and each DuckDB, opens the controller as a client of that
HOMI server, with `--homi-id` or the setting `xnvme_usfs_homi_id` (default
`XNVME_USFS_HOMI_ID`).

DuckDB's storage layer opens files at points where the settings are not
available, so the extension keeps one session per pool per process and reuses
it. The table function `xnvme_usfs_pool_info(name)` reports a pool's members,
extents and generation.

### RocksDB

The RocksDB plugin, in `adapters/rocksdb`, implements RocksDB's `FileSystem`
on the same library. RocksDB selects it by URI as `xnvme-usfs://<pool>`
(`db_bench --fs_uri=xnvme-usfs://pool0`), and RocksDB's paths name files in the
pool.

The plugin is built into RocksDB, which is pinned at v11.8.0 in
`adapters/third_party/rocksdb`. `make rocksdb` links the directory into
RocksDB's source tree as `plugin/xnvme_usfs`. The plugin's `CMakeLists.txt`
names the source, the include path and the libraries that pkg-config gives
for `libxnvme-usfs`, and its `xnvme_usfs.mk` names the registration function.

`MultiRead` has every read of a batch in flight at once. `ReadAsync` and
`Poll` pass the library's requests to RocksDB. A directory's `Fsync` does
nothing, since a file's commit, a rename and a removal each reach the drive
before they return. `LockFile` keeps the lock file open, which `xnvme usfs
serve` allows one client to do at a time, and fails a second lock within the
process, as RocksDB's POSIX file system does.

A pool cannot be mapped into memory. RocksDB opens a file with
`use_mmap_reads` only after it has finished writing the file, and its
PlainTable format needs such files. The plugin reads such a file into memory
when it is opened and serves reads from that copy.

## Testing and CI

CI needs no NVMe hardware. A QEMU guest on GitHub's runners has emulated NVMe
controllers, bound to vfio-pci and owned by HOMI, and the extension, the
layout and the I/O path all run on them.

The cijoe workflow `xnvme-usfs-guest`, which CI runs after the build, boots a
QEMU guest with an IOMMU and emulated NVMe controllers bound to vfio-pci,
and starts `xnvme homi serve` on them. It then runs each suite as a step, on
a pool of both controllers:

* DuckDB's sqllogictests with the database and `temp_directory` on xnvme usfs,
  beside `xnvme usfs serve`. One of them runs TPC-H at scale factor 1 against
  DuckDB's reference answers, with a `memory_limit` small enough that DuckDB
  spills.
* DuckDB's storage tests
* the test of the writes behind
* the test of the C interface
* the tests of `xnvme usfs serve`, which start and kill it, and of the FUSE view
* `xnvme-usfs-bench` with `--verify`, as a correctness check
* RocksDB's file system conformance tests, its basic database tests and
  `db_bench`, with `TEST_FS_URI=xnvme-usfs://ci`
* a DuckDB and a RocksDB instance on one pool at the same time
* a DuckDB instance with a database on each of two pools
* a controller with fewer I/O queues than the test has threads
* the trace: the step `test_trace` traces DuckDB through TPC-H at scale
  factor 1 and RocksDB through `db_bench`, and prints for each engine the
  operations it used, how many times, and the sizes of its reads and writes

The workflow then binds the controllers to the kernel's nvme driver and runs
the test of the writes behind, the benchmark, the test of the C interface,
RocksDB's tests and the two engines on one pool again, through each kernel
backend, and the tests of the server through `io_uring_direct`. The same
targets run on any host with `XNVME_USFS_MEMBER` and `XNVME_USFS_HOMI_ID` set.
They overwrite the controllers.

The guest suites also run without GitHub.
`cijoe/workflows/xnvme-usfs-build.yaml` with `configs/local.toml` builds the
tree: the step `xnvme_usfs_build` copies the checkouts of xNVMe and of this
repository to the machine it targets and builds xNVMe, xnvme usfs, the
extension, `xnvme-usfs-bench` and a Release `db_bench` there.
`xnvme-usfs-guest.yaml` then runs every suite in the QEMU guest as CI does. The
guest needs KVM, which under WSL2 needs nested virtualization.

The suites of the file system itself are `cijoe/tests/test_fs.py`. They cover
a member's I/O, the C interface, the command line, the FUSE view, partitions,
md sets, and a crash test that kills a writer, and in some rounds the server,
at random points while records are synced. `cijoe/tests/test_fs.py` needs
four controllers and root in the guest. No workflow and no CI job runs it. CI
runs the test programs that need a server of their own, and a short test of the
FUSE view, through `adapters/test/server.sh`.

## Build

The DuckDB extension is built with DuckDB's extension template and CI tools,
against a pinned DuckDB release, with xNVMe and its uPCIe backend as a
dependency. Building DuckDB takes long. CI builds it, and the cijoe workflow
`xnvme-usfs-build` builds it on a host of the user's choice.

The pins are git submodules under `adapters`: `duckdb` at v2.0.0,
`extension-ci-tools` on its branch `v2.0-cyanoptera`, and
`third_party/rocksdb`. The adapters find `libxnvme-usfs` with pkg-config, as
the meson project at the top of the repository installs it into the prefix of
an xNVMe with uPCIe and HOMI. When `cmake -S adapters` is run on its own, not
from DuckDB's build, it builds only the target that needs no DuckDB,
`xnvme-usfs-bench`.

## What is not implemented

The design names the following, and the code does not have them:

* read-ahead for scans, larger stripe-aligned spill writes, and asynchronous
  checkpoint writes
* filling the cache with a write's data, so that a read after a write reads
  from the cache
* a wait mode that sleeps until the kernel wakes the thread on the kernel
  backends, which would be selected like `XNVME_USFS_POLL_MODE` and not by
  backend
* queues multiplexed by HOMI
* a scan process on an accelerator as a further HOMI client on the same
  controllers. `xnvme_usfs_register_dmabuf()` and `xnvme_usfs_submit_direct()`
  are the interface such a process would use; this repository has no such
  process.
* a topology table that pairs each accelerator with the drives under its PCIe
  switch or root port, so that an accelerator reads from a pool of those
  drives
* an xnvme usfs backend in xal. The requests it would use, index, watch and
  release, are in the server and in `Client` of `lib/protocol.hpp`. The C
  interface does not offer them. xal's reads would also have to go through the
  striping of xnvme usfs.
* restricting a client to the blocks it has leased
* a writable view
