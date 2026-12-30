# SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
# SPDX-License-Identifier: BSD-3-Clause
"""
xnvme_usfs_perf: a short comparison of xnvme usfs's backends and XFS on one drive
==================================================================================

The same DuckDB and RocksDB workloads, small enough for a run of minutes, on one drive reached four ways, the rungs:

  homi                xnvme usfs through HOMI and uPCIe, the drive on vfio-pci
  homi_cache          homi, with the server's cache of xnvme_usfs.perf.cache_size, CACHE_SIZE by default
  io_uring_cmd        xnvme usfs passing NVMe commands through the namespace's character device, the drive on nvme
  io_uring            xnvme usfs on the namespace's block device, through the page cache
  xfs                 DuckDB and RocksDB on XFS on the namespace, without xnvme usfs
  xfs_direct          RocksDB on XFS with O_DIRECT for its reads, flushes and compactions; DuckDB has no such setting

Each rung runs, in this order: an idle period of IDLE seconds; TPC-H queries at scale factor xnvme_usfs.perf.sf, one
DuckDB process per query, each query once, cold, with DuckDB's memory_limit at xnvme_usfs.perf.memory_limit GiB and its
temporary directory on the storage measured; RocksDB's db_bench fillrandom of xnvme_usfs.perf.rocksdb_num keys, then
readrandom of that database; fillrandom with a sync after every write; and on the xnvme usfs rungs fillrandom
again with XNVME_USFS_APPEND_BUFFER=0, as fillthrough. DuckDB runs in a systemd scope whose
MemoryMax is the limit plus HEADROOM_GIB and db_bench in one of ROCKSDB_MEMORY, both without swap, so the page cache
of the io_uring and xfs rungs holds what fits in that memory and no more. Before each DuckDB query and before
readrandom, the page cache of the database's files is dropped on xfs and that of the block device on io_uring, and
'xnvme usfs drop-cache' empties the server's cache on homi_cache. mkfs.xfs does not discard the drive (-K), since
'xnvme usfs mkfs' does not either. The rungs still write to different blocks of the drive, so which of these held data
before depends on the drive's earlier use and on the order of the rungs, and may affect their figures. The server allocates its cache when it starts, outside
the scopes, so homi_cache's scopes have a MemoryMax smaller by the size of the cache: engine and cache together may then
use what the engine and the page cache may on xfs and io_uring.

Every workload is timed, and the host's busy CPU time (user, nice, system, irq, softirq and steal in /proc/stat) is
counted over it: on the xnvme usfs rungs it includes 'xnvme usfs serve' and on homi the HOMI server, and the idle
period gives the rate at which the host is busy without a workload. The workload's own user and system time is
recorded, and so is the CPU time of each process that runs through the whole workload, such as the servers and the
kernel's threads, of which the TOP_PROCESSES busiest are listed. With xnvme_usfs.perf.profile set, 'perf record' samples
every CPU of the host during each workload, and the PROFILE_LINES functions with the most samples are listed by
process, object and symbol; the sampling adds to the time and CPU time measured. The DuckDB build of xnvme_usfs_build runs every
rung, with the xnvme_usfs extension loaded only where it is used, and the same holds for its db_bench.

Actions, each a step of workflows/xnvme-usfs-perf.yaml:

  take     fails when the host holds a busy marker other than xnvme_usfs.lab.allow_markers, writes the marker
           xnvme_usfs.lab.marker, and stops the host's units (xnvme_usfs.lab.units, see xnvme_usfs_homi)
  prepare  generates the TPC-H database into xnvme_usfs.lab.tpch, once per DuckDB build and scale factor
  rung     runs the workloads on the rung --rung, writing artifacts/perf-RUNG.txt and artifacts/perf-RUNG.json
  release  unmounts XFS, binds the drive back to vfio-pci, starts the host's units and removes the marker
  report   writes artifacts/perf.md and artifacts/perf.json from the rungs' records; with xnvme_usfs.perf.baseline
           naming the perf.json of an earlier run, the tables give this run's figures relative to that run's

The drive is xnvme_usfs.perf.member, by default the first of xnvme_usfs.guest.members; the runs overwrite it. The
xnvme usfs rungs make their pool with extents of xnvme_usfs.perf.extent_size, by default EXTENT_SIZE, the default of
mkfs, where the test harness otherwise makes pools of 1 MiB extents. The homi rung needs the HOMI server that
xnvme_usfs_homi starts, and the other rungs need it stopped.

Retargetable: False
-------------------
"""
import errno
import json
import logging as log
import re
import sys
from argparse import ArgumentParser
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from xnvme_usfs_build import built, paths  # noqa: E402
from xnvme_usfs_homi import homi_running, start, units  # noqa: E402

