#!/bin/sh
# SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
#
# SPDX-License-Identifier: MIT
#
# The tests of 'xnvme usfs serve' that start, stop or kill it, each on a fresh pool "ci": requests that must leave the pool
# as it was, the index, a lease that the pool has no room for, a nearly full pool, a request over two members, a client
# whose server is killed, the trace of the C interface's test, and the FUSE view, also after a server that was killed.
# Under the kernel's backends, also members named by PCI address, and members that are refused.
# Takes what with-xnvme-usfs.sh takes, with two or three members, and root for the view. With three, where files are on
# members of different sizes, a request over three members and the C interface's test also run on a pool of all of them.
# The third is to be smaller than the others.
#
#   XNVME_USFS_HOMI_ID=1 XNVME_USFS_MEMBER="0000:01:00.0 0000:02:00.0" test/server.sh
set -eu

XNVME=${XNVME:-xnvme}
work=$(mktemp -d "${TMPDIR:-/tmp}/xnvme-usfs-server.XXXXXX")
view="$work/a view"
pid=""
client=""
cleanup() {
	for p in $pid $client; do kill "$p" 2>/dev/null || true; done
	wait
	umount -l "$view" 2>/dev/null || true
	rm -rf "$work"
}
trap cleanup EXIT

backend=${XNVME_USFS_BACKEND:-upcie}
if [ -z "${XNVME_USFS_MEMBER:-}" ] || { [ "$backend" = upcie ] && [ -z "${XNVME_USFS_HOMI_ID:-}" ]; }; then
	echo "$(basename "$0"): needs XNVME_USFS_MEMBER, and XNVME_USFS_HOMI_ID for controllers held by HOMI" >&2
	exit 64
fi
pool_of() {
	access="--backend $backend"
	if [ -n "${XNVME_USFS_HOMI_ID:-}" ]; then
		access="$access --homi-id $XNVME_USFS_HOMI_ID"
	fi
	for m in "$@"; do access="$access --member $m"; done
}
set -- $XNVME_USFS_MEMBER
if [ "$#" -ne 2 ] && [ "$#" -ne 3 ]; then
	echo "$(basename "$0"): needs two or three members in XNVME_USFS_MEMBER" >&2
	exit 64
fi
pool_of "$1" "$2"
export XNVME_USFS_SOCKET_DIR="$work"

fail() {
	echo "server.sh: $1" >&2
	cat "$work/serve.log" >&2
	exit 1
}

# Waits up to 30 seconds for a command to succeed
await() {
	tries=0
	until "$@" 2>/dev/null; do
		tries=$((tries + 1))
		[ "$tries" -lt 300 ] && kill -0 "$pid" 2>/dev/null || return 1
		sleep 0.1
	done
}

format() {
	"$XNVME" usfs mkfs --pool ci $access --block-size "$1" --overwrite >/dev/null
	"$XNVME" usfs info --pool ci $access | grep -qx "block_size	$(numfmt --from=iec "$1")" ||
		fail "info does not give the block size that mkfs took"
}

serve() {
	# A socket a killed server left behind would pass for the one this server opens
	rm -f "$work/ci.sock"
	# The front end execs the server, so the pid is the server's
	"$XNVME" usfs serve --pool ci $access --socket "$work/ci.sock" "$@" 2>>"$work/serve.log" &
	pid=$!
	await test -S "$work/ci.sock" || fail "the server did not start"
}

stop() {
	kill "$pid" 2>/dev/null || fail "the server died during the test"
	wait "$pid" || true
	pid=""
}

crash() {
	kill -9 "$pid"
	wait "$pid" 2>/dev/null || true
	pid=""
}

# Under the kernel's backends, a member named by its PCI address is the drive that the kernel's nvme driver has there. A
# link of that name is not followed, and a relative name, for which xNVMe gives no block size, is refused
if [ "$backend" != upcie ]; then
	mkdir "$work/links"
	ln -s "${1%%[+]*}" "$work/links/0000:ff:00.0"
	ln -s "${1%%[+]*}" "$work/links/drive"
	for member in 0000:ff:00.0 drive; do
		for command in mkfs info serve; do
			status=0
			(cd "$work/links" && "$XNVME" usfs $command --pool ci --backend "$backend" --member $member) \
				>"$work/refused" 2>&1 || status=$?
			[ "$status" -eq 1 ] && grep -q "cannot open member" "$work/refused" ||
				fail "$command of the link $member gives $status: $(cat "$work/refused")"
		done
	done
	addresses=""
	for m in "$1" "$2"; do
		namespace=$(echo "$m" | sed -nE 's,^/dev/(nvme|ng)([0-9]+n[0-9]+)$,nvme\2,p')
		addresses="$addresses $(cat "/sys/class/block/${namespace:-none}/device/address" 2>/dev/null || true)"
	done
	if [ "$(echo $addresses | wc -w)" -eq 2 ]; then
		pool_of $addresses
		format 256K
		serve
		"$XNVME" usfs cp ci in "$0" by-address
		status=0
		"$XNVME" usfs info --pool ci --backend "$backend" --member "$1" --member "$2" >"$work/refused" 2>&1 || status=$?
		[ "$status" -eq 1 ] && grep -q "lists members" "$work/refused" ||
			fail "info of a pool by other names than its own gives $status: $(cat "$work/refused")"
		status=0
		"$XNVME" usfs mkfs --pool ci --backend "$backend" --member "$1" --overwrite >"$work/refused" 2>&1 || status=$?
		[ "$status" -eq 1 ] && grep -q "is in use" "$work/refused" ||
			fail "mkfs of a drive served by its PCI address gives $status: $(cat "$work/refused")"
		"$XNVME" usfs cp ci out by-address "$work/back"
		cmp "$0" "$work/back" || fail "a file changed in a pool of members named by PCI address"
		stop
		pool_of "$1" "$2"
	else
		echo "server.sh: skipped members named by PCI address: '$1' and '$2' have none"
	fi
