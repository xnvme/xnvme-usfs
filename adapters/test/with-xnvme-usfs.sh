#!/bin/sh
# SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
#
# SPDX-License-Identifier: MIT
#
# Runs a command beside 'xnvme usfs serve' on a fresh pool "ci", with XNVME_USFS_SOCKET_DIR pointing at its socket, and
# fails if the command fails or the server did not survive it. The pool is the controllers in XNVME_USFS_MEMBER,
# space-separated, which are overwritten, held by the HOMI server XNVME_USFS_HOMI_ID; or with XNVME_USFS_BACKEND set to
# one of the kernel's, the namespaces' block or character devices, and no HOMI. XNVME names the xnvme program, else
# the one in PATH. XNVME_USFS_EXTENT_SIZE is the pool's block size, as mkfs takes it, by default the one of mkfs, 256K.
# XNVME_USFS_CACHE_SIZE, where set, is the size of the cache the server keeps for its clients, as serve's --cache-size
# takes it, and XNVME_USFS_CACHE_FILL_MAX the size of a read above which the read does not fill the cache, as
# --cache-fill-max takes it.
#
#   XNVME_USFS_HOMI_ID=1 XNVME_USFS_MEMBER="0000:01:00.0 0000:02:00.0" test/with-xnvme-usfs.sh ./build/release/test/unittest "test/*"
set -eu

XNVME=${XNVME:-xnvme}
work=$(mktemp -d "${TMPDIR:-/tmp}/xnvme-usfs-ci.XXXXXX")
trap 'rm -rf "$work"' EXIT

backend=${XNVME_USFS_BACKEND:-upcie}
if [ -z "${XNVME_USFS_MEMBER:-}" ] || { [ "$backend" = upcie ] && [ -z "${XNVME_USFS_HOMI_ID:-}" ]; }; then
	echo "$(basename "$0"): needs XNVME_USFS_MEMBER, and XNVME_USFS_HOMI_ID for controllers held by HOMI" >&2
	exit 64
fi
access="--backend $backend"
if [ -n "${XNVME_USFS_HOMI_ID:-}" ]; then
	access="$access --homi-id $XNVME_USFS_HOMI_ID"
fi
members=""
for m in $XNVME_USFS_MEMBER; do members="$members --member $m"; done
"$XNVME" usfs mkfs --pool ci $members $access --extent-size "${XNVME_USFS_EXTENT_SIZE:-256K}" --overwrite >/dev/null
# The front end execs the server, so the pid is the server's
"$XNVME" usfs serve --pool ci $members $access --socket "$work/ci.sock" \
	${XNVME_USFS_CACHE_SIZE:+--cache-size "$XNVME_USFS_CACHE_SIZE"} \
	${XNVME_USFS_CACHE_FILL_MAX:+--cache-fill-max "$XNVME_USFS_CACHE_FILL_MAX"} 2>"$work/serve.log" &
pid=$!
tries=0
while [ ! -S "$work/ci.sock" ]; do
	tries=$((tries + 1))
	if [ "$tries" -gt 100 ] || ! kill -0 "$pid" 2>/dev/null; then
		cat "$work/serve.log" >&2
		kill "$pid" 2>/dev/null || true
		exit 1
	fi
	sleep 0.1
done

rc=0
XNVME_USFS_SOCKET_DIR=$work "$@" || rc=$?

if ! kill "$pid" 2>/dev/null; then
	echo "with-xnvme-usfs: 'xnvme usfs serve' died during the run" >&2
	rc=1
fi
wait "$pid" || true
if [ "$rc" -ne 0 ]; then
	cat "$work/serve.log" >&2
fi
exit "$rc"
