// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// Copies a local file into a pool served by 'xnvme usfs serve', or a pool's file out to a local one,
// byte for byte. Run on the server's host, with XNVME_USFS_HOMI_ID set unless XNVME_USFS_BACKEND is a
// kernel one, and with XNVME_USFS_SOCKET_DIR set where the server's socket is not in /run/xnvme-usfs.
// A file copied in is synced before the copy returns.
//
//   xnvme usfs cp POOL in LOCAL NAME
//   xnvme usfs cp POOL out NAME LOCAL

#include <libxnvme_usfs.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHUNK (8 * 1024 * 1024)

// Where 'xnvme usfs serve' and xnvme-usfs@.service put a pool's socket
#define SOCKET_DIR "/run/xnvme-usfs"

// The first failure of a copy: its errno, and for a call of libxnvme_usfs.h the message that
// xnvme_usfs_errmsg() returned after the call
struct failure {
	int err;
	char why[512];
};

static void
failed(struct failure *fail, int err)
{
	if (!fail->err) {
		fail->err = err;
	}
}

static void
failed_fs(struct failure *fail, int err)
{
	if (!fail->err) {
		fail->err = err;
		snprintf(fail->why, sizeof(fail->why), "%s", xnvme_usfs_errmsg());
	}
}

static int
report(const char *what, const struct failure *fail)
{
	if (!fail->err) {
		return 0;
	}
	fprintf(stderr, "xnvme usfs cp: %s: %s%s%s\n", what, strerror(fail->err),
		fail->why[0] ? ": " : "", fail->why);
	return 1;
}

static int
In(struct xnvme_usfs_session *s, const char *local, const char *name, char *buf)
{
	struct failure fail = {0};
	struct xnvme_usfs_file *f = NULL;
	uint64_t at = 0;
	ssize_t n;
	int err;
	int fd;

	fd = open(local, O_RDONLY);
	if (fd < 0) {
		failed(&fail, errno);
		return report(local, &fail);
	}
	// Before the open below truncates the file, since a local file that cannot be read has nothing to replace it
	n = read(fd, buf, CHUNK);
	if (n < 0) {
		failed(&fail, errno);
		close(fd);
		return report(local, &fail);
	}
	err = xnvme_usfs_open(s, name, &(struct xnvme_usfs_open_opts){.create = 1, .truncate = 1}, &f);
	if (err) {
		close(fd);
		failed_fs(&fail, -err);
		return report(name, &fail);
	}
	while (!fail.err && n > 0) {
		ssize_t w = xnvme_usfs_pwrite(f, buf, (uint64_t)n, at);

		if (w < 0) {
			failed_fs(&fail, (int)-w);
			break;
		}
		at += (uint64_t)n;
		n = read(fd, buf, CHUNK);
		if (n < 0) {
			failed(&fail, errno);
			close(fd);
			xnvme_usfs_close(f);
			return report(local, &fail);
		}
	}
	close(fd);
	if (!fail.err) {
		err = xnvme_usfs_fsync(f);
		if (err) {
			failed_fs(&fail, -err);
		}
	}
	err = xnvme_usfs_close(f);
	if (err) {
		failed_fs(&fail, -err);
	}
	return report(name, &fail);
}

static int
Out(struct xnvme_usfs_session *s, const char *name, const char *local, char *buf)
{
	struct failure fail = {0};
	struct xnvme_usfs_file *f = NULL;
	int64_t size;
	int err;
	int fd;

	err = xnvme_usfs_open(s, name, NULL, &f);
	if (err) {
		failed_fs(&fail, -err);
		return report(name, &fail);
	}
	fd = open(local, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		failed(&fail, errno);
		xnvme_usfs_close(f);
		return report(local, &fail);
	}
	size = xnvme_usfs_size(f);
	if (size < 0) {
		failed_fs(&fail, (int)-size);
	}
	for (uint64_t at = 0; !fail.err && at < (uint64_t)size;) {
		uint64_t want = (uint64_t)size - at < CHUNK ? (uint64_t)size - at : CHUNK;
		ssize_t n = xnvme_usfs_pread(f, buf, want, at);

		if (n < 0) {
			failed_fs(&fail, (int)-n);
		} else if (n == 0) {
			failed(&fail, EIO);
		} else if (write(fd, buf, (size_t)n) != n) {
			failed(&fail, errno ? errno : EIO);
		} else {
			at += (uint64_t)n;
		}
	}
	if (close(fd)) {
		failed(&fail, errno);
	}
	xnvme_usfs_close(f);
	return report(name, &fail);
}

int
xnvme_usfs_cp_main(int argc, char **argv)
{
	const char *dir = getenv("XNVME_USFS_SOCKET_DIR");
	const char *homi = getenv("XNVME_USFS_HOMI_ID");
	struct failure fail = {0};
	struct xnvme_usfs_session *s = NULL;
	char *buf;
	int err;
	int rc;

	if (argc != 5 || (strcmp(argv[2], "in") && strcmp(argv[2], "out"))) {
		fprintf(stderr,
			"usage: xnvme usfs cp POOL in LOCAL NAME | xnvme usfs cp POOL out NAME LOCAL\n"
			"with XNVME_USFS_HOMI_ID set unless XNVME_USFS_BACKEND is a kernel one, and "
			"XNVME_USFS_SOCKET_DIR where\nthe pool's socket is not in " SOCKET_DIR "\n");
		return 64;
	}
	err = xnvme_usfs_connect(argv[1], dir && *dir ? dir : SOCKET_DIR, NULL,
			       homi ? (uint32_t)strtoul(homi, NULL, 10) : 0, &s);
	if (err) {
		failed_fs(&fail, -err);
		return report(argv[1], &fail);
	}
	buf = malloc(CHUNK);
	if (!buf) {
		xnvme_usfs_disconnect(s);
		failed(&fail, ENOMEM);
		return report("buffer", &fail);
	}
	rc = strcmp(argv[2], "in") ? Out(s, argv[3], argv[4], buf) : In(s, argv[3], argv[4], buf);
	free(buf);
	xnvme_usfs_disconnect(s);
	return rc;
}