RUNGS = ("homi", "homi_cache", "io_uring_cmd", "io_uring", "xfs", "xfs_direct")
XFS_RUNGS = ("xfs", "xfs_direct")
#: Each cache rung, and the rung it is with the server's cache
CACHE_RUNGS = {"homi_cache": "homi"}
#: Taken from the MemoryMax of the scopes on the cache rungs. db_bench gets the other half of ROCKSDB_MEMORY
CACHE_SIZE = "256M"
IDLE = 5
SF = 100
QUERIES = [1, 18]
MEMORY_LIMIT_GIB = 1
HEADROOM_GIB = 4
THREADS = 12
ROCKSDB_NUM = 5_000_000
ROCKSDB_READS = 200_000
ROCKSDB_CACHE = 64 << 20
ROCKSDB_MEMORY = "512M"
SYNCED_NUM = 2000
EXTENT_SIZE = "64M"
TOP_PROCESSES = 8
PROFILE_HZ = 499
PROFILE_LINES = 20
SCOPE = "xnvme-usfs-perf"
SCRIPT = "/dev/shm/xnvme-usfs-perf.sh"
MARKER = "/run/xnvme-usfs-busy"
XFS = "/mnt/xnvme-usfs-perf"
TPCH = "/var/tmp/xnvme-usfs-tpch"


def add_args(parser: ArgumentParser):
    # Values rather than flags: cijoe passes a step's 'with' entries as "--key value"
    parser.add_argument("--action", type=str, choices=["take", "prepare", "rung", "release", "report"], required=True)
    parser.add_argument("--rung", type=str, choices=RUNGS, default="homi")


def conf(cijoe, key, default):
    value = cijoe.getconf(f"xnvme_usfs.perf.{key}", None)
    return default if value in (None, "") else value


def member(cijoe):
    return conf(cijoe, "member", "") or cijoe.getconf("xnvme_usfs.guest.members", [])[0]


def bind(cijoe, bdf, driver):
    dev = f"/sys/bus/pci/devices/{bdf}"
    err, _ = cijoe.run(
        f"[ \"$(basename $(readlink {dev}/driver) 2>/dev/null)\" = {driver} ] || {{ modprobe {driver};"
        f" echo {driver} > {dev}/driver_override; if [ -e {dev}/driver ]; then echo {bdf} > {dev}/driver/unbind; fi;"
        f" echo {bdf} > /sys/bus/pci/drivers_probe; test \"$(basename $(readlink {dev}/driver))\" = {driver}; }}"
    )
    return err


def namespace(cijoe, bdf, prefix="nvme"):
    """The namespace's block device, or with prefix ng its character device, once the nvme driver has bdf; or ''.
    udev assembles an md array it finds superblocks of on the namespace, which would hold it, so such arrays are
    stopped"""
    err, state = cijoe.run(
        f"for i in $(seq 50); do n=$(ls /sys/bus/pci/devices/{bdf}/nvme/*/ 2>/dev/null | grep -m1 -E '^nvme[0-9]+n1$')"
        f" && [ -b /dev/$n ] && break; sleep 0.2; done; udevadm settle;"
        f" for h in /sys/block/$n/holders/*; do [ -e \"$h\" ] && mdadm --stop /dev/$(basename $h) >&2; done;"
        f" ls /sys/bus/pci/devices/{bdf}/nvme/*/ | grep -m1 -E '^{prefix}[0-9]+n1$'"
    )
    name = state.output().strip().splitlines()[-1] if not err and state.output().strip() else ""
    if not name.startswith(prefix):
        log.error(f"no {prefix} namespace appeared for {bdf}")
        return ""
    return f"/dev/{name}"


