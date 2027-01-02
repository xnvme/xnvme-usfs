<!--
SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>

SPDX-License-Identifier: CC-BY-4.0
-->

# Tools

The program `xnvme-usfs` implements every command of xnvme usfs. The xNVMe
front-end `xnvme` runs the program as `xnvme usfs`, with the commands `mkfs`,
`serve`, `info` and `cp`. `mkfs(8)` and `mount(8)` run helpers named
`mkfs.xnvme-usfs` and `mount.xnvme-usfs` for the type `xnvme-usfs`. When
`xnvme-usfs` is run under one of these two names, it parses the command line
that `mkfs(8)` or `mount(8)` passes to its helper. `xnvme usfs --help` prints
the usage.

## Requirements

xnvme usfs runs on Linux. At run time it needs:

* for members accessed with the backend `upcie`, a HOMI server
  (`xnvme homi serve`) that serves the controllers, and the HOMI id of that
  server
* for members accessed through the kernel, the block devices of the
  namespaces, or their character devices for the backend `io_uring_cmd`
* `/dev/fuse` and `CAP_SYS_ADMIN`, only for the view that `--view` and
  `mount.xnvme-usfs` mount

## What is installed

The meson project installs these files. It does not install xNVMe, which it
builds against.

| File | Where |
|--|--|
| `xnvme-usfs` | xNVMe's `libexecdir`, where `xnvme` finds the programs it runs |
| `usfs.extension` | xNVMe's `extensiondir`; with this file, the overview that `xnvme` prints lists `xnvme usfs` in the section `serve` |
| `mkfs.xnvme-usfs`, `mount.xnvme-usfs` | symbolic links to `xnvme-usfs` in `sbindir` |
| `libxnvme-usfs.so`, `libxnvme_usfs.h`, `xnvme-usfs.pc` | the library, its header and its pkg-config file, in `libdir`, `includedir` and `libdir/pkgconfig` |
| `xnvme-usfs@.service` | the systemd unit directory, unless the meson option `systemd` is disabled or systemd is not found |
| `usfs.conf.example` | `sysconfdir/xnvme`, installed together with the unit |

## Members and access

`xnvme usfs mkfs`, `serve` and `info` take the name of the pool with `--pool`
and one `--member` option for each member, in the order in which the pool
was formatted. `ACCESS` in the usage lines below stands for the options that
select how the commands access the members:

* `--homi-id N` selects the HOMI server with the id N, for the backend
  `upcie`, which is the default backend. A member is then a controller that
  the HOMI server serves, named by its PCI address, such as `0000:03:00.0`.
  A member can also be partition K of the controller's GPT, written
  `0000:03:00.0/pK`, or the drives of an md RAID 0 set joined by `+`, written
  `0000:03:00.0+0000:04:00.0`. The HOMI id defaults to the value of
  `XNVME_USFS_HOMI_ID`.
* `--backend io_uring` or `--backend io_uring_direct`: a member is the block
  device of a namespace, such as `/dev/nvme0n1`, or a partition or an md set
  written in the same way.
* `--backend io_uring_cmd`: a member is the character device of a namespace,
  such as `/dev/ng0n1`, or a partition or an md set written in the same way.

With each `io_uring` backend, a member can also be named by PCI address, as for
`upcie`. A pool stores the names that `mkfs` was given and is opened only by
them, so name the members by PCI address in a pool that is to be served both
through HOMI and through the kernel's nvme driver.

The backend defaults to the value of `XNVME_USFS_BACKEND`, and to `upcie` when
that variable is unset or empty. The server and every client of a pool must
use the same backend. [Pools and members](concepts/pools.md) describes the
partitions, [md RAID 0 members](concepts/md-raid0.md) describes the md sets,
and [Access](concepts/access.md) describes the backends.

A size, such as the argument of `--block-size`, is a number of bytes. A
suffix `K`, `M`, `G` or `T` multiplies the number by 1024, 1024^2, 1024^3 or
1024^4.

## xnvme usfs mkfs

