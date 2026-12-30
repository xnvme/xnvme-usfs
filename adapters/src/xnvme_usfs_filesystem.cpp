// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: MIT

#include "xnvme_usfs_filesystem.hpp"

#include "write_behind.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/timestamp.hpp"

#include <cerrno>

namespace duckdb {
namespace xnvme_usfs {

XnvmeUsfsPath XnvmeUsfsPath::Parse(const string &path) {
	if (!StringUtil::StartsWith(path, PREFIX)) {
		throw InvalidInputException("xnvme usfs: '%s' is not an xnvme-usfs:// path", path);
	}
	auto rest = path.substr(strlen(PREFIX));
	auto slash = rest.find('/');
	XnvmeUsfsPath p;
	p.pool = slash == string::npos ? rest : rest.substr(0, slash);
	if (p.pool.empty()) {
		throw InvalidInputException("xnvme usfs: '%s' names no pool", path);
	}
	if (slash != string::npos) {
		// Joined paths may carry doubled or trailing slashes; the pool's names have neither.
		for (auto c : rest.substr(slash + 1)) {
			if (c == '/' && (p.name.empty() || p.name.back() == '/')) {
				continue;
			}
			p.name += c;
		}
		if (!p.name.empty() && p.name.back() == '/') {
			p.name.pop_back();
		}
	}
	return p;
}

XnvmeUsfsFileHandle::XnvmeUsfsFileHandle(FileSystem &fs, const string &path, FileOpenFlags flags,
                                         std::shared_ptr<::xnvme::fs::File> file_p)
    : FileHandle(fs, path, flags), file(std::move(file_p)), behind(WritesBehind(path)) {
}

XnvmeUsfsFileHandle::~XnvmeUsfsFileHandle() {
	try {
		XnvmeUsfsFileHandle::Close();
	} catch (...) { // NOLINT: a destructor cannot report; DuckDB closes explicitly where it can
	}
}

void XnvmeUsfsFileHandle::Close() {
	auto closing = std::move(file);
	// A write behind holds the file as well, and closes it when the last one is reaped
	if (closing && closing.use_count() == 1) {
		try {
			closing->Close();
		} catch (std::system_error &err) {
			throw IOException("%s", err.what());
		}
	}
}

static XnvmeUsfsFileHandle &Handle(FileHandle &handle) {
	auto &h = handle.Cast<XnvmeUsfsFileHandle>();
	if (!h.file) {
		throw IOException("xnvme usfs: '%s' is closed", h.path);
	}
	return h;
}

bool XnvmeUsfsFileSystem::CanHandleFile(const string &fpath) {
	return StringUtil::StartsWith(fpath, PREFIX);
}

unique_ptr<FileHandle> XnvmeUsfsFileSystem::OpenFile(const string &path, FileOpenFlags flags,
                                                     optional_ptr<FileOpener> opener) {
	if (flags.Compression() != FileCompressionType::UNCOMPRESSED &&
	    flags.Compression() != FileCompressionType::AUTO_DETECT) {
		throw NotImplementedException("xnvme usfs: compressed files are not supported: '%s'", path);
	}
	Reap(false);
	auto p = XnvmeUsfsPath::Parse(path);
	auto session = GetSession(p.pool, opener);
	if (flags.ReturnNullIfExists() || flags.ReturnNullIfNotExists()) {
		try {
			auto kind = session->Stat(p.name).kind;
			if (flags.ReturnNullIfExists() && kind != 0) {
				return nullptr;
			}
			if (flags.ReturnNullIfNotExists() && kind == 0) {
				return nullptr;
			}
		} catch (std::system_error &err) {
			Raise(err);
		}
	}
	::xnvme_usfs_open_opts opts = {};
	opts.create = flags.CreateFileIfNotExists() || flags.OverwriteExistingFile() || flags.ExclusiveCreate();
	opts.truncate = flags.OverwriteExistingFile();
	opts.exclusive = flags.ExclusiveCreate();
	// Direct I/O, which on a local file system bypasses the page cache, bypasses the pool's cache
	opts.uncached = flags.DirectIO();
	std::shared_ptr<::xnvme::fs::File> file;
	try {
		file = session->Open(p.name, opts);
		if (opts.truncate) {
			Truncated(*file, 0);
		}
	} catch (std::system_error &err) {
		Raise(err);
	}
	return make_uniq<XnvmeUsfsFileHandle>(*this, path, flags, std::move(file));
}

void XnvmeUsfsFileSystem::Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) {
	Reap(false);
	auto &h = Handle(handle);
	idx_t got;
	try {
		if (h.behind) {
			Overlay overlay(*h.file, idx_t(nr_bytes), location);
			got = h.file->Read(buffer, idx_t(nr_bytes), location);
			overlay.Apply(buffer);
		} else {
			got = h.file->Read(buffer, idx_t(nr_bytes), location);
		}
	} catch (std::system_error &err) {
		Raise(err);
	}
	if (got < idx_t(nr_bytes)) {
		throw IOException("xnvme usfs: read of %llu bytes at %llu is past the end of '%s' (%llu bytes)", nr_bytes,
		                  location, h.path, h.file->Size());
	}
}

void XnvmeUsfsFileSystem::Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) {
	Reap(false);
	auto &h = Handle(handle);
	try {
		if (h.behind) {
			WriteBehind(h.file, buffer, idx_t(nr_bytes), location);
		} else {
			h.file->Write(buffer, idx_t(nr_bytes), location);
		}
	} catch (std::system_error &err) {
		Raise(err);
	}
}