def taken(cijoe):
    marker = cijoe.getconf("xnvme_usfs.lab.marker", "") or MARKER
    err, _ = cijoe.run(f"grep -q '^xnvme-usfs:' {marker}")
    if err:
        log.error(f"{marker} is not xnvme usfs's; the host was not taken")
    return not err


def take(cijoe):
    marker = cijoe.getconf("xnvme_usfs.lab.marker", "") or MARKER
    allowed = list(cijoe.getconf("xnvme_usfs.lab.allow_markers", []))
    exclude = " ".join(f"-e {m}" for m in allowed) or "-e ''"
    err, _ = cijoe.run(
        f"others=$( {{ ls /run/*busy* 2>/dev/null; ls {marker} 2>/dev/null; }} | sort -u | grep -v -x {exclude}); "
        f"[ -z \"$others\" ] || {{ echo \"HELD: $others\"; cat $others; exit 1; }}"
    )
    if err:
        log.error("another session holds the host")
        return errno.EBUSY
    err, _ = cijoe.run(f"echo \"xnvme-usfs: perf on {member(cijoe)}, since $(date -Is)\" > {marker}")
    u = units(cijoe)
    if err or not u:
        return err or bind(cijoe, member(cijoe), "vfio-pci")
    pools = " ".join(pool["unit"] for pool in u["pools"].values())
    err, _ = cijoe.run(f"systemctl stop {pools} {u['homi']}")
    # The homi rung's HOMI server takes the drive from vfio-pci
    return err or bind(cijoe, member(cijoe), "vfio-pci")


def release(cijoe):
    marker = cijoe.getconf("xnvme_usfs.lab.marker", "") or MARKER
    mnt = cijoe.getconf("xnvme_usfs.lab.xfs", "") or XFS
    cijoe.run(f"if findmnt -n {mnt} >/dev/null; then umount {mnt}; fi")
    err = bind(cijoe, member(cijoe), "vfio-pci")
    if err:
        log.error(f"{member(cijoe)} is not on vfio-pci")
    u = units(cijoe)
    if u:
        rc, _ = cijoe.run(start(u["homi"]))
        err = rc or err
        for pool in u["pools"].values():
            # systemd's EnvironmentFile syntax, which a shell does not source: the members are unquoted
            rc, _ = cijoe.run(
                f"c={pool['conf']}; ms=$(sed -n 's/^[A-Z_]*MEMBER=//p' $c | tr -d '\"');"
                f" h=$(sed -n 's/^[A-Z_]*HOMI_ID=//p' $c | tr -d '\"'); [ -n \"$ms\" ] && [ -n \"$h\" ] || exit 1;"
                f" {pool['mkfs']} && {{ {start(pool['unit'])}; }}"
            )
            if rc:
                cijoe.run(f"journalctl -b -u {pool['unit']} -n 20 --no-pager -o cat")
            err = rc or err
    else:
        rc, _ = cijoe.run(f"! {homi_running(cijoe)}")
        if rc:
            log.error("xnvme usfs's HOMI server is still running")
            err = errno.EBUSY
    cijoe.run(f"rm -f {marker}")
    return err


def database(cijoe):
    """The shell expression naming the TPC-H database of the built DuckDB at the scale factor"""
    cache = cijoe.getconf("xnvme_usfs.lab.tpch", "") or TPCH
    sf = int(conf(cijoe, "sf", SF))
    return f"{cache}/tpch-sf{sf}-$(build/release/duckdb --version | md5sum | cut -c1-12).db"


def prepare(cijoe):
    p = paths(cijoe)
    sf = int(conf(cijoe, "sf", SF))
    db = database(cijoe)
    err, _ = cijoe.run(
        f"cd {p['adapters']} && db={db} && mkdir -p $(dirname $db) && if [ ! -s $db ]; then rm -f $db.part $db.part.wal"
        f" && build/release/duckdb -init /dev/null -c \"LOAD tpch; ATTACH '$db.part' AS t; USE t; CALL dbgen(sf={sf});"
        f" CHECKPOINT;\" >/dev/null && [ ! -e $db.part.wal ] && mv $db.part $db; fi && ls -l $db"
    )
    return err


def nbytes(size):
    """The bytes of a size as systemd and 'xnvme usfs' take it, a number with a K, M, G or T suffix or none"""
    size = str(size)
    unit = "KMGT".find(size[-1].upper()) + 1
    return int(size[:-1] if unit else size) << 10 * unit


