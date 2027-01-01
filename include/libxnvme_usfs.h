// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * xnvme usfs from C: files on a pool served by `xnvme usfs serve`, read and written by the calling
 * process itself, through uPCIe or the kernel's io_uring
 *
 * A session is the process's connection to one pool's server; a file is a name in that pool. The
 * bytes of a file are striped over the members in blocks of 256 KiB, or what mkfs was given, so
 * a read or a write may span several members; the synchronous calls wait for it, the asynchronous ones return
 * at once and are polled by the thread that submitted them. Calls return 0, a count, or a negative
 * errno; xnvme_usfs_dma_alloc() returns memory, or NULL with errno set. xnvme_usfs_errmsg() returns
 * the message of the last call that failed on the thread. A call given NULL for a string argument
 * fails with -EINVAL, unless the call says what NULL means.
 */
#ifndef LIBXNVME_USFS_H
#define LIBXNVME_USFS_H

#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The process's connection to the server of one pool, from xnvme_usfs_connect() */
struct xnvme_usfs_session;
/** A file of the pool that this process has open, from xnvme_usfs_open() */
struct xnvme_usfs_file;
/** An asynchronous read or write, from xnvme_usfs_req_new() */
struct xnvme_usfs_req;

#define XNVME_USFS_KIND_FILE      1 ///< The name is a file
#define XNVME_USFS_KIND_DIRECTORY 2 ///< The name is a directory

#define XNVME_USFS_MEM_HOST   1 ///< xnvme_usfs_register_dmabuf(): the dma-buf holds system memory
#define XNVME_USFS_MEM_DEVICE 2 ///< xnvme_usfs_register_dmabuf(): the dma-buf holds a device's memory

/**
 * A name in the pool: 'kind' is 0 where there is no such name. For a file that is open through the
 * session given to xnvme_usfs_stat(), 'size' is the file's size in that session, as xnvme_usfs_size()
 * returns it. For any other file, 'size' is the size the server last received for the file, from
 * an xnvme_usfs_fsync(), an xnvme_usfs_ftruncate() or the close of the file's last handle in its
 * session; only xnvme_usfs_fsync() makes that size durable. 'size' is 0 for a directory.
 *
 * 'version' tells whether the contents of a file may have changed: where two calls made while the
 * session has the file open give the same version, reads after the first call returned what reads
 * after the second return, also where the file was closed in between. The version changes when a
 * file is created, truncated or written, by any client of the pool, and for every file when the
 * server restarts; it may also change where the contents did not. A rename keeps it. A file has no
 * version that another file of the pool had, and the versions have no order. 'version' is 0 where
 * the name is not a file.
 */
struct xnvme_usfs_stat {
	uint64_t size;
	uint64_t version;
	uint8_t kind;
};

/**
 * How xnvme_usfs_open() opens a file: a field that is 0 leaves its effect out, so a struct of zeros
 * opens a file that exists
 */
struct xnvme_usfs_open_opts {
	uint8_t create;    ///< Create the file where there is none
	uint8_t truncate;  ///< Truncate the file to size 0
	uint8_t exclusive; ///< With 'create', fail where the file exists
	uint8_t uncached;  ///< Reads through the handle bypass the pool's cache
	uint8_t rsvd[4];   ///< 0
};

/** The pool as its server holds it */
struct xnvme_usfs_info {
	uint32_t layout_version;
	uint32_t nmembers;
	uint64_t extent_size; ///< The bytes of a block, in which space is allocated and striped over the members
	uint64_t generation;
	uint64_t files;
};

/**
 * The pool's cache, which 'xnvme usfs serve --cache-size' sets the size of, as this process uses it.
 * Every read through a handle opened without 'uncached' of struct xnvme_usfs_open_opts, other
 * than a direct read, goes through the cache. 'hits' and 'misses' count the pieces of such reads, each the part of a read
 * that is one range of a member, that the cache held whole and that were read from the drive.
 */
struct xnvme_usfs_cache {
	uint64_t nbytes;   ///< The bytes of the cache's pages, 0 where the server has no cache
	uint64_t page;     ///< The bytes of one page, 0 where the server has no cache
	uint64_t fill_max; ///< A read of more bytes misses without filling the cache; 0 where every read fills it
	uint64_t hits;
	uint64_t misses;
};

