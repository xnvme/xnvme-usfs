# SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
# SPDX-License-Identifier: BSD-3-Clause
"""
xnvme_usfs_test: one of the adapters' test suites, on the pool's controllers through HOMI
=======================================================================================

Runs a suite in the tree xnvme_usfs_build built, with 'xnvme usfs serve' and every engine process a HOMI client of the
server started by xnvme_usfs_homi, on a pool of the members named by xnvme_usfs.guest.members, or for two-pools on two
pools of one member each:

  sqllogic      the DuckDB extension's sqllogictests beside a running 'xnvme usfs serve', TPC-H SF1 among them
  duckdb-suite  DuckDB's own storage tests with each test's database and temporary files on the pool
  behind        the DuckDB extension's writes behind
  bench         xnvme-usfs-bench, every workload synchronous and asynchronous, briefly, with every sector checked;
                without the server's cache, then with a cache of 64 MiB
  capi          tests/capi.c on the C interface: with appends written through, with appends held until a sync, and on
                a pool of 64 MiB blocks instead of the default of 256 KiB; then the latter two with a cache of 64 MiB
  rocksdb       RocksDB through the plugin: its file system and basic database tests, and db_bench
  two-engines   DuckDB and RocksDB on one pool at once, each database checked after
  two-pools     one DuckDB process with a database on each of two pools, a pool to each member
  few-queues    on the controller xnvme_usfs.guest.few_queues, which has two I/O queues for clients, more threads than
                queues: xnvme-test-usfs-member, the error of a process that finds every queue taken, and
                xnvme-usfs-bench
  server        what starts, stops or kills the server: failed requests, the index, leases, a request over two members, a
                client whose server is killed, and the FUSE view; the controller xnvme_usfs.guest.third_member, where there is
                one, makes a pool of three with the members
  trace         what each engine asks of the library, by operation and size, from XNVME_USFS_TRACE

With --backend io_uring, io_uring_direct or io_uring_cmd, the members are reached through the kernel's nvme driver
instead, after xnvme_usfs_guest_bind gave them to it: their block devices, or their character devices for io_uring_cmd,
and no HOMI. The file system's own suites, of its members, partitions, md sets, view and crashes, are
cijoe/tests/test_fs.py, which this script does not run.

Retargetable: False
-------------------
"""
import errno
import logging as log
import sys
from argparse import ArgumentParser
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from xnvme_usfs_build import paths  # noqa: E402
from xnvme_usfs_guest_prepare import blockdev, chardev  # noqa: E402

SUITES = {
    "sqllogic": 'test/with-xnvme-usfs.sh ./build/release/test/unittest "test/*"',
    "duckdb-suite": "test/duckdb-suite.sh $PWD/test/configs/xnvme_usfs.json",
    "behind": "test/with-xnvme-usfs.sh ./build/release/extension/xnvme_usfs/behind_test ci",
    "bench": "test/with-xnvme-usfs.sh test/bench.sh"
             " && XNVME_USFS_CACHE_SIZE=64M test/with-xnvme-usfs.sh test/bench.sh",
    "capi": "XNVME_USFS_APPEND_BUFFER=0 test/with-xnvme-usfs.sh xnvme test usfs-capi ci"
            " && test/with-xnvme-usfs.sh xnvme test usfs-capi ci"
            " && XNVME_USFS_EXTENT_SIZE=64M test/with-xnvme-usfs.sh xnvme test usfs-capi ci"
            " && XNVME_USFS_CACHE_SIZE=64M test/with-xnvme-usfs.sh xnvme test usfs-capi ci"
            " && XNVME_USFS_CACHE_SIZE=64M XNVME_USFS_EXTENT_SIZE=64M test/with-xnvme-usfs.sh xnvme test usfs-capi ci",
    "rocksdb": "test/with-xnvme-usfs.sh test/rocksdb.sh",
    "two-engines": "test/with-xnvme-usfs.sh test/two-engines.sh",
    "two-pools": "test/two-pools.sh",
    "few-queues": "test/few-queues.sh && test/with-xnvme-usfs.sh test/bench.sh",
    "server": "test/server.sh",
    "trace": "TRACE_DIR=/var/tmp/xnvme-usfs-trace test/with-xnvme-usfs.sh test/trace.sh",
}


def add_args(parser: ArgumentParser):
    parser.add_argument("--suite", type=str, required=True, choices=sorted(SUITES))
    parser.add_argument(
        "--backend", type=str, default="upcie", choices=["upcie", "io_uring", "io_uring_direct", "io_uring_cmd"]
    )


def main(args, cijoe):
    p = paths(cijoe)
    bdfs = cijoe.getconf("xnvme_usfs.guest.members", [])
    if args.suite == "few-queues":
        bdfs = [cijoe.getconf("xnvme_usfs.guest.few_queues", "")]
        if not bdfs[0]:
            log.error("the suite few-queues needs the controller xnvme_usfs.guest.few_queues")
            return errno.EINVAL
    if args.suite == "server":
        bdfs = bdfs + [bdf for bdf in [cijoe.getconf("xnvme_usfs.guest.third_member", "")] if bdf]
    homi_id = int(cijoe.getconf("xnvme_usfs.guest.homi_id", 1))
    if args.backend == "upcie":
        env = f"TMPDIR=/var/tmp XNVME_USFS_HOMI_ID={homi_id} XNVME_USFS_MEMBER='{' '.join(bdfs)}'"
    else:
        # Expanded by the guest's shell, where the controllers' device names are known
        dev = chardev if args.backend == "io_uring_cmd" else blockdev
        members = " ".join(dev(bdf) for bdf in bdfs)
        env = f"TMPDIR=/var/tmp XNVME_USFS_BACKEND={args.backend} XNVME_USFS_HOMI_ID=0 XNVME_USFS_MEMBER=\"{members}\""
    cmd = SUITES[args.suite].replace("'", "'\\''")
    err, _ = cijoe.run(f"cd {p['adapters']} && sudo env PATH={p['prefix']}/bin:$PATH {env} sh -c '{cmd}'")
    if err:
        log.error(f"suite {args.suite} failed")
        return err or errno.EIO
    return 0