int64_t XnvmeUsfsFileSystem::Read(FileHandle &handle, void *buffer, int64_t nr_bytes) {
	auto &h = Handle(handle);
	auto size = h.file->Size();
	auto n = h.position >= size ? 0 : MinValue<idx_t>(idx_t(nr_bytes), size - h.position);
	if (n > 0) {
		try {
			h.file->Read(buffer, n, h.position);
		} catch (std::system_error &err) {
			Raise(err);
		}
		h.position += n;
	}
	return int64_t(n);
}

int64_t XnvmeUsfsFileSystem::Write(FileHandle &handle, void *buffer, int64_t nr_bytes) {
	auto &h = Handle(handle);
	if (h.flags.OpenForAppending()) {
		h.position = h.file->Size();
	}
	try {
		h.file->Write(buffer, idx_t(nr_bytes), h.position);
	} catch (std::system_error &err) {
		Raise(err);
	}
	h.position += idx_t(nr_bytes);
	return nr_bytes;
}

int64_t XnvmeUsfsFileSystem::GetFileSize(FileHandle &handle) {
	return int64_t(Handle(handle).file->Size());
}

timestamp_t XnvmeUsfsFileSystem::GetLastModifiedTime(FileHandle &handle) {
	// The pool keeps no times; a constant tells a cache that nothing changed behind its back, which holds while
	// one client owns the file.
	return Timestamp::FromEpochSeconds(0);
}

FileType XnvmeUsfsFileSystem::GetFileType(FileHandle &handle) {
	return FileType::FILE_TYPE_REGULAR;
}

FileMetadata XnvmeUsfsFileSystem::Stats(FileHandle &handle) {
	FileMetadata meta;
	meta.file_size = GetFileSize(handle);
	meta.last_modification_time = GetLastModifiedTime(handle);
	meta.file_type = FileType::FILE_TYPE_REGULAR;
	return meta;
}

void XnvmeUsfsFileSystem::Truncate(FileHandle &handle, int64_t new_size) {
	auto &h = Handle(handle);
	if (h.behind) {
		Reap(true);
		// Extents a truncate releases go to other files, so none is released while a write of another thread may
		// still land in it; the space comes back when the temporary file is removed
		if (idx_t(new_size) < h.file->Size() && InFlightPast(*h.file, idx_t(new_size))) {
			return;
		}
	}
	try {
		h.file->Truncate(idx_t(new_size));
		Truncated(*h.file, idx_t(new_size));
	} catch (std::system_error &err) {
		Raise(err);
	}
}

void XnvmeUsfsFileSystem::FileSync(FileHandle &handle) {
	Reap(true);
	try {
		Handle(handle).file->Sync();
	} catch (std::system_error &err) {
		Raise(err);
	}
}