```
xnvme usfs mkfs --pool NAME --member MEMBER... ACCESS [--block-size BYTES] [--overwrite]
```

Formats the members as a pool. `mkfs` writes a superblock to every member,
which names the pool and all its members, and an empty table to member 0.
`--block-size` sets the block size, in which space is allocated and striped
over the members: a power of two of at least 64 KiB, by default 256 KiB. `mkfs` fails with `EEXIST` when a
member already contains a superblock of xnvme usfs, unless `--overwrite` is
given. `mkfs` fails with `EBUSY` when a running `xnvme usfs serve` or another
`xnvme usfs mkfs` has locked one of the drives. `mkfs` prints one line for each
member, with the name of the member, its size in bytes and its number of
blocks, separated by tabs.

```
xnvme usfs mkfs --pool scan --member 0000:03:00.0 --member 0000:04:00.0 --homi-id 1
```

## xnvme usfs serve

```
xnvme usfs serve --pool NAME --member MEMBER... ACCESS [--socket PATH] [--view DIR]
                 [--cache-size BYTES [--cache-fill-max BYTES]] [--trace]
```

Opens the pool and serves it in the foreground until the process receives
`SIGINT` or `SIGTERM`. The server listens on the socket
`/run/xnvme-usfs/POOL.sock` unless `--socket` gives another path. Only one
server can serve a pool. `serve` and `mkfs` take an exclusive lock on a file
under `/run/lock` for each drive, so a second `serve` or a `mkfs` on the same
drive fails with `EBUSY`. Only one connection to the server can have a file
open at a time. A request on another connection to open, remove or rename that
file fails with `EBUSY`.

`--view DIR` mounts a read-only view of the pool at `DIR`, so that programs
such as `ls` and `cp` can read the files of the pool.
[The view](concepts/view.md) describes the view. With `--trace`, the server
writes a line to standard error for each request `OPEN`, `CLOSE`, `LEASE`, `ALLOCATE`,
`COMMIT`, `TRUNCATE`, `REMOVE`, `RENAME` and `INDEX` that it handles, for
each request that fails, and for each client that disconnects.

`--cache-size BYTES` makes a cache of the pool's data of that size, which every
client of the server reads through; without it, or with 0, the server has no
cache. The server allocates the cache's memory when it starts and passes the
cache to each client when the client connects. A read of more than
`--cache-fill-max` bytes, 128 KiB by default, reads past the cache without
filling it, and with 0 every read fills it. A handle opened with `uncached`
set in `struct xnvme_usfs_open_opts` bypasses the cache.
[The cache](concepts/cache.md) describes the cache and when to use it.

The server writes the pool's table when a request changes the table, for
example when a client commits a file. The server does not write the table
when it stops. On `SIGINT` or `SIGTERM` the server closes the files that its
clients have open, unmounts the view, removes the socket and exits.
[The server and its protocol](concepts/server.md) describes the server
process.

```
xnvme usfs serve --pool scan --member 0000:03:00.0 --member 0000:04:00.0 --homi-id 1
```

## xnvme usfs info

```
xnvme usfs info --pool NAME --member MEMBER... ACCESS
```

Reads the superblocks and the table from the members and prints the table
that is stored on the drives. `info` does not connect to a server and does
not take the drive locks. The fields of each output line are separated by
tabs. The first five lines give `pool`, `layout_version`, `block_size`,
`slot_size` and `generation`, each followed by its value. Then follows one
line for each directory, with `dir` and the name of the directory, and one
line for each committed file, with `file`, the name of the file, its
committed size, its number of extents and its number of blocks. `block_size`
is the block size of the pool. A file that no client has committed
is not in the table, so `info` does not print it. `info` does not print the
members.

```
xnvme usfs info --pool scan --member 0000:03:00.0 --member 0000:04:00.0 --homi-id 1
```

While a server serves the pool, `xnvme_usfs_info()` and `xnvme_usfs_members()`
of the C API, or the DuckDB function `xnvme_usfs_pool_info()`, return the state
of the pool in the server.

## xnvme usfs cp

