<!--
SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>

SPDX-License-Identifier: CC-BY-4.0
-->

# Leases and commits

`xnvme usfs serve` keeps the pool's metadata in memory and is the only process
that changes the metadata. A client keeps a copy of the map of each file it
has open. The client extends the map by leasing blocks from the server, and
makes the file's size and map durable by committing them. The server writes
the committed state to member 0 as the pool's table.

## Opening a file

A client opens a file with the request `OPEN`, which names the file and
carries the flags create, truncate and exclusive. The server answers with a
handle, the file's size as the server knows it, and the file's map. `OPEN`
fails with `ENOENT` for a file that does not exist unless the create flag is
given, with `EEXIST` for a file that exists when both create and exclusive are
given, and with `EISDIR` for a directory.

The connection that opens a file is the file's owner until the connection
closes its last handle on the file. While a file has an owner, an `OPEN`,
`REMOVE` or `RENAME` of the file from any other connection fails with `EBUSY`,
and so does an `RMDIR` of a directory that contains the file. One file is
therefore read and written by one client process at a time.

Within a process, `libxnvme-usfs` keeps one open file for each name, and every
`xnvme_usfs_open()` of that name returns a handle to that open file. The server
sees one handle, and the handles in the process share one size and one map. An
`xnvme_usfs_open()` of a name that the process has open fails with `EEXIST` when
its options set `create` and `exclusive`, and truncates the shared file when
they set `truncate`.

## Leasing blocks

A write that ends past the last extent of the file sends the request `LEASE`
with the number of missing blocks, and adds the ranges in the answer to its copy
of the extents. The server allocates the blocks as
[Extents and striping](extents.md) describes, up to 64 MiB more than asked for
when the file grows, and adds them to its own copy. The blocks still hold the data of an
earlier file; the library clears the parts of them that become part of the file
without being written. The blocks belong to
the file until a truncate, a close or a removal removes them. A lease does not
expire.

`xnvme_usfs_fallocate()` sends the request `ALLOCATE` with a number of bytes. The
server gives the file the blocks that it lacks for that many bytes, and no more,
or fails with `ENOSPC`. A close does not remove these blocks; a truncate to any
size and a removal do. The client clears those that lie below the size of the
file, as for a `LEASE`.

Blocks leased below the size of the file, into a hole, are unsettled until the
client's next commit, or the close of its last handle on the file, because the
client may exit before it has cleared them. The table, the index and the view
omit the first unsettled block of a file and those after it.

The server does not check what a client writes. Nothing prevents a client from
writing to other blocks; a correct client writes only to the blocks of the
files it has open.

## The three sizes of a file

A file has three sizes:

* The size in the process that has the file open. `xnvme_usfs_size()` returns
  this size, which includes the appends buffered in memory.
* The size that the server last received, in the file's last `COMMIT`,
  `TRUNCATE` or `CLOSE`. The creation of a file and an `OPEN` with the
  truncate flag set this size to 0. Other processes see this size through
  `xnvme_usfs_stat()`, `xnvme_usfs_list()`, the index and the view.
* The durable size, which the table stores. A `COMMIT` sets the durable size,
  and a `TRUNCATE` to a smaller size reduces it.

`xnvme_usfs_stat()` and `xnvme_usfs_list()` return the first size for a file that
the calling process has open, and the second size for any other file.

## The version of a file

The server keeps a version for each file, which `STAT` returns and
`xnvme_usfs_stat()` passes on. The version tells a client that keeps data from
a file whether the file's contents may have changed since.

The server does not see a write, so the client reports it. Before the first
write after it opened the file, the client sends `MODIFY`, and the server
gives the file a new version. The client sends no further `MODIFY` until its
own process has read the version with `xnvme_usfs_stat()`; the next write then
sends one. A write in flight during that `xnvme_usfs_stat()` can land after a
read that follows it, so the next `xnvme_usfs_stat()` sends `MODIFY` first.
When `OPEN` creates or truncates the file, the server gives it a new version
itself, and the client's first write sends no `MODIFY`.