/** The longest name of a file or directory in the pool, and of a member's path, without the NUL */
#define XNVME_USFS_NAME_MAX 255

/**
 * An entry of a directory: 'size' is a file's size as 'size' of struct xnvme_usfs_stat gives it, 0
 * for a directory
 */
struct xnvme_usfs_entry {
	uint64_t size;
	uint8_t kind;
	uint8_t rsvd[7];
	char name[XNVME_USFS_NAME_MAX + 1]; ///< The entry's name in its directory, NUL-terminated
};

/** One member of the pool: its size, its blocks of 'extent_size' bytes, and how many of those are free */
struct xnvme_usfs_member {
	uint64_t size;
	uint64_t extents;
	uint64_t free_extents;
	char path[XNVME_USFS_NAME_MAX + 1]; ///< NUL-terminated
};

/**
 * The message of the call on this thread that failed last, or "" where none has
 *
 * The pointer is to storage of the calling thread, the same on every call: it stays valid until
 * the thread exits, and holds this message until the next call that fails on the thread. A call
 * that succeeds leaves the message as it was.
 */
const char *
xnvme_usfs_errmsg(void);

/** Connects to the server of 'pool' at '<socket_dir>/<pool>.sock', its members reached with
 * 'backend', one of upcie, io_uring, io_uring_direct and io_uring_cmd, and upcie through HOMI
 * 'homi_id'; a NULL or empty 'backend' is XNVME_USFS_BACKEND's, else upcie. Sets '*s' to the
 * session, or to NULL where the call fails
 *
 * @param pool The name of the pool
 * @param socket_dir The directory that holds the socket of the pool's server
 * @param backend How the members are reached, NULL or "" for the default
 * @param homi_id The HOMI that upcie reaches the members through
 * @param[out] s Set to the session
 *
 * @return 0 on success, a negative errno on failure
 *
 * @nullable backend
 * @errno
 */
int
xnvme_usfs_connect(const char *pool, const char *socket_dir, const char *backend, uint32_t homi_id,
		 struct xnvme_usfs_session **s);
/**
 * Frees 's'. Every request submitted on a file of 's' must be done before the call
 *
 * @param s The session
 *
 * @destroys s
 */
void
xnvme_usfs_disconnect(struct xnvme_usfs_session *s);

/**
 * Opens 'name' as 'opts' says; sets '*f' to the file, or to NULL where the call fails
 *
 * @param s The session
 * @param name The name of the file in the pool
 * @param opts How to open the file, or NULL for a struct of zeros; -EINVAL where 'rsvd' is not zeros
 * @param[out] f Set to the file
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_open(struct xnvme_usfs_session *s, const char *name, const struct xnvme_usfs_open_opts *opts,
	      struct xnvme_usfs_file **f);
/**
 * Writes the appends the file holds in memory and frees 'f' either way; returns 0, or -errno if
 * the write failed. Every request submitted on 'f' must be done before the call
 *
 * @param f The file
 *
 * @return 0 on success, a negative errno where the write failed
 *
 * @destroys f
 * @errno
 */
int
xnvme_usfs_close(struct xnvme_usfs_file *f);
/**
 * The size of the file in bytes as this process has it, appends held in memory included
 *
 * @param f The file
 *
 * @return The size, or a negative errno
 *
 * @errno
 */
int64_t
xnvme_usfs_size(struct xnvme_usfs_file *f);
/**
 * Reads up to 'nbytes' bytes of the file from 'offset' into 'buf', and waits for them
 *
 * @param f The file
 * @param[out] buf Where the bytes are read to
 * @param nbytes The number of bytes that 'buf' has room for
 * @param offset Where in the file the read starts
 *
 * @return The number of bytes read, fewer than 'nbytes' at the end of the file, or a negative
 * errno
 *
 * @len buf nbytes
 * @errno
 */