void XnvmeUsfsFileSystem::Seek(FileHandle &handle, idx_t location) {
	Handle(handle).position = location;
}

void XnvmeUsfsFileSystem::Reset(FileHandle &handle) {
	Handle(handle).position = 0;
}

idx_t XnvmeUsfsFileSystem::SeekPosition(FileHandle &handle) {
	return Handle(handle).position;
}

struct xnvme_usfs_stat XnvmeUsfsFileSystem::StatPath(const string &path, optional_ptr<FileOpener> opener) {
	auto p = XnvmeUsfsPath::Parse(path);
	try {
		return GetSession(p.pool, opener)->Stat(p.name);
	} catch (std::system_error &err) {
		Raise(err);
	}
}

bool XnvmeUsfsFileSystem::FileExists(const string &filename, optional_ptr<FileOpener> opener) {
	return StatPath(filename, opener).kind == XNVME_USFS_KIND_FILE;
}

bool XnvmeUsfsFileSystem::DirectoryExists(const string &directory, optional_ptr<FileOpener> opener) {
	return StatPath(directory, opener).kind == XNVME_USFS_KIND_DIRECTORY;
}

void XnvmeUsfsFileSystem::CreateDirectory(const string &directory, optional_ptr<FileOpener> opener) {
	auto p = XnvmeUsfsPath::Parse(directory);
	if (p.name.empty()) {
		return;
	}
	try {
		GetSession(p.pool, opener)->Mkdir(p.name);
	} catch (std::system_error &err) {
		Raise(err);
	}
}

void XnvmeUsfsFileSystem::RemoveDirectory(const string &directory, optional_ptr<FileOpener> opener) {
	auto p = XnvmeUsfsPath::Parse(directory);
	try {
		GetSession(p.pool, opener)->Rmdir(p.name);
	} catch (std::system_error &err) {
		Raise(err);
	}
}

bool XnvmeUsfsFileSystem::ListFiles(const string &directory, const std::function<void(const string &, bool)> &callback,
                                    FileOpener *opener) {
	auto p = XnvmeUsfsPath::Parse(directory);
	std::vector<::xnvme::fs::Entry> entries;
	try {
		entries = GetSession(p.pool, opener)->List(p.name);
	} catch (std::system_error &err) {
		if (err.code().value() == ENOENT) {
			return false;
		}
		Raise(err);
	}
	for (auto &e : entries) {
		callback(e.name, e.directory);
	}
	return true;
}

void XnvmeUsfsFileSystem::MoveFile(const string &source, const string &target, optional_ptr<FileOpener> opener) {
	auto from = XnvmeUsfsPath::Parse(source);
	auto to = XnvmeUsfsPath::Parse(target);
	if (from.pool != to.pool) {
		throw IOException("xnvme usfs: cannot move '%s' to another pool, '%s'", source, target);
	}
	auto session = GetSession(from.pool, opener);
	try {
		session->Rename(from.name, to.name);
	} catch (std::system_error &err) {
		Raise(err);
	}
}

void XnvmeUsfsFileSystem::RemoveFile(const string &filename, optional_ptr<FileOpener> opener) {
	auto p = XnvmeUsfsPath::Parse(filename);
	auto session = GetSession(p.pool, opener);
	try {
		session->Remove(p.name);
	} catch (std::system_error &err) {
		Raise(err);
	}
}

bool XnvmeUsfsFileSystem::TryRemoveFile(const string &filename, optional_ptr<FileOpener> opener) {
	auto p = XnvmeUsfsPath::Parse(filename);
	auto session = GetSession(p.pool, opener);
	try {
		session->Remove(p.name);
	} catch (std::system_error &err) {
		if (err.code().value() == ENOENT) {
			return false;
		}
		Raise(err);
	}
	return true;
}

vector<OpenFileInfo> XnvmeUsfsFileSystem::Glob(const string &path, FileOpener *opener) {
	if (HasGlob(path)) {
		throw NotImplementedException("xnvme usfs: globs are not supported: '%s'", path);
	}
	vector<OpenFileInfo> result;
	if (FileExists(path, opener)) {
		result.emplace_back(path);
	}
	return result;
}

} // namespace xnvme_usfs
} // namespace duckdb
