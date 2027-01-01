<!--
SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>

SPDX-License-Identifier: CC-BY-4.0
-->

# The cache

`xnvme usfs serve --cache-size BYTES` keeps a cache of the pool's data in
memory that every client of the server maps. Without `--cache-size`, or with
0, the server has no cache, and every read that the engine's own cache does
not serve is a command to the drive. `lib/cache.hpp` implements the cache.

## Memory

The server creates the cache in a memfd and allocates its memory with
`fallocate()` when it starts, so the memory is charged to the server and a
client does not fail for want of it. The server passes the memfd to each
client with the response to `HELLO`, and the client maps it. The cache holds
pages of the members' largest logical block size, at least 4 KiB. The pool's block size and
the data offset of the pool must be multiples of the page, or the server does
not start.

## When to use the cache

The cache speeds up small random reads when the data nearly fits in memory and
the engine's own cache is small. When the data was about three times the memory,
the cache left the rate of random reads the same on one drive and lowered it by
29% on another. On HOMI and io_uring_cmd, use the cache in the first case and
leave it off in the second. On io_uring, the kernel's page cache already does
this work.

The table gives the random reads per second of RocksDB's db_bench, on one
thread, one drive and HOMI, without and with the cache. The database has keys
of 16 bytes and values of 100 bytes, uncompressed. Memory is the limit of
db_bench and the server's cache together, and of db_bench and the page cache
together on XFS. RocksDB's own block cache is 64 MiB in the 512 MiB rows and
1 GiB in the 2 GiB rows. Compacted says whether RocksDB compacted the database
in full before the reads.

| Drive | Database | Compacted | Memory | Cache | Without | With | XFS |
|---|--:|---|--:|--:|--:|--:|--:|
| Samsung 9100 PRO | 0.6 GB | yes | 512 MiB | 256 MiB | 27,500 | 44,500 | not measured |
| Samsung 9100 PRO | 0.6 GB | no | 512 MiB | 256 MiB | 8,800 | 19,600 | 29,900 |
| Samsung 9100 PRO | 5.8 GB | yes | 2 GiB | 896 MiB | 28,800 | 28,500 | not measured |
| Samsung 980 PRO | 5.8 GB | yes | 2 GiB | 880 MiB | 25,700 | 18,300 | 16,900 |

The rows of the two drives are from different hosts. In the one case measured
where the cache helped and XFS ran too, XFS was faster than the server's cache.

`--cache-size` does not count the cache's table of its pages, which takes 20
bytes for each page, 0.5% of the cache's size with pages of 4 KiB.

## Reads and writes

A page is keyed by its member and its offset on the member, not by a file. The
page holds what the drive holds at that place, whichever file that place
belongs to. A read through the cache looks up each page of each piece of the
read, where a piece is the part of the read that is one range of a member. When the cache
holds every page of a piece, the library copies the piece from the cache.
Otherwise the library reads the piece's pages from the drive, into the
caller's buffer where the piece is whole pages, and puts them into the cache
when the read completes. The cache does not read ahead.

A read of more bytes than `--cache-fill-max`, 128 KiB by default, is taken for
a scan. A scan reads from the cache the pieces that it holds whole, but reads
every other piece from the drive into the caller's buffer and puts nothing
into the cache, so that a scan does not evict the pages that smaller reads use
again. The default is above the block sizes RocksDB reads and below DuckDB's
blocks of 256 KiB. With `--cache-fill-max 0` every read fills the cache. The
server writes the limit into the cache's header, so every client applies the
same limit.

Every write to the drive removes the pages it covers from the cache, once
before the write starts and again after it completes: writes of the engines,
of the append buffer and the zeros that a write past the end or a truncate
writes. A write does not put its data into the cache, so the first read after
a write reads from the drive.

A read from the drive takes a token for each page before it starts, and puts
the page into the cache only when no write to the page's shard started or
completed since. A page therefore never holds bytes older than the drive's,
also when a read and a write of the same place run at the same time. Since
every write of every client goes through the cache, a client reads what
another client wrote before it, as the [server](server.md) allows one client
at a time to have a file open.

A read through a handle that `xnvme_usfs_open()` opened with `uncached` set in
`struct xnvme_usfs_open_opts` neither looks in the cache nor fills it, as
`O_DIRECT` bypasses the page cache. The RocksDB plugin opens files so where RocksDB sets
`use_direct_reads`, and the DuckDB extension where DuckDB opens a file for
direct I/O. A read of `xnvme_usfs_submit_direct()` into DMA memory bypasses the
cache too. `xnvme_usfs_cache()` returns the cache's size and the reads of the
process through it, and `xnvme usfs drop-cache` empties the cache.

## Shards and eviction

The pages are split into shards of about 256 pages, at most 1024 shards. A
run of 16 consecutive pages of a member is in one shard, so that a read or a
write of a range takes few locks. Each shard has a robust, process-shared
`pthread` mutex. A client that dies while it holds the mutex leaves the shard
to the next process that locks it, which empties the shard, since the dead
client may have been halfway through changing it. Within a shard, the CLOCK
algorithm chooses the page to evict: a hit sets a page's reference bit, and a
page enters the cache without it.

## What the cache does not do

The cache does not read ahead, a write does not fill it, and neither does a
read of more than `--cache-fill-max` bytes. A reader of the
[index](leases.md), which addresses the drives itself, does not use the cache;
since every write reaches the drive, such a reader reads what the clients
wrote.