ssize_t
xnvme_usfs_pread(struct xnvme_usfs_file *f, void *buf, uint64_t nbytes, uint64_t offset);
/**
 * Writes the 'nbytes' bytes of 'buf' to the file at 'offset', and waits for them; unless
 * XNVME_USFS_APPEND_BUFFER is 0, an append shorter than a command is held in memory instead, for
 * xnvme_usfs_fsync() or xnvme_usfs_close() to write
 *
 * @param f The file
 * @param[in] buf The bytes to write
 * @param nbytes The number of bytes to write
 * @param offset Where in the file the write starts
 *
 * @return 'nbytes', or a negative errno
 *
 * @len buf nbytes
 * @errno
 */
ssize_t
xnvme_usfs_pwrite(struct xnvme_usfs_file *f, const void *buf, uint64_t nbytes, uint64_t offset);
/**
 * Makes the file's data and size durable
 *
 * @param f The file
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_fsync(struct xnvme_usfs_file *f);
/**
 * Sets the size of the file to 'size' bytes, after writing the appends held in memory: the bytes
 * past a smaller size are gone, and those up to a larger size read as zeros
 *
 * @param f The file
 * @param size The size in bytes
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_ftruncate(struct xnvme_usfs_file *f, uint64_t size);

/**
 * Allocates the space that the first 'nbytes' bytes of the file need, in as few extents as the
 * pool's free space permits, and leaves the size of the file as it is
 *
 * The file keeps the space when it is closed, and after a restart of the server when an
 * xnvme_usfs_fsync() of the file followed. An xnvme_usfs_ftruncate() to any size, and an open with
 * 'truncate', free the space past the file's size.
 *
 * @param f The file
 * @param nbytes The number of bytes from the start of the file
 *
 * @return 0 on success, a negative errno on failure: -ENOSPC, with nothing allocated, when the pool
 * has too little free space
 *
 * @errno
 */
int
xnvme_usfs_fallocate(struct xnvme_usfs_file *f, uint64_t nbytes);

/**
 * Fills 'st' for 'name'; 0 also where there is no such name, with st->kind 0
 *
 * @param s The session
 * @param name The name in the pool
 * @param[out] st What the name is
 *
 * @return 0 on success, also where there is no such name, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_stat(struct xnvme_usfs_session *s, const char *name, struct xnvme_usfs_stat *st);
/**
 * Fills 'entries' with the entries of 'directory', "" for the top, from the 'offset'th on, in the
 * order of their names
 *
 * A caller iterates by calling again with 'offset' advanced by 'count' until 'remaining' is 0. The
 * server returns at most 4096 entries a call, so 'count' may be less than 'max' while 'remaining'
 * is not 0; 'max' 0 gives the number of entries in 'remaining', and 'entries' may then be NULL.
 *
 * Names added, removed or renamed between two calls shift the offsets. Pass 'version' 0 on the
 * first call: it is set to the version of the pool's names, and a later call given that version
 * fails with -ESTALE once the names have changed, so the caller can start over. The size of an
 * entry is the size that xnvme_usfs_stat() gives for the name.
 *
 * @param s The session
 * @param directory The directory, "" for the top
 * @param offset The number of entries to skip
 * @param[out] entries The entries, as many as 'count'
 * @param max The number of entries that 'entries' has room for
 * @param[out] count Set to the number of entries written
 * @param[out] remaining Set to the number of entries after those written
 * @param[in,out] version 0, or the version a previous call set
 *
 * @return 0 on success, -ENOENT where there is no such directory, -ESTALE where the names changed
 * since 'version', or another negative errno
 *
 * @nullable entries
 * @len entries max
 * @len entries count
 * @errno
 */
int
xnvme_usfs_list(struct xnvme_usfs_session *s, const char *directory, uint64_t offset,
	      struct xnvme_usfs_entry *entries, uint32_t max, uint32_t *count, uint64_t *remaining,
	      uint64_t *version);
/**
 * Makes the directory 'name'; 0 also where the directory exists
 *
 * @param s The session
 * @param name The name of the directory in the pool
 *
 * @return 0 on success, -EEXIST where 'name' is a file, or another negative errno
 *
 * @errno
 */