```
xnvme usfs cp POOL in LOCAL NAME
xnvme usfs cp POOL out NAME LOCAL
```

Copies a local file into a pool that a server serves, or a file of the pool
out to a local file. `cp` copies 8 MiB at a time. `in` creates `NAME` or
truncates it when it exists, and syncs `NAME` before `cp` returns:

```
xnvme usfs cp scan in ./lineitem.parquet tpch/lineitem.parquet
xnvme usfs cp scan out tpch/lineitem.parquet ./lineitem.parquet
```

`cp` is a client of the pool, written in C against `libxnvme_usfs.h`. `cp`
looks for the server's socket in the directory that `XNVME_USFS_SOCKET_DIR`
names, or in `/run/xnvme-usfs` when that variable is unset or empty. `cp` takes
the HOMI id from `XNVME_USFS_HOMI_ID` and the backend from `XNVME_USFS_BACKEND`.
[C API](api.md) shows the source of the copy into the pool.

## xnvme usfs drop-cache

```
xnvme usfs drop-cache POOL
```

Empties the cache of the server of `POOL`, as writing 3 to
`/proc/sys/vm/drop_caches` empties the page cache, for example before a
measurement of reads from the drive. `drop-cache` connects to the server's
socket, which it looks for as `cp` does, and opens no drive. Where the server
has no cache, `drop-cache` does nothing and exits with 0.

## mkfs.xnvme-usfs

```
mkfs.xnvme-usfs [-L NAME] [-b BLOCK_SIZE] [-f] [-H N] MEMBER...
```

Formats a pool as `xnvme usfs mkfs` does, and takes the options of a `mkfs`
helper. The name of the pool is `xnvme-usfs` unless `-L` gives another name.
`-b` sets the block size, and `-f` has the effect of `--overwrite`. `-H`
gives the HOMI id, which defaults to the value of `XNVME_USFS_HOMI_ID`. The
backend is the value of `XNVME_USFS_BACKEND`, or `upcie` when that variable is
unset or empty.

## mount.xnvme-usfs

```
mount.xnvme-usfs MEMBER DIR [-o homi=N,socket=PATH,cache=BYTES,cache_fill_max=BYTES,trace]
```

Reads the name of the pool and its members from the superblock of `MEMBER`,
and starts a server for the pool as a background process in a new session
(`setsid(2)`), with the read-only view mounted at `DIR`. `mount.xnvme-usfs`
returns when the view is mounted. When the server exits before the view is
mounted, `mount.xnvme-usfs` prints the output of the server and fails. The
server listens on the socket `/run/xnvme-usfs/POOL.sock` unless `socket=` gives
another path, writes its log to `/run/xnvme-usfs/POOL.log`, and exits when
`DIR` is unmounted.

`homi=` gives the HOMI id, which defaults to the value of
`XNVME_USFS_HOMI_ID`, `cache=` has the effect of `--cache-size`,
`cache_fill_max=` that of `--cache-fill-max` and `trace` that of `--trace`. The backend is
the value of `XNVME_USFS_BACKEND`, or `upcie` when that variable is unset or
empty. `mount.xnvme-usfs` ignores the options `-s`, `-f`, `-n`, `-v` and
`-t TYPE`, which `mount(8)` may pass, and every other `-o` option, such as
`ro` and `defaults`. `mount.xnvme-usfs` fails with `EBUSY` when a view of
xnvme usfs is already mounted at `DIR`.

```
mount.xnvme-usfs 0000:03:00.0 /mnt/scan -o homi=1
umount /mnt/scan
```

## Running as a service

Each instance of the unit template `xnvme-usfs@.service` serves one pool. The
configuration of an instance starts as a copy of the installed example:

```
cp /etc/xnvme/usfs.conf.example /etc/xnvme/usfs-scan.conf
systemctl enable --now xnvme-usfs@scan
```

The instance `xnvme-usfs@scan` serves the pool `scan` on the socket
`/run/xnvme-usfs/scan.sock`. `systemctl start` returns when the socket exists,
and fails when the socket does not exist after 10 seconds. The unit does not
format the pool, so the pool must be formatted with `xnvme usfs mkfs` before
the unit is started. The unit reads these variables from
`/etc/xnvme/usfs-POOL.conf`:

`XNVME_USFS_MEMBER`
: The pool's members, separated by spaces.

`XNVME_USFS_HOMI_ID`
: The id of the HOMI server that serves the members. When the variable is not
  set, as for a kernel backend, the unit passes no `--homi-id`.

`XNVME_USFS_BACKEND`
: The backend, with the values of `--backend`. When the variable is not set,
  the backend is `upcie`.

`XNVME_USFS_OPTS`
: Additional options for `xnvme usfs serve`, such as `--trace` or `--view DIR`.

systemd restarts a server that fails after 5 seconds, and starts the unit at
most 3 times in 180 seconds. systemd waits up to 30 seconds for a server to
stop. The unit has no ordering after the HOMI server that serves the members,
because a unit cannot name another unit from its configuration file. A
drop-in adds the ordering, for example `After=xnvme-homi@1.service`, where
`xnvme-homi@.service` is the unit that xNVMe installs for a HOMI server.

## Environment

`libxnvme-usfs` reads these variables in every process that uses the library,
including `xnvme usfs serve`:

`XNVME_USFS_BACKEND`
: The backend that accesses the members when the caller gives none: `upcie`,
  `io_uring`, `io_uring_direct` or `io_uring_cmd`. The default is `upcie`.

`XNVME_USFS_POLL_MODE`
: How a thread waits for its commands to complete. With `paced`, the default,
  the thread first sleeps for half of the mean duration of its earlier waits
  for requests of a similar size, or for waits of 250 microseconds or more,
  such as flushes, up to the 10th percentile of their duration, and then
  polls. With `spin`, the thread
  polls for the whole wait. With any other value, the call that waits fails
  with `EINVAL`.

`libxnvme-usfs` reads these variables only in a client, which is a process that
creates a session with `xnvme_usfs_connect()`:

`XNVME_USFS_APPEND_BUFFER`
: Unless the variable is set to `0`, a file keeps appends that are smaller than
  one command in memory. The library writes them at a sync, at a truncate, at
  the close of the file, or when the buffer is full. A process that terminates
  before that loses the appends held in memory.

`XNVME_USFS_STATS`
: The path of a file to which each session appends statistics, every second
  and when the session ends. The session samples the commands in flight on
  each member every millisecond. Each line describes one member and has
  these fields: the time, the process id, the index of the member, the number
  of samples, the number of samples with a command in flight, the number of
  samples with a read in flight, the sum over the samples of the commands in
  flight, the sum over the samples of the reads in flight, and the totals of
  reads, writes, bytes read and bytes written. When the session ends, the
  session also appends one line for each member and read latency class, with
  the time, the process id, the index of the member, the word `latency`, the
  class, and 16 counts.

`XNVME_USFS_TRACE`
: The path of a file to which the library appends one line for each
  operation. The line has the seconds since the first traced operation of the
  process, the process id, the thread id, the operation, the name of the file
  (`/` when the operation has no file), and two numbers that depend on the
  operation, such as an offset and a length.

The library does not read `XNVME_USFS_HOMI_ID` and `XNVME_USFS_SOCKET_DIR`. A
program written against `libxnvme_usfs.h` passes both values to
`xnvme_usfs_connect()`. `xnvme usfs`, `xnvme usfs cp` and the adapters read
`XNVME_USFS_HOMI_ID`. `xnvme usfs cp` and the adapters read
`XNVME_USFS_SOCKET_DIR`, which defaults to `/run/xnvme-usfs`.

## Exit status

A command exits with 0 on success. When a command fails, it prints the
failure to standard error and exits with 1. For a command line that it cannot
parse, a command prints the usage to standard error and exits with 64. With
`--help`, a command prints the usage to standard output and exits with 0.
`xnvme usfs serve` exits with 2 when writing the pool's table fails with an
error other than `ENOSPC`, which is the error for a table that does not fit
its slot.
