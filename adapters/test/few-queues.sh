#!/bin/sh
# SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
#
# SPDX-License-Identifier: MIT
#
# More threads than a controller has I/O queues, on the controller in XNVME_USFS_MEMBER, which grants three: HOMI's
# server keeps one, and two are left for clients. The threads of xnvme-test-usfs-member share queues, and every byte
# they read is checked. Then two processes hold both queues, and a third fails with an error that says that no queue is
# left. Overwrites the start of the controller, which must be in no pool.
#
#   XNVME_USFS_HOMI_ID=1 XNVME_USFS_MEMBER=0000:03:00.0 test/few-queues.sh
set -eu

XNVME=${XNVME:-xnvme}
work=$(mktemp -d "${TMPDIR:-/tmp}/xnvme-usfs-few-queues.XXXXXX")
pids=""
cleanup() {
	for p in $pids; do kill "$p" 2>/dev/null || true; done
	rm -rf "$work"
}
trap cleanup EXIT

# The third process finds no queue also where one of the two failed, so check that both still run
holding() {
	n=1
	for p in $pids; do
		if ! kill -0 "$p" 2>/dev/null; then
			echo "few-queues.sh: process $n of the two that take a queue each has exited:" >&2
			cat "$work/$n.log" >&2
			exit 1
		fi
		n=$((n + 1))
	done
}
feed() {
	head -c 1048576 /dev/zero >&3 || true
	head -c 1048576 /dev/zero >&4 || true
}

"$XNVME" test usfs-member "$XNVME_USFS_MEMBER" "$XNVME_USFS_HOMI_ID"

# Each writes the 1 MiB it is given, which takes a queue, and waits for the rest of 2 MiB until its input closes
for i in 1 2; do
	mkfifo "$work/$i"
	"$XNVME" test usfs-poke "$XNVME_USFS_MEMBER" "$XNVME_USFS_HOMI_ID" $((i * 2097152)) --write 2097152 \
		<"$work/$i" 2>"$work/$i.log" &
	pids="$pids $!"
done
exec 3>"$work/1" 4>"$work/2"
feed

tries=0
while sleep 1 && "$XNVME" test usfs-poke "$XNVME_USFS_MEMBER" "$XNVME_USFS_HOMI_ID" 0 --read 4096 >/dev/null 2>"$work/err"; do
	tries=$((tries + 1))
	if [ "$tries" -gt 30 ]; then
		echo "few-queues.sh: a third process found a queue on a controller with two for clients" >&2
		cat "$work/1.log" "$work/2.log" >&2
		exit 1
	fi
done
holding
if ! grep -q "cannot create a queue on '$XNVME_USFS_MEMBER'.*none of this client's to share" "$work/err"; then
	echo "few-queues.sh: the error does not say that no queue is left:" >&2
	cat "$work/err" >&2
	exit 1
fi

# With their input whole the two writers finish and give their queues back
feed
exec 3>&- 4>&-
for p in $pids; do wait "$p"; done
pids=""
"$XNVME" test usfs-poke "$XNVME_USFS_MEMBER" "$XNVME_USFS_HOMI_ID" 0 --read 4096 >/dev/null
echo "few-queues.sh: ok"