`TRUNCATE` also gives a new version. When the last handle closes on a file that
was created, truncated or modified through it, or the owner's connection ends,
the server gives the file one more version, because another client may have
read the version while the owner was still writing. A file has one owner at a
time, so these versions cover every write through `libxnvme-usfs`.

The versions are consecutive numbers from a random number that the server
draws when it starts. The table does not store them: after a restart of the
server every file has a new version.

A write fails when its `MODIFY` fails, as it does once the connection to the
server is lost.

## Sync and commit

`xnvme_usfs_fsync()` first writes the appends that the file buffers in memory.
When the file has changed since its last sync, `xnvme_usfs_fsync()` then sends
the NVMe Flush command to every drive of every member of the pool and waits
for the flushes to complete. `xnvme_usfs_fsync()` sends `COMMIT` with the file's
size only after that, so the data is on the drives before the server writes a
table that refers to the data.

The server handles `COMMIT` by setting the file's size and durable size to the
committed size. When the file has a name, the server also marks the file as a
file in the table and writes the table. For a file that was removed while
open, the server only sets the sizes. A file enters the table at its first
commit, or when it is renamed.

## The table

The table holds the pool's namespace and the files' maps as of one commit. The
table contains every directory made with `MKDIR`, and every file in the table
with its durable size and the extents of the blocks that this size needs,
without the unsettled ones. The extents also have the blocks past that size that
an `ALLOCATE` gave the file. Other blocks leased past the durable size are not in
the table, so they are free after a crash.
The server writes the whole table at every change that it commits. The server
writes the table of generation `g` to table slot `g % 2` of member 0, flushes
member 0, and only then records `g` as the generation written. The other slot
still holds the previous table.

A table slot starts with a header of 64 bytes, little-endian:

| Offset | Size | Field |
|--|--|--|
| 0 | 8 | The magic, `XNVMEMAP` |
| 8 | 4 | The layout version, 3 |
| 12 | 4 | The CRC-32 of the header, with this field zero, and of the payload |
| 16 | 16 | The pool's UUID |
| 32 | 8 | The generation |
| 40 | 8 | The length of the payload in bytes |

The payload follows the header. The payload is a 32-bit count of entries, and
then for each entry its kind (8 bits, 1 for a file and 2 for a directory), its
name (a 32-bit length and the bytes), its size (64 bits) and its extents (a
32-bit count, then the logical block, the physical block and the number of
blocks of each, 64 bits each). The server writes the slot in units of 4 KiB. A
slot has room for an extent for every block of the pool, so only names can fill
it. A request that adds a name for which the slot has no room fails with
`ENOSPC`.

When the server starts, it reads both slots. A slot is valid when its magic,
version, UUID and checksum are valid, and the server uses the valid slot with
the higher generation. A crash during a table write leaves a table whose
checksum fails, so the server uses the other slot. The start fails with
`EINVAL` when neither slot is valid. When a table write fails with an error
other than `ENOSPC`, the server exits with status 2, because the metadata in
its memory and the table on the drive then differ in what is committed.

The following requests write the table: a `COMMIT` of a file that has a name,
an `MKDIR` of a name not made with `MKDIR` before, an `RMDIR`, a `REMOVE` of a
file in the table, and a `RENAME` to another name. A `LEASE` or an `ALLOCATE`
writes the table when too few blocks are free and the table still names blocks
that a truncate has removed. `TRUNCATE` and `CLOSE` do not write the table, and
the server does not write the table when it stops.

## Truncate

`xnvme_usfs_ftruncate()` first writes the appends that the file buffers in
memory. When the new size is larger than the old size,
`xnvme_usfs_ftruncate()` gives back the blocks past the old size and writes
zeros from the old size to the end of the block that holds it. When the new size is smaller, it writes
nothing: a later write past the new end writes zeros between the end and the
range written. `xnvme_usfs_ftruncate()` then sends `TRUNCATE` and removes the
blocks past the new size from the client's map.

The server removes the same blocks from its copy of the map, sets the size,
and reduces the durable size to the new size when the durable size is larger.
The table on the drive keeps the old size and the old extents until the next
table write.

## Freeing blocks