def program(cijoe, rung, dev, mnt):
    """The shell program of the workloads on rung; dev is the block device whose page cache is dropped, on io_uring"""
    queries = [int(q) for q in conf(cijoe, "queries", QUERIES)]
    gib = int(conf(cijoe, "memory_limit", MEMORY_LIMIT_GIB))
    threads = int(conf(cijoe, "threads", THREADS))
    num = int(conf(cijoe, "rocksdb_num", ROCKSDB_NUM))
    reads = int(conf(cijoe, "rocksdb_reads", ROCKSDB_READS))
    cache = int(conf(cijoe, "rocksdb_cache", ROCKSDB_CACHE))
    held = nbytes(conf(cijoe, "cache_size", CACHE_SIZE)) if rung in CACHE_RUNGS else 0
    memory = nbytes(conf(cijoe, "rocksdb_memory", ROCKSDB_MEMORY)) - held
    query_memory = (gib + HEADROOM_GIB << 30) - held
    synced = int(conf(cijoe, "synced_num", SYNCED_NUM))
    profile = str(conf(cijoe, "profile", "")).lower() not in ("", "0", "false")
    usfs = rung not in XFS_RUNGS
    if usfs:
        attach, tmp, put = "LOAD xnvme_usfs;\nATTACH 'xnvme-usfs://ci/tpch.db' AS t;", "xnvme-usfs://ci/tmp", (
            "xnvme usfs cp ci in $db tpch.db >/dev/null")
        where, synced_at = "--fs_uri=xnvme-usfs://ci --db=/perf/rocksdb", "--fs_uri=xnvme-usfs://ci --db=/perf/synced"
    else:
        attach, tmp, put = f"ATTACH '{mnt}/tpch.db' AS t;", f"{mnt}/tmp", f"cp $db {mnt}/tpch.db && sync"
        where, synced_at = f"--db={mnt}/rocksdb", f"--db={mnt}/synced"
    if rung == "xfs_direct":
        where += " --use_direct_reads=true --use_direct_io_for_flush_and_compaction=true"
        synced_at += " --use_direct_reads=true --use_direct_io_for_flush_and_compaction=true"
        queries = []
    drop_db = {"xfs": f"dd if={mnt}/tpch.db iflag=nocache count=0 status=none",
               "io_uring": f"dd if={dev} iflag=nocache count=0 status=none",
               **{r: "xnvme usfs drop-cache ci" for r in CACHE_RUNGS}}.get(rung, ":")
    drop_rocksdb = drop_db if rung == "io_uring" or rung in CACHE_RUNGS else ":"
    if not usfs:
        drop_rocksdb = f"for f in {mnt}/rocksdb/*; do dd if=$f iflag=nocache count=0 status=none; done"
    scope = f"systemctl reset-failed {SCOPE}.scope 2>/dev/null; systemd-run --scope --quiet --unit={SCOPE} -p MemorySwapMax=0"
    bench = (f"build/rocksdb-release/db_bench {where} --compression_type=none --value_size=100 --statistics=false"
             f" --histogram=false --cache_size={cache} --num={num}")
    lines = [
        "set -u",
        "CLK=$(getconf CLK_TCK)",
        "work=$(mktemp -d /dev/shm/xnvme-usfs-perf.XXXXXX)",
        "trap 'rm -rf $work' EXIT",
        "busy() { awk '/^cpu /{print $2+$3+$4+$7+$8+$9}' /proc/stat; }",
        # Per process: pid, user plus system ticks and the name, which may hold spaces, from after the last ')'
        "procs() { awk '{p=index($0, \" (\"); e=0; for (k=length($0); k>p; k--) if (substr($0, k, 1) == \")\") { e=k; break };"
        " n=split(substr($0, e+2), f, \" \"); print substr($0, 1, p-1), f[12]+f[13], substr($0, p+2, e-p-2)}'"
        " /proc/[0-9]*/stat 2>/dev/null; }",
        # The processes found at both ends of a workload, the busiest first
        "top() { awk -v l=$1 -v clk=$CLK 'NR==FNR{t[$1]=$2; next} ($1 in t){d=($2-t[$1])/clk;"
        " if (d > 0) {c=$0; sub(/^[^ ]+ [^ ]+ /, \"\", c); gsub(/ /, \"_\", c);"
        " printf \"%.3f == process %s pid=%s comm=%s cpu=%.3f\\n\", d, l, $1, c, d}}' $work/p0 $work/p1"
        f" | sort -g -r | head -n {TOP_PROCESSES} | cut -d' ' -f2-; }}",
        # With profile, a 'perf record' of every CPU over the workload, and its functions with the most samples
        "profile_start() { :; }",
        "profile_stop() { :; }",
        *([
            f"profile_start() {{ perf record -a -F {PROFILE_HZ} -q -o $work/perf.data -- sleep 86400 & pr=$!; sleep 1; }}",
            "profile_stop() { kill -TERM $pr; wait $pr; perf report -i $work/perf.data --stdio --no-children"
            " --sort pid,dso,sym 2>/dev/null | grep -E '^ +[0-9.]+%' | head -n " + str(PROFILE_LINES)
            + " | sed \"s/^ */== profile $1 /\"; rm -f $work/perf.data; }",
        ] if profile else []),
        # Every workload's line: its label, exit status, seconds and the host's busy CPU seconds
        "measure() { l=$1; shift; procs > $work/p0; profile_start; c0=$(busy); t0=$(date +%s.%N); \"$@\"; rc=$?;"
        " c1=$(busy); t1=$(date +%s.%N); procs > $work/p1;"
        " awk -v l=$l -v rc=$rc -v t0=$t0 -v t1=$t1 -v c0=$c0 -v c1=$c1 -v clk=$CLK"
        " 'BEGIN{printf \"== measured %s rc=%d wall=%.3f cpu=%.3f\\n\", l, rc, t1 - t0, (c1 - c0) / clk}'; top $l;"
        " profile_stop $l; return $rc; }",
        "query() { " + drop_db + f"; {scope} -p MemoryMax={query_memory} build/release/duckdb -init /dev/null"
        " -c \".read $1\" > $work/out 2>&1; rc=$?; grep '^Run Time' $work/out; [ $rc = 0 ] || tail -n 5 $work/out;"
        " return $rc; }",
        # bash's time reports db_bench's own user and system time; db_bench's stderr goes past it on fd 3
        "TIMEFORMAT='== time user=%U sys=%S'",
        f"rocks() {{ {{ time {{ {scope} -p MemoryMax={memory} {bench} \"$@\" 2>&3; }}; }} 3>&2 2>$work/time; rc=$?;"
        " cat $work/time; return $rc; }",
        *(["command -v perf >/dev/null || { echo 'xnvme_usfs.perf.profile is set and the host has no perf'; exit 1; }"]
          if profile else []),
        f"export db={database(cijoe)}",
        "[ -s $db ] || { echo \"no TPC-H database $db: run the prepare action\"; exit 1; }",
        f"measure idle sleep {IDLE}",
    ]
    if queries:
        lines.append(f"measure copy sh -c '{put}' || exit 1")
    if not usfs:
        lines.append(f"mkdir -p {mnt}/tmp")
    for q in queries:
        lines += [
            f"cat > $work/q{q:02d}.sql <<'SQL'\nLOAD tpch;\n{attach}\nUSE t;\nSET threads={threads};\n"
            f"SET temp_directory='{tmp}';\nSET memory_limit='{gib}GiB';\n.timer on\nPRAGMA tpch({q});\nSQL",
            f"measure duckdb-q{q:02d} query $work/q{q:02d}.sql",
        ]
    lines += [
        "measure fillrandom rocks --benchmarks=fillrandom --sync=false",
        drop_rocksdb,
        f"measure readrandom rocks --benchmarks=readrandom --use_existing_db=1 --reads={reads}",
        f"measure fillsync rocks --benchmarks=fillrandom --sync=true --num={synced} {synced_at}",
    ]
    if usfs:
        lines += [
            "through() { export XNVME_USFS_APPEND_BUFFER=0; rocks \"$@\"; rc=$?; unset XNVME_USFS_APPEND_BUFFER; return $rc; }",
            "measure fillthrough through --benchmarks=fillrandom --sync=false --fs_uri=xnvme-usfs://ci --db=/perf/through",
        ]
    return "\n".join(lines) + "\n"


