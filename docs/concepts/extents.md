<!--
SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>

SPDX-License-Identifier: CC-BY-4.0
-->

# Extents and striping

The data areas of a pool's members form one address space, divided into blocks
of 256 KiB. `mkfs` sets the block size for the pool: a power of two of at least
64 KiB, given with `--extent-size` or `-E`. The block is the unit in which the
server allocates space to files, and the unit in which the space is striped
over the members. 256 KiB is also the size of the largest command, so one
command reads or writes one block. The C interface and `xnvme usfs info` name
the block size `extent_size`.

## From a block to a member

In a pool of `n` members of the same size, block `b` is on member `b % n`, at
index `b / n` of that member's data area, as in RAID 0. A block at index `i` of
a member starts at byte `data_offset + i * block_size` of the member.

In a pool of members of different sizes, the address space has one zone for each
size, as md RAID 0 has. The first zone is striped over all members, up to the
size of the smallest. The next zone is striped over the larger members, up to
the size of the smallest of those, and so on. In a pool of a 1 TB member and a
2 TB member, the first 2 TB are striped over both members, and the last 1 TB is
on the larger member only, at the bandwidth of that one member.

The zones follow from the sizes of the members, which do not change while a pool
exists. No zone is stored. `Geometry` in `lib/space.hpp` implements the
calculation.

## A file's extents

An extent is a range of consecutive blocks of a file that are consecutive in the
address space. It has three 64-bit fields: the first logical block, which counts
from the start of the file, the first physical block, which counts from the
start of the address space, and the number of blocks. An extent has no maximum
length. When a file gets the blocks directly after its last extent, that extent
becomes longer.

The server stores the list of extents of every file, in the order of the logical
blocks. The server sends a file's list to the client that opens the file, and
the new ranges when the client leases more blocks. The client finds the extent
of an offset by binary search in its copy of the list, and calculates the
member, without a request to the server.

A list has no gaps, so only the end of a file can be without blocks. A range of
the file past the last extent is a hole. A read of a hole returns zeros and
sends no command to a drive. A truncate that makes a file larger leases no
blocks. The part of the added range that lies past the file's last extent is a
hole until a write leases blocks for it.

## Allocation

The server keeps the free space of the pool as a list of free areas, in memory
only. It builds the list when it starts, from the extents in the table. For a
lease, the server takes free blocks in this order:

1. The blocks directly after the file's last extent, as far as they are free.
2. The rest from the smallest free area that has enough blocks.
3. When no area has enough, all of the largest area. The server repeats steps 2
   and 3 for what remains.

When a file grows, the server also reserves the 1 GiB after it, so that files
that grow at the same time do not take turns at every block. The server takes the
reservation only from the area that has the last of the blocks asked for, so a
reservation never makes another extent. The next blocks of the file come from
its reservation, and the server makes a new one when it is used up. The other
files get reserved blocks only when no others are free; the server then ends all
reservations. A reservation also ends when the last handle of the file closes,
and when a truncate removes blocks from the file. The client and the table on the
drive do not contain reserved blocks, and the server counts them as free.

A client asks for the blocks of one write at a time. The server grants up to
64 MiB more than that, so that a client does not wait for the server at each
write. The blocks of a grant belong to the file until its last handle closes or
a truncate makes the file larger; those that the file did not use are then free
again. A lease of blocks for a hole grants no more than it asks for, since the
client would have to clear the rest.

`xnvme_usfs_fallocate()` allocates space for a file whose size is known in
advance. The server takes the blocks in the order above, without a grant or a
reservation. Unlike reserved blocks, allocated blocks are not free, the table
contains them, and the file keeps them when it is closed.

The reservation and the grant are each at most a sixteenth of what is free.

A file that is written alone to an empty pool therefore has one extent, and
a file goes into the smallest gap that has room for what it asks for and for the
reservation. A lease of more blocks than the pool has free fails with `ENOSPC` and allocates none.

The server leases a block without clearing it, so the block holds what an
earlier file wrote there. The library writes zeros over the bytes of a file
below its size that the file did not write, when they become part of the
file: at a write that starts past the end of the file, at a truncate that
makes the file larger, and at a lease of blocks for a range below the size.
It uses the NVMe Write Zeroes command for whole logical blocks of the drive, and
writes zeros where that command fails. A range of a file that was never written
therefore reads as zeros.

## Requests over several members

The client splits every read and write where it continues on another member. The
client submits each piece to its member, on the calling thread's queue for that
member. A request that spans members has commands in flight on all of those
members at the same time, and completes when the last command completes. A
member that is an md RAID 0 set splits each piece again at the chunk boundaries
of the set and submits the parts to the drives of the set;
[md RAID 0 members](md-raid0.md) describes that mapping.

## Freeing blocks

The server removes blocks from the end of a file when a truncate makes the file
shorter, when the file's last handle closes while the file has blocks past its
size that `xnvme_usfs_fallocate()` did not allocate, and when the file is
removed and no handle is open on it. The table on the drive may still contain a
removed block. The server keeps such a block allocated until it has written a
table that does not contain the block. [Leases and commits](leases.md)
describes when the server writes the table.