int
xnvme_usfs_mkdir(struct xnvme_usfs_session *s, const char *name);
/**
 * Removes the directory 'name' and every file and directory under it; -EBUSY where one of the
 * files is open through another session, of this process or of another
 *
 * @param s The session
 * @param name The name of the directory in the pool
 *
 * @return 0 on success, -EBUSY where one of the files is open through another session, or another
 * negative errno
 *
 * @errno
 */
int
xnvme_usfs_rmdir(struct xnvme_usfs_session *s, const char *name);
/**
 * Removes the file 'name'; -EBUSY where the file is open through another session, of this process
 * or of another
 *
 * @param s The session
 * @param name The name of the file in the pool
 *
 * @return 0 on success, -EBUSY where the file is open through another session, or another negative
 * errno
 *
 * @errno
 */
int
xnvme_usfs_remove(struct xnvme_usfs_session *s, const char *name);
/**
 * Renames the file 'from' to 'to'; a file this process has open under 'from' is then 'to'
 *
 * @param s The session
 * @param from The name the file has
 * @param to The name the file gets
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_rename(struct xnvme_usfs_session *s, const char *from, const char *to);
/**
 * Fills 'info' with the pool as its server holds it
 *
 * @param s The session
 * @param[out] info The pool
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_info(struct xnvme_usfs_session *s, struct xnvme_usfs_info *info);
/**
 * Fills 'cache' with the pool's cache as this process uses it
 *
 * @param s The session
 * @param[out] cache The cache
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_cache(struct xnvme_usfs_session *s, struct xnvme_usfs_cache *cache);

/**
 * Fills 'members' with the pool's members, from the 'offset'th on, in the order of the pool
 *
 * As xnvme_usfs_list() pages a directory; the members do not change while the pool is served, so
 * there is no version. xnvme_usfs_info() gives their number as 'nmembers'.
 *
 * @param s The session
 * @param offset The number of members to skip
 * @param[out] members The members, as many as 'count'
 * @param max The number of members that 'members' has room for
 * @param[out] count Set to the number of members written
 * @param[out] remaining Set to the number of members after those written
 *
 * @return 0 on success, a negative errno on failure
 *
 * @nullable members
 * @len members max
 * @len members count
 * @errno
 */
int
xnvme_usfs_members(struct xnvme_usfs_session *s, uint64_t offset, struct xnvme_usfs_member *members,
		 uint32_t max, uint32_t *count, uint64_t *remaining);

/**
 * Makes a request, which a submit starts, and may start again once the request is done
 *
 * @param[out] r Set to the request, for xnvme_usfs_req_free() to free, or to NULL where the call
 * fails
 *
 * @return 0 on success, -ENOMEM where there is no memory, -EINVAL where 'r' is NULL
 *
 * @errno
 */
int
xnvme_usfs_req_new(struct xnvme_usfs_req **r);
/**
 * Frees 'r', which must be done, or never submitted
 *
 * @param r The request, NULL is ignored
 *
 * @nullable r
 * @destroys r
 */
void
xnvme_usfs_req_free(struct xnvme_usfs_req *r);
/**
 * Starts a read ('write' 0) or a write; a read's buffer must stay valid until the request is done
 *
 * The request is done once xnvme_usfs_poll() sets 'done' to 1 or xnvme_usfs_wait() returns. It must
 * be done before it is submitted again or freed, before xnvme_usfs_close() of 'f', and before
 * xnvme_usfs_disconnect() of the session. A request that could not be started is done, and
 * xnvme_usfs_wait() returns why.
 *
 * @param f The file
 * @param r The request, which is done or was never submitted
 * @param write 0 for a read, anything else for a write
 * @param buf Where the bytes of a read go, once the request is done, or the bytes of a write
 * @param nbytes The number of bytes to read or write
 * @param offset Where in the file the read or write starts
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_submit(struct xnvme_usfs_file *f, struct xnvme_usfs_req *r, int write, void *buf,
		uint64_t nbytes, uint64_t offset);
/**
 * The largest logical block size of the pool's members, which a direct read's offset and length are
 * multiples of
 *
 * @param s The session
 *
 * @return The logical block size in bytes
 */