When the server removes a block from a file, the table on the drive may still
contain the block. The server keeps the block allocated until it has written a
table that does not contain it. A block that the table on the drive does not
contain is free immediately, unless a read lease delays the release; [Read leases](#read-leases) describes
that case.

## Close

When a process closes its last handle on a file, `libxnvme-usfs` writes the
appends that the file buffers in memory and sends `CLOSE` with the file's
size. The server stores the size. When the connection has no handle left on
the file, the server removes the blocks past that size from the file,
except those that an `ALLOCATE` gave it,
and the file has no owner. A close does not commit: the durable size and the
table remain as the last commit left them.

## When a connection ends

When a connection ends, the server closes each handle of the connection as
`CLOSE` does, with the size that the server last received. A file whose client
exits without closing it therefore keeps the size of its creation or of its
last commit, truncate or close, and the server removes the blocks past that
size and the unsettled blocks from the file.

A file that was never committed remains in the server's namespace after its
client's connection ends, with the size that the server last received, and
another client can open and read the file. The file is not in the table, so
the file is lost when the server stops or crashes.

## Removal and rename

`REMOVE` removes the file's name from the namespace and writes the table when
the file was in the table. The server frees the file's blocks when no handle
is open on the file. A handle that a process still has on the removed file
remains usable.

`RENAME` gives a file a new name. When another file has the new name, the
server removes that file as `REMOVE` does, and the rename fails with `EBUSY`
when another connection has that file open. The server marks the renamed file
as a file in the table, with its durable size, and writes the table. A rename
of a directory fails with `ENOTSUP`.

## Directories and names

A directory exists when `MKDIR` made it, or when the pool has a file or a
directory whose name starts with the directory's name followed by `/`. A
client can therefore create the file `a/b` without an `MKDIR` of `a`. Only
directories made with `MKDIR` are in the table. `RMDIR` removes a directory
and every file and directory below it, and fails with `EBUSY` when another
connection has one of those files open.

A name in the pool is 1 to 255 bytes and consists of components separated by
`/`. A component cannot be empty, `.` or `..`, so a name has no leading,
trailing or doubled `/`. The empty name is the top directory of the pool.
`OPEN`, `MKDIR` and `RMDIR`, and `RENAME` for the new name, fail with
`ENAMETOOLONG` for a name that is empty or longer than 255 bytes, and with
`EINVAL` for an invalid component.

## Read leases

The request `INDEX` is for a reader that is not one of the database engines
using the pool: a program that reads the files the engines write and submits
its own I/O to the drives. The answer to `INDEX` is an index of the pool. The
index contains the following:

* every file's name, the size that the server last received, and the extents
  of the blocks that this size needs, without the unsettled ones
* every directory made with `MKDIR`
* each member's name, its md chunk size, its number of blocks, and its drives, each drive with the
  byte offset at which the member starts on the drive

The answer also carries a lease and the version of the index. The reader
calculates where a block is from the numbers of blocks of the members, as
[Extents and striping](extents.md#from-a-block-to-a-member) describes.

While the reader holds the lease, the server allocates no block that the
index may contain to another file. A block that the server removes from a
file while any read lease is held stays allocated, unless no index named the
block. The server frees the block
at a `RELEASE` or at the end of a connection, once no remaining lease was
taken at the index version at which the block was removed, or at an earlier
version.

A reader sends `WATCH` with the lease, on the connection that took the lease.
The server answers `WATCH` once a change to names, sizes or extents has made
the index stale. The changes are an `OPEN` that creates or truncates a file, a
`CLOSE`, `COMMIT`, `TRUNCATE`, `RMDIR` or `REMOVE`, an `MKDIR` of a new
directory, and a `RENAME` to another name. The reader then requests a new
index. `RELEASE` ends the lease. When an engine overwrites bytes in place, the
reader reads the new bytes and the index does not become stale: a read lease
protects the allocation of blocks, not their contents.

The C interface has no functions for read leases. `Client::MakeIndex()`,
`Client::Watch()` and `Client::Release()` in `lib/protocol.hpp` send the three
requests, and `tests/index.cpp` uses them.