def parse(text):
    """The records of a rung's output: per workload its exit status, seconds, busy CPU seconds and busiest
    processes, with DuckDB's 'Run Time', db_bench's micros/op and ops/sec and its user and system time where they ran,
    and the profile where xnvme_usfs.perf.profile is set"""
    records, pending = {}, {}
    for line in text.splitlines():
        m = re.match(r"Run Time \(s\): real ([\d.]+) user ([\d.]+) sys ([\d.]+)", line)
        if m:
            pending.update(real=float(m[1]), user=float(m[2]), sys=float(m[3]))
            continue
        m = re.match(r"(\w+)\s+:\s+([\d.]+) micros/op (\d+) ops/sec\s+[\d.]+ seconds\s+(\d+) operations", line)
        if m:
            pending.update(micros_per_op=float(m[2]), ops_per_sec=int(m[3]), operations=int(m[4]))
            continue
        m = re.match(r"== time user=([\d.]+) sys=([\d.]+)", line)
        if m:
            pending.update(user=float(m[1]), sys=float(m[2]))
            continue
        m = re.match(r"== measured (\S+) rc=(-?\d+) wall=([\d.]+) cpu=([\d.]+)", line)
        if m:
            records[m[1]] = dict(rc=int(m[2]), wall=float(m[3]), cpu=float(m[4]), processes=[], **pending)
            pending = {}
            continue
        m = re.match(r"== process (\S+) pid=(\d+) comm=(\S+) cpu=([\d.]+)", line)
        if m and m[1] in records:
            records[m[1]]["processes"].append(dict(pid=int(m[2]), comm=m[3], cpu=float(m[4])))
            continue
        m = re.match(r"== profile (\S+) +([\d.]+)% +(.*)", line)
        if m and m[1] in records:
            records[m[1]].setdefault("profile", []).append(dict(percent=float(m[2]), where=m[3].strip()))
    return records