fi

mkdir "$view"
format 1M
serve --view "$view"
"$XNVME" test usfs-requests ci "$view" || fail "usfs-requests failed"
stop
"$XNVME" usfs info --pool ci $access >"$work/info"
awk -F '\t' '$1 == "file" && $2 == "spare" { n = $5 } END { exit n != 2 }' "$work/info" ||
	fail "the table has blocks past a file's committed size: $(cat "$work/info")"
# An allocation stays when the next server's client opens and closes the file, and the table is written again
serve
"$XNVME" usfs cp ci out keeps "$work/keeps"
"$XNVME" usfs cp ci in "$work/keeps" other
crash
"$XNVME" usfs info --pool ci $access >"$work/info"
awk -F '\t' '$1 == "file" && $2 == "keeps" { n = $5 } END { exit n != 20 }' "$work/info" ||
	fail "the table lost an allocation: $(cat "$work/info")"

format 1M
serve
"$XNVME" test usfs-index ci || fail "usfs-index failed"
stop

format 64K
serve
"$XNVME" test usfs-lease ci || fail "usfs-lease failed"
stop

# What was synced in a nearly full pool is there after the server was killed
format 64K
serve
mkdir "$work/copies"
"$XNVME" test usfs-full ci "$work/copies" || fail "usfs-full failed"
crash
serve
for copy in "$work/copies"/*; do
	"$XNVME" usfs cp ci out "$(basename "$copy")" "$work/back"
	cmp "$copy" "$work/back" || fail "a file of a nearly full pool changed when the server was killed"
done
stop

# A block holds far more commands than a queue, so that a request that finishes one member first is seen
format 64M
serve
"$XNVME" test usfs-turns ci 2 || fail "usfs-turns failed"
stop

format 1M
serve
XNVME_USFS_TRACE="$work/trace" "$XNVME" test usfs-capi ci || fail "usfs-capi failed"
awk 'NF != 7 { print "not a line of the trace: " $0; bad = 1 } END { exit bad || !NR }' "$work/trace" ||
	fail "the trace is not one operation a line"
stop

# The client keeps its files open over the server's end; what the next server's client writes must stay
format 1M
serve
mkfifo "$work/in"
"$XNVME" test usfs-orphan ci <"$work/in" >"$work/orphan.out" 2>&1 &
client=$!
exec 9>"$work/in"
await grep -qx ready "$work/orphan.out" || fail "usfs-orphan did not write its files: $(cat "$work/orphan.out")"
crash
serve
head -c 100000000 /dev/urandom >"$work/new"
"$XNVME" usfs cp ci in "$work/new" new
echo >&9
exec 9>&-
rc=0
wait "$client" || rc=$?
client=""
cat "$work/orphan.out"
[ "$rc" -eq 0 ] || fail "usfs-orphan failed"
"$XNVME" usfs cp ci out new "$work/back"
cmp "$work/new" "$work/back" || fail "a client wrote to another client's file after its server was killed"
# A copy from what cannot be read, a directory here, leaves the file as it is
if "$XNVME" usfs cp ci in "$work" new 2>/dev/null; then fail "a directory was copied in"; fi
"$XNVME" usfs cp ci out new "$work/back"
cmp "$work/new" "$work/back" || fail "a copy that could not read its source changed the file"
stop

# The kernel lists the space in the view's path escaped. A server that is killed leaves its view mounted, and the next
# one replaces it; a mount that was there before stays below the view
mount -t tmpfs none "$view"
touch "$view/kept"
serve --view "$view"
cmp "$work/new" "$view/new" || fail "the view does not show the file"
crash
serve --view "$view"
cmp "$work/new" "$view/new" || fail "the view of a killed server was not replaced"
stop
[ -e "$view/kept" ] || fail "the view stayed mounted, or the mount below it was unmounted"
umount "$view"

if [ "$#" -eq 3 ]; then
	pool_of "$@"
	format 256K
	serve
	"$XNVME" test usfs-spread ci || fail "usfs-spread failed on three members"
	stop
	format 64M
	serve
	"$XNVME" test usfs-turns ci 3 || fail "usfs-turns failed on three members"
	stop
	format 1M
	serve
	"$XNVME" test usfs-capi ci || fail "usfs-capi failed on three members"
	stop
fi

echo "server.sh: ok"