uint32_t
xnvme_usfs_lba_size(struct xnvme_usfs_session *s);
/**
 * Allocates 'nbytes' bytes of memory that the drives transfer data to and from directly, from the
 * HOMI serving the pool, for xnvme_usfs_dma_free() to free; NULL with errno set where there is none
 *
 * @param s The session
 * @param nbytes The number of bytes
 *
 * @return The memory, NULL with errno set where there is none
 *
 * @nullable return
 */
void *
xnvme_usfs_dma_alloc(struct xnvme_usfs_session *s, uint64_t nbytes);
/**
 * Frees 'p', memory that xnvme_usfs_dma_alloc() returned for 's'
 *
 * @param s The session
 * @param p The memory
 */
void
xnvme_usfs_dma_free(struct xnvme_usfs_session *s, void *p);
/**
 * Registers the dma-buf 'fd', for example memory of a GPU, as a destination of direct reads. The
 * caller reserves a range of addresses of the dma-buf's size at 'vaddr', with an mmap of
 * PROT_NONE, and never reads or writes through it; xnvme_usfs_submit_direct() takes an address in
 * that range for the corresponding byte of the dma-buf. 'kind' says what the dma-buf holds, since
 * an exporter such as a DRM driver exports system memory and device memory alike; xNVMe returns
 * -EINVAL where the exporter is known to export the other kind. Returns -ENOTSUP where xnvme usfs
 * was built with an xNVMe that does not register dma-bufs. The fd may be closed after the call;
 * unregister before the exporter frees the memory.
 *
 * @param s The session
 * @param fd The dma-buf
 * @param vaddr The start of the range of addresses reserved for the dma-buf
 * @param kind XNVME_USFS_MEM_HOST or XNVME_USFS_MEM_DEVICE
 *
 * @return 0 on success, -ENOTSUP where the xNVMe built in registers no dma-bufs, or another
 * negative errno
 *
 * @errno
 */
int
xnvme_usfs_register_dmabuf(struct xnvme_usfs_session *s, int fd, void *vaddr, uint32_t kind);
/**
 * Ends the registration that xnvme_usfs_register_dmabuf() made under 'vaddr'
 *
 * @param s The session
 * @param vaddr The start of the range of addresses, as given when registering
 *
 * @return 0 on success, -ENOTSUP where the xNVMe built in registers no dma-bufs, or another
 * negative errno
 *
 * @errno
 */
int
xnvme_usfs_unregister_dmabuf(struct xnvme_usfs_session *s, void *vaddr);
/**
 * Starts a read directly into 'dma', memory from xnvme_usfs_dma_alloc() or of a registered dma-buf;
 * the CPU neither reads nor writes the bytes. The range must be whole blocks that the file has on
 * the drives, with no hole and no appends held in memory, else the request fails with -EINVAL.
 * Where the file ends inside the last block, the rest of that block is what the drive holds, which
 * need not be zeros.
 *
 * @param f The file
 * @param r The request, which is done or was never submitted
 * @param dma Where the blocks are read to, once the request is done
 * @param nbytes The number of bytes to read, a multiple of xnvme_usfs_lba_size()
 * @param offset Where in the file the read starts, a multiple of xnvme_usfs_lba_size()
 *
 * @return 0 on success, a negative errno on failure
 *
 * @errno
 */
int
xnvme_usfs_submit_direct(struct xnvme_usfs_file *f, struct xnvme_usfs_req *r, void *dma, uint64_t nbytes,
		       uint64_t offset);
/**
 * Reaps completions without waiting, and says whether the request is done
 *
 * @param r The request
 * @param[out] done Set to 1 when the request is done, to 0 when not
 *
 * @return 0 on success, a negative errno where reaping failed, -EINVAL where 'done' is NULL
 *
 * @errno
 */
int
xnvme_usfs_poll(struct xnvme_usfs_req *r, int *done);
/**
 * Waits until the request is done, and returns the number of bytes moved, or a negative errno
 *
 * @param r The request
 *
 * @return The number of bytes moved, or a negative errno
 *
 * @errno
 */
ssize_t
xnvme_usfs_wait(struct xnvme_usfs_req *r);

#ifdef __cplusplus
}
#endif

#endif