def rung(cijoe, name):
    if not taken(cijoe):
        return errno.EBUSY
    err = built(cijoe)
    if err:
        return err
    p = paths(cijoe)
    bdf = member(cijoe)
    homi_id = int(cijoe.getconf("xnvme_usfs.guest.homi_id", 1))
    mnt = cijoe.getconf("xnvme_usfs.lab.xfs", "") or XFS
    dev = ""
    backend = CACHE_RUNGS.get(name, name)
    if backend == "homi":
        err, _ = cijoe.run(homi_running(cijoe))
        if err:
            log.error("the homi rung needs the HOMI server: run xnvme_usfs_homi first")
            return errno.ENODEV
        env = f"XNVME_USFS_BACKEND=upcie XNVME_USFS_HOMI_ID={homi_id} XNVME_USFS_MEMBER={bdf}"
    else:
        err, _ = cijoe.run(f"! {homi_running(cijoe)}")
        if err:
            log.error("the HOMI server holds the drive: run xnvme_usfs_homi's stop first")
            return errno.EBUSY
        if bind(cijoe, bdf, "nvme"):
            return errno.ENODEV
        dev = namespace(cijoe, bdf)
        if not dev:
            return errno.ENODEV
        env = f"XNVME_USFS_BACKEND={backend} XNVME_USFS_MEMBER={dev}"
        if backend == "io_uring_cmd":
            env = f"XNVME_USFS_BACKEND={backend} XNVME_USFS_MEMBER={namespace(cijoe, bdf, 'ng')}"
    if name in CACHE_RUNGS:
        env += f" XNVME_USFS_CACHE_SIZE={conf(cijoe, 'cache_size', CACHE_SIZE)}"
    if name in XFS_RUNGS:
        err, _ = cijoe.run(f"if findmnt -n {mnt} >/dev/null; then umount {mnt}; fi; wipefs -q -a {dev}"
                           f" && mkfs.xfs -K -f -q {dev} && mkdir -p {mnt} && mount {dev} {mnt} && findmnt {mnt}")
        if err:
            return err
    artifacts = Path(cijoe.output_path) / "artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)
    local = artifacts / f"perf-{name}.sh"
    local.write_text(program(cijoe, name, dev, mnt))
    if not cijoe.put(str(local), SCRIPT):
        log.error(f"could not put {SCRIPT} on the host")
        return errno.EIO
    env += f" XNVME_USFS_EXTENT_SIZE={conf(cijoe, 'extent_size', EXTENT_SIZE)}"
    run = f"bash {SCRIPT}" if name in XFS_RUNGS else f"env {env} test/with-xnvme-usfs.sh bash {SCRIPT}"
    err, state = cijoe.run(f"cd {p['adapters']} && export PATH={p['prefix']}/bin:$PATH TMPDIR=/dev/shm && {run}")
    out = state.output() if state else ""
    (artifacts / f"perf-{name}.txt").write_text(out)
    records = parse(out)
    _, commit = cijoe.run(f"cat {p['tree']}/COMMIT")
    record = {"rung": name, "commit": commit.output().strip() if commit else "", "workloads": records}
    (artifacts / f"perf-{name}.json").write_text(json.dumps(record, indent=2) + "\n")
    if name in XFS_RUNGS:
        cijoe.run(f"umount {mnt}")
    cijoe.run(f"rm -f {SCRIPT}")
    failed = [w for w, r in records.items() if r["rc"]]
    if err or failed:
        log.error(f"rung {name} failed: {', '.join(failed) or 'see its output'}")
        return err or errno.EIO
    return 0


