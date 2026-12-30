<!--
SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>

SPDX-License-Identifier: CC-BY-4.0
-->

# Builds and tests as cijoe workflows

The builds and the test suites in this directory are
[cijoe](https://cijoe.readthedocs.io) workflows. The report of a cijoe run
shows the system that the run used and every command that ran. `configs/`
holds the configurations, `workflows/` the workflows, and `scripts/` the
steps. Each step is a cijoe script with the entry point `main(args, cijoe)`.

## Building

The workflow `xnvme-usfs-build` builds xNVMe, xnvme usfs and the adapters from
source with one step, `xnvme_usfs_build`. The step copies two checkouts from
the machine that runs cijoe to the host, in the state they are checked out:

* xNVMe, from the checkout that `XNVME_USFS_XNVME` names, by default
  `~/git/xnvme`. The checkout must be of the branch that `XNVME_REF` in
  `.github/workflows/verify-emulated.yml` names, `wip` of safl/xnvme.
* xnvme usfs with its adapters, from this checkout with its submodules.

Initialize the submodules with the command below. The submodules need their
tags `v2.0.0` and `v11.8.0`, because the build takes the version of DuckDB
from `git describe`.

    git submodule update --init adapters/duckdb adapters/extension-ci-tools adapters/third_party/rocksdb

On the host, the step does the following:

1. It builds xNVMe and installs it into a prefix in the directory that
   `xnvme_usfs.tree` names.
2. It builds xnvme usfs against that xNVMe and installs it into the same
   prefix, where `xnvme usfs` runs `xnvme-usfs` as an extension.
3. It builds the adapters against that prefix, with the make targets that
   `xnvme_usfs.build.targets` names. With `configs/local.toml` these are DuckDB
   with the extension, and RocksDB's `db_bench` and tests with the plugin.

With the target `rocksdb-stock`, which `configs/local.toml` does not name,
the step also builds `db_bench` from RocksDB's source without the plugin. The
step fails when that `db_bench` links libxnvme-usfs.

The file `artifacts/build.txt` of the run records both commits, the number of
tracked files that differ from each commit, and the versions that were built.
The file `COMMIT` in the tree holds the two commits. When the host already
holds a tree built from the same commits, the same uncommitted changes and
the same targets, the step keeps that tree and builds nothing.

The host needs meson, ninja, cmake, a C++ compiler, pkg-config, curl, and the
headers of liburing, libaio and libnuma. When the host has no gflags, the
step builds gflags v2.2.2 into the tree.

## The workflow xnvme-usfs-guest

The workflow `xnvme-usfs-guest` runs the test suites of the adapters through
uPCIe and HOMI without a physical drive. It boots the QEMU guest of
systems-devenv, Ubuntu 26.10, with an IOMMU and four emulated NVMe controllers.
The members of the pool are the first two. The third is for the suite
`few-queues` and grants three I/O queues, one for HOMI's server and two for
clients. The fourth is smaller than the first two, and the suite `server` makes
a pool of the first two and the fourth. All four are bound to vfio-pci inside
the guest and served by `xnvme homi serve`. `xnvme usfs serve`, DuckDB and
RocksDB are clients of that HOMI server.

The prefix of xNVMe, the binaries and the test data come from a tree that
`xnvme-usfs-build` built in xNVMe's image with its dependencies for Ubuntu
26.04. The workflow runs in the host container of systems-devenv, which has
QEMU, oras and cijoe. `configs/qemu-guest.toml` describes the guest and its
controllers. The machine needs KVM, docker, and local storage for the tree
and the images. `docs/reproducing.md` has the commands, which are the ones
that `.github/workflows/verify-emulated.yml` runs.

The workflow `xnvme-usfs-trace` runs the trace suite alone in the same guest
and builds the table of I/O patterns from the trace.

Neither workflow runs the test suites of the file system itself. Those are
`tests/test_fs.py`, described in a later section.

## The workflow xnvme-usfs-perf

The workflow `xnvme-usfs-perf` compares xnvme usfs's backends with XFS on
one drive of a lab host, in about 20 minutes. It runs the same DuckDB and
RocksDB workloads five times: on xnvme usfs through HOMI and uPCIe, without and
with the server's cache, through io_uring_cmd, and through io_uring, then on
XFS without xnvme usfs. With the cache, the engine's memory limit is smaller by
the size of the cache, so that both together have the memory that the engine and
the page cache have on XFS. The workflow then
runs the RocksDB workloads on XFS with O_DIRECT, since DuckDB has no setting
for it. For each workload it records the time, the CPU time that the whole
host was busy for, which includes the server of xnvme usfs and the HOMI
server, and the CPU time of the processes that were busiest. The step
`report` writes the figures to `artifacts/perf.md` and `artifacts/perf.json`.
The script `scripts/xnvme_usfs_perf.py` describes the workloads.

`configs/perf-host.toml` describes the host from environment variables:

    XNVME_USFS_PERF_HOST=<address> XNVME_USFS_PERF_MEMBER=0000:01:00.0 \
      cijoe workflows/xnvme-usfs-perf.yaml -c configs/perf-host.toml -o cijoe-output-perf

The drive is overwritten. To compare two builds, for instance before and
after an update of xNVMe, run the workflow for each, and set
`XNVME_USFS_PERF_BASELINE` to the first run's `artifacts/perf.json` for the
second run. The second run's `perf.md` then gives each figure relative to
the first run's. With `XNVME_USFS_PERF_PROFILE=1`, `perf record` samples the
host's CPUs during each workload, and `artifacts/perf-<rung>.txt` lists the
functions with the most samples. `XNVME_USFS_PERF_EXTENT_SIZE` sets the
extent size of the pool on the xnvme usfs rungs, by default `64M`, the default
of mkfs. Runs made before the setting existed used `1M`.

## tests/test_fs.py

`tests/test_fs.py` holds the test suites of the file system as pytest cases
that take cijoe's `cijoe` fixture. The cases cover the reads and writes of
the members, the C interface, `xnvme usfs cp`, the command line, one client per
file, the FUSE view, crashes, statistics, traces, GPT partitions and md RAID
0 sets.

The cases overwrite the controllers that `configs/test-fs.toml` names. Run
them only on a machine or a guest whose controllers may be overwritten. Run
them as root, with `xnvme` and its extension `xnvme-usfs` in `PATH`, and with
xnvme usfs built with `-Dtests=true`, which installs the programs that
`xnvme test usfs-<name>` runs.

```
pytest --config configs/test-fs.toml --output /tmp/fs-homi --homi-id 42 -k pcie tests/test_fs.py
pytest --config configs/test-fs.toml --output /tmp/fs-kernel -k test_stripe_kernel tests/test_fs.py
```

The first command starts `xnvme homi serve` on the controllers labelled
`pcie`, with the HOMI id given, and runs the cases as clients of that server.
The second command runs the case `test_stripe_kernel` on the kernel's
backends.

`tests/conftest.py` and `tests/xnvme_be_combinations.py` come from xNVMe,
reduced to what `test_fs.py` uses. `configs/test-fs.toml` holds the devices
of xNVMe's QEMU guest that carry the label `fs`.

No workflow and no CI job runs these cases. The guest of `xnvme-usfs-guest`
has four controllers, fewer than `configs/test-fs.toml` names, and its root
account is locked.