def figures(record):
    """The report's figures of one rung, by column, from its record"""
    w = record["workloads"]

    def get(name, key):
        r = w.get(name)
        return r.get(key) if r and r["rc"] == 0 else None

    idle = get("idle", "cpu")
    out = {"idle, busy CPUs": idle / get("idle", "wall") if idle is not None else None}
    for name in sorted(n for n in w if n.startswith("duckdb-")):
        out[f"{name} s"] = get(name, "real")
        out[f"{name} CPU s"] = get(name, "cpu")
    for name in ("fillrandom", "fillthrough", "readrandom", "fillsync"):
        if name not in w:
            continue
        n, cpu = get(name, "operations"), get(name, "cpu")
        own = get(name, "user"), get(name, "sys")
        out[f"{name} ops/s"] = get(name, "ops_per_sec")
        out[f"{name} CPU us/op"] = cpu / n * 1e6 if n and cpu is not None else None
        out[f"{name} db_bench user+sys us/op"] = sum(own) / n * 1e6 if n and None not in own else None
    return out


def report(cijoe):
    artifacts = Path(cijoe.output_path) / "artifacts"
    rows = {}
    for name in RUNGS:
        f = artifacts / f"perf-{name}.json"
        if f.exists():
            rows[name] = json.loads(f.read_text())
    if not rows:
        log.error("no rung left a record")
        return errno.ENOENT
    table = {name: figures(r) for name, r in rows.items()}
    commits = sorted({r["commit"] for r in rows.values()})
    (artifacts / "perf.json").write_text(json.dumps({"commit": commits, "figures": table}, indent=2) + "\n")
    base = {}
    path = str(conf(cijoe, "baseline", ""))
    if path:
        base = json.loads(Path(path).expanduser().read_text())["figures"]
    columns = list(dict.fromkeys(c for f in table.values() for c in f))

    def cell(name, c):
        v = table[name].get(c)
        if v is None:
            return "-"
        s = f"{v:,.0f}" if v >= 100 else f"{v:.2f}"
        b = base.get(name, {}).get(c)
        return f"{s} ({v / b:.2f}x)" if b else s

    lines = ["# xnvme usfs: backends and XFS on one drive\n", *(f"    {c}" for cs in commits for c in cs.splitlines()), ""]
    if path:
        lines += [f"In parentheses: this run over the run of {path}.\n"]
    lines += ["| Figure | " + " | ".join(table) + " |", "|--|" + "--:|" * len(table)]
    lines += [f"| {c} | " + " | ".join(cell(name, c) for name in table) + " |" for c in columns]
    (artifacts / "perf.md").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0


def main(args, cijoe):
    if args.action == "take":
        return take(cijoe)
    if args.action == "release":
        return release(cijoe)
    if args.action == "report":
        return report(cijoe)
    if not taken(cijoe):
        return errno.EBUSY
    if args.action == "prepare":
        err = built(cijoe)
        return err or prepare(cijoe)
    return rung(cijoe, args.rung)
