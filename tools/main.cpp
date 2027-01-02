// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// xnvme-usfs: formats a pool, and serves its metadata to the engines' adapters on a Unix socket; 'xnvme usfs' runs it.
// Called as mkfs.xnvme-usfs or mount.xnvme-usfs, it takes the command lines mkfs(8) and mount(8) pass their helpers.

#include "server.hpp"

#include "cache.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace xnvme_usfs;

extern "C" int xnvme_usfs_cp_main(int argc, char **argv);

static volatile sig_atomic_t stopping = 0;

static void OnSignal(int) {
	stopping = 1;
}

struct Args {
	std::string command;
	std::string pool;
	std::vector<std::string> members;
	Access access;
	std::string socket;
	uint64_t block_size = DEFAULT_BLOCK_SIZE;
	bool overwrite = false;
	bool trace = false;
	std::string view;
	//! The bytes of the pool's cache, 0 for none
	uint64_t cache_size = 0;
	//! A read of more bytes misses the cache without filling it; 0 where every read fills it
	uint64_t cache_fill_max = Cache::DEFAULT_FILL_MAX;
	//! Serve returns when the view is unmounted. ParseMount sets it, for the daemon that mount.xnvme-usfs starts.
	bool stop_with_view = false;
};

//! Prints the usage and exits: asked for with --help, to stdout and 0; for a command line not understood, to stderr
//! and 64.
[[noreturn]] static void Usage(bool asked = false) {
	fprintf(asked ? stdout : stderr,
	        "usage: xnvme usfs mkfs  --pool NAME --member MEMBER... ACCESS [--block-size BYTES] [--overwrite]\n"
	        "       xnvme usfs serve --pool NAME --member MEMBER... ACCESS [--socket PATH] [--view DIR]\n"
	        "                        [--cache-size BYTES [--cache-fill-max BYTES]] [--trace]\n"
	        "       xnvme usfs info  --pool NAME --member MEMBER... ACCESS\n"
	        "       xnvme usfs cp POOL in LOCAL NAME | xnvme usfs cp POOL out NAME LOCAL\n"
	        "       xnvme usfs drop-cache POOL\n"
	        "       mkfs.xnvme-usfs [-L NAME] [-b BLOCK_SIZE] [-f] [-H N] MEMBER...\n"
	        "       mount.xnvme-usfs MEMBER DIR [-o homi=N,socket=PATH,cache=BYTES,cache_fill_max=BYTES,trace]\n"
	        "members are controllers held by 'homi serve' under the HOMI id N, or partition K of a controller's\n"
	        "GPT as BDF/pK, of type a04faa88-135a-4457-b8f6-db8bbaf344b8; sizes take a K, M, G or T suffix; the\n"
	        "socket defaults to /run/xnvme-usfs/NAME.sock; the HOMI id to XNVME_USFS_HOMI_ID. ACCESS is --homi-id N, or\n"
	        "--backend io_uring, io_uring_direct or io_uring_cmd with members a namespace's block device, or its\n"
	        "character device for io_uring_cmd, through the kernel's nvme driver; the backend defaults to\n"
	        "XNVME_USFS_BACKEND, else upcie; --cache-size makes a cache of the pool's data that every client of the\n"
	        "server reads through, and the server has none without it; a read of more than --cache-fill-max bytes,\n"
	        "128K by default, reads past the cache without filling it, and with 0 every read fills it\n");
	exit(asked ? 0 : 64);
}

static uint64_t ParseSize(const char *s) {
	char *end = nullptr;
	errno = 0;
	unsigned long long v = strtoull(s, &end, 10);
	if (errno || end == s) {
		Usage();
	}
	switch (*end) {
	case 'T':
		v <<= 10;
		// fall through
	case 'G':
		v <<= 10;
		// fall through
	case 'M':
		v <<= 10;
		// fall through
	case 'K':
		v <<= 10;
		end++;
		break;
	default:
		break;
	}
	if (*end) {
		Usage();
	}
	return v;
}

static uint32_t DefaultHomiId() {
	auto env = getenv("XNVME_USFS_HOMI_ID");
	return env && *env ? uint32_t(strtoul(env, nullptr, 10)) : 0;
}

static void DefaultSocket(Args &a) {
	if (a.socket.empty()) {
		a.socket = "/run/xnvme-usfs/" + a.pool + ".sock";
	}
}

//! mkfs.xnvme-usfs [-L NAME] [-b BLOCK_SIZE] [-f] [-H N] MEMBER...
static Args ParseMkfs(int argc, char **argv) {
	Args a;
	a.command = "mkfs";
	a.pool = "xnvme-usfs";
	a.access.homi_id = DefaultHomiId();
	for (int i = 1; i < argc; i++) {
		std::string opt = argv[i];
		if (opt == "-f") {
			a.overwrite = true;
		} else if ((opt == "-L" || opt == "-b" || opt == "-H") && i + 1 < argc) {
			const char *val = argv[++i];
			if (opt == "-L") {
				a.pool = val;
			} else if (opt == "-b") {
				a.block_size = ParseSize(val);
			} else {
				a.access.homi_id = uint32_t(ParseSize(val));
			}
		} else if (!opt.empty() && opt[0] != '-') {
			a.members.push_back(opt);
		} else {
			Usage();
		}
	}
	if (a.members.empty()) {
		Usage();
	}
	return a;
}

//! mount.xnvme-usfs MEMBER DIR [-sfnv] [-o OPTIONS]: the pool and its other members come from MEMBER's superblock.
static Args ParseMount(int argc, char **argv) {
	Args a;
	a.command = "mount";
	a.access.homi_id = DefaultHomiId();
	a.stop_with_view = true;
	std::vector<std::string> positional;
	for (int i = 1; i < argc; i++) {
		std::string opt = argv[i];
		if (opt == "-o" && i + 1 < argc) {
			std::string list = argv[++i];
			size_t start = 0;
			while (start <= list.size()) {
				auto comma = list.find(',', start);
				auto o = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
				if (o.rfind("homi=", 0) == 0) {
					a.access.homi_id = uint32_t(ParseSize(o.c_str() + 5));
				} else if (o.rfind("socket=", 0) == 0) {
					a.socket = o.substr(7);
				} else if (o.rfind("cache=", 0) == 0) {
					a.cache_size = ParseSize(o.c_str() + 6);
				} else if (o.rfind("cache_fill_max=", 0) == 0) {
					a.cache_fill_max = ParseSize(o.c_str() + 15);
				} else if (o == "trace") {
					a.trace = true;
				}
				// Other options, such as ro, rw and the defaults mount(8) passes, are ignored: the view is read-only
				if (comma == std::string::npos) {
					break;
				}
				start = comma + 1;
			}
		} else if (!opt.empty() && opt[0] == '-') {
			// Ignored: -s, -f, -n, -v, and -t with its type, which mount(8) may pass
			if (opt == "-t" && i + 1 < argc) {
				i++;
			}
		} else {
			positional.push_back(opt);
		}
	}
	if (positional.size() != 2) {
		Usage();
	}
	a.members.push_back(positional[0]);
	a.view = positional[1];
	return a;
}

static Args Parse(int argc, char **argv) {
	auto slash = strrchr(argv[0], '/');
	std::string self = slash ? slash + 1 : argv[0];
	if (self == "mkfs.xnvme-usfs") {
		return ParseMkfs(argc, argv);
	}
	if (self == "mount.xnvme-usfs") {
		return ParseMount(argc, argv);
	}
	if (argc < 2) {
		Usage();
	}
	Args a;
	a.command = argv[1];
	a.access.homi_id = DefaultHomiId();
	for (int i = 2; i < argc; i++) {
		std::string opt = argv[i];
		if (opt == "--overwrite") {
			a.overwrite = true;
			continue;
		}
		if (opt == "--trace") {
			a.trace = true;
			continue;
		}
		if (i + 1 >= argc) {
			Usage();
		}
		const char *val = argv[++i];
		if (opt == "--pool") {
			a.pool = val;
		} else if (opt == "--member") {
			a.members.push_back(val);
		} else if (opt == "--backend") {
			a.access.backend = val;
		} else if (opt == "--homi-id") {
			a.access.homi_id = uint32_t(ParseSize(val));
		} else if (opt == "--socket") {
			a.socket = val;
		} else if (opt == "--view") {
			a.view = val;
		} else if (opt == "--block-size") {
			a.block_size = ParseSize(val);
		} else if (opt == "--cache-size") {
			a.cache_size = ParseSize(val);
		} else if (opt == "--cache-fill-max") {
			a.cache_fill_max = ParseSize(val);
		} else {
			Usage();
		}
	}
	if (a.pool.empty() || a.members.empty()) {
		Usage();
	}
	DefaultSocket(a);
	return a;
}

//! The locks of a drive: the first is the whole drive's, the second, where the name has a partition, the partition's.
//! The names of one drive, such as /dev/nvme0n1, /dev/ng0n1, a link to either and, under the kernel's 'backend', the
//! PCI address, give the same locks.
static std::vector<std::string> LockNames(const std::string &drive, const std::string &backend) {
	auto name = drive;
	std::string partition;
	auto at = name.rfind("/p");
	if (at != std::string::npos && at + 2 < name.size() &&
	    name.find_first_not_of("0123456789", at + 2) == std::string::npos) {
		partition = std::to_string(strtoul(name.c_str() + at + 2, nullptr, 10));
		name.resize(at);
	}
	if (backend != "upcie") {
		name = KernelDevice(name, false);
	}
	char real[PATH_MAX];
	if (name[0] == '/' && realpath(name.c_str(), real)) {
		name = real;
		if (name.compare(0, 7, "/dev/ng") == 0) {
			name = "/dev/nvme" + name.substr(7);
		}
		// The kernel's name of a partition, as /dev/nvme0n1p2, is a directory in that of its drive in sysfs
		auto sys = "/sys/class/block/" + name.substr(name.rfind('/') + 1);
		if (realpath(sys.c_str(), real)) {
			FILE *f = fopen((sys + "/partition").c_str(), "r");
			unsigned n = 0;
			if (f && fscanf(f, "%u", &n) == 1) {
				partition = std::to_string(n);
				std::string parent = real;
				parent.resize(parent.rfind('/'));
				name = "/dev/" + parent.substr(parent.rfind('/') + 1);
			}
			if (f) {
				fclose(f);
			}
		}
	}
	std::replace(name.begin(), name.end(), '/', '-');
	std::vector<std::string> names {name};
	if (!partition.empty()) {
		names.push_back(name + "-p" + partition);
	}
	return names;
}

//! Takes a lock for every drive that a member names, so that two processes never format or serve the same drive, or
//! a drive and a partition of it. A drive under uPCIe is a PCI address, which is no file to lock, so each lock is a
//! file under /run/lock named after the drive. A partition's user holds the drive's lock shared.
static std::vector<int> LockMembers(const std::vector<std::string> &members, const std::string &backend) {
	std::vector<std::string> drives;
	for (auto &m : members) {
		for (auto &d : MemberDrives(m)) {
			if (std::find(drives.begin(), drives.end(), d) != drives.end()) {
				Fail(EINVAL, "xnvme usfs: '%s' is named twice", d.c_str());
			}
			drives.push_back(d);
		}
	}
	std::vector<int> fds;
	for (auto &m : drives) {
		auto names = LockNames(m, backend);
		for (size_t i = 0; i < names.size(); i++) {
			auto path = "/run/lock/xnvme-usfs-" + names[i] + ".lock";
			int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
			if (fd < 0) {
				Fail(errno, "xnvme usfs: cannot open the lock '%s': %s", path.c_str(), strerror(errno));
			}
			if (flock(fd, (i + 1 < names.size() ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
				close(fd);
				Fail(EBUSY, "xnvme usfs: '%s' is in use by another 'xnvme usfs serve'", m.c_str());
			}
			fds.push_back(fd);
		}
	}
	return fds;
}

static int Listen(const std::string &path) {
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (path.size() >= sizeof(addr.sun_path)) {
		Fail(ENAMETOOLONG, "xnvme usfs: socket path '%s' is too long", path.c_str());
	}
	memcpy(addr.sun_path, path.data(), path.size());
	auto slash = path.rfind('/');
	if (slash != std::string::npos && slash > 0) {
		mkdir(path.substr(0, slash).c_str(), 0755);
	}
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		Fail(errno, "xnvme usfs: cannot create a socket: %s", strerror(errno));
	}
	// A socket that accepts a connection has a server. Any other socket at the path was left by a server that exited
	// without removing it, and is replaced.
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
		close(fd);
		Fail(EADDRINUSE, "xnvme usfs: '%s' is already served", path.c_str());
	}
	unlink(path.c_str());
	if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 || listen(fd, 64) != 0) {
		int saved = errno;
		close(fd);
		Fail(saved, "xnvme usfs: cannot listen on '%s': %s", path.c_str(), strerror(saved));
	}
	return fd;
}

static int Serve(const Args &a) {
	auto locks = LockMembers(a.members, a.access.backend);
	Server server(Pool::Open(a.pool, a.members, a.access));
	server.trace = a.trace;
	if (a.cache_size) {
		server.EnableCache(a.cache_size, a.cache_fill_max);
	}
	// The view first, so that it is mounted once the socket is there
	if (!a.view.empty()) {
		server.OpenView(a.view);
	}
	int lfd = Listen(a.socket);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = OnSignal;
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);
	signal(SIGPIPE, SIG_IGN);

	fprintf(stderr, "xnvme-usfs: serving pool '%s' on %s%s%s\n", a.pool.c_str(), a.socket.c_str(),
	        a.view.empty() ? "" : ", viewed at ", a.view.c_str());
	std::vector<int> clients;
	std::vector<uint8_t> request;
	while (!stopping) {
		// The listener, then the view (-1 without one, which poll skips), then the clients
		std::vector<struct pollfd> fds;
		fds.push_back({lfd, POLLIN, 0});
		fds.push_back({server.ViewFd(), POLLIN, 0});
		for (int c : clients) {
			fds.push_back({c, POLLIN, 0});
		}
		if (poll(fds.data(), fds.size(), -1) < 0) {
			if (errno == EINTR) {
				continue;
			}
			fprintf(stderr, "xnvme-usfs: poll: %s\n", strerror(errno));
			break;
		}
		if (fds[1].fd >= 0 && fds[1].revents) {
			server.ServeView();
			if (a.stop_with_view && server.ViewFd() < 0) {
				break;
			}
		}
		std::vector<int> gone;
		for (size_t i = 2; i < fds.size(); i++) {
			if (!fds[i].revents) {
				continue;
			}
			int c = fds[i].fd;
			try {
				if (!RecvFrame(c, request, MAX_REQUEST)) {
					gone.push_back(c);
					continue;
				}
				auto response = server.Handle(c, request);
				if (!response.empty()) {
					SendFrame(c, response);
				}
				int cache = server.TakeCacheFor(c);
				if (cache >= 0) {
					SendFd(c, cache);
				}
			} catch (Error &err) {
				fprintf(stderr, "xnvme-usfs: dropping a client: %s\n", err.what());
				gone.push_back(c);
			}
		}
		for (auto &reply : server.TakeReplies()) {
			try {
				SendFrame(reply.first, reply.second);
			} catch (Error &err) {
				fprintf(stderr, "xnvme-usfs: dropping a client: %s\n", err.what());
				if (std::find(gone.begin(), gone.end(), reply.first) == gone.end()) {
					gone.push_back(reply.first);
				}
			}
		}
		for (int c : gone) {
			server.Disconnect(c);
			close(c);
			clients.erase(std::find(clients.begin(), clients.end(), c));
		}
		if (fds[0].revents & POLLIN) {
			int c = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
			if (c >= 0) {
				// A client that sends part of a request, or does not read its response, is dropped rather than waited for
				struct timeval limit = {1, 0};
				setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
				setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
				server.Connect(c);
				clients.push_back(c);
			}
		}
	}
	for (int c : clients) {
		server.Disconnect(c);
		close(c);
	}
	server.CloseView();
	close(lfd);
	unlink(a.socket.c_str());
	for (int fd : locks) {
		close(fd);
	}
	fprintf(stderr, "xnvme-usfs: stopped\n");
	return 0;
}

static int Mkfs(const Args &a) {
	auto locks = LockMembers(a.members, a.access.backend);
	auto pool = Pool::Format(a.pool, a.members, a.access, a.block_size, a.overwrite);
	for (auto &m : pool->Members()) {
		printf("%s\t%llu\t%llu\n", m.path.c_str(), (unsigned long long)m.size, (unsigned long long)m.blocks);
	}
	for (int fd : locks) {
		close(fd);
	}
	return 0;
}

static int Info(const Args &a) {
	auto pool = Pool::Open(a.pool, a.members, a.access);
	auto table = pool->ReadTable();
	auto &sb = pool->Super();
	printf("pool\t%s\nlayout_version\t%u\nblock_size\t%llu\nslot_size\t%llu\ngeneration\t%llu\n", sb.pool_name.c_str(),
	       sb.layout_version, (unsigned long long)sb.block_size, (unsigned long long)sb.slot_size,
	       (unsigned long long)table.generation);
	for (auto &e : table.entries) {
		printf("%s\t%s\t%llu\t%zu\t%llu\n", e.kind == EntryKind::DIRECTORY ? "dir" : "file", e.name.c_str(),
		       (unsigned long long)e.size, e.extents.size(), (unsigned long long)Blocks(e.extents));
	}
	return 0;
}

//! Forks a daemon that serves the pool of MEMBER and stops when the view is unmounted. Returns once the view is
//! mounted; where the daemon exits first, prints the daemon's log and throws. The daemon reads the superblock, not
//! the calling process, so the calling process opens no xNVMe device before the fork.
static int Mount(Args a) {
	if (ViewMounted(a.view)) {
		Fail(EBUSY, "xnvme usfs: '%s' is already mounted", a.view.c_str());
	}
	int pipefd[2];
	if (pipe2(pipefd, O_CLOEXEC) != 0) {
		Fail(errno, "xnvme usfs: pipe: %s", strerror(errno));
	}
	pid_t pid = fork();
	if (pid < 0) {
		Fail(errno, "xnvme usfs: fork: %s", strerror(errno));
	}
	if (pid == 0) {
		close(pipefd[0]);
		setsid();
		int status = 0;
		try {
			dup2(pipefd[1], STDERR_FILENO);
			auto sb = Pool::Peek(a.members[0], a.access);
			a.pool = sb.pool_name;
			a.members = sb.members;
			DefaultSocket(a);
			// The daemon outlives mount.xnvme-usfs, so it logs to a file, after writing the file's name to the pipe
			mkdir("/run/xnvme-usfs", 0755);
			auto log = "/run/xnvme-usfs/" + a.pool + ".log";
			fprintf(stderr, "log %s\n", log.c_str());
			int logfd = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
			int devnull = open("/dev/null", O_RDWR);
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDOUT_FILENO);
			dup2(logfd >= 0 ? logfd : devnull, STDERR_FILENO);
			close(devnull);
			status = Serve(a);
		} catch (Error &err) {
			fprintf(stderr, "xnvme-usfs: %s\n", err.what());
			status = 1;
		}
		_exit(status);
	}
	close(pipefd[1]);
	std::string log;
	int status = 0;
	while (true) {
		if (waitpid(pid, &status, WNOHANG) == pid) {
			char buf[512];
			ssize_t n;
			while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
				log.append(buf, size_t(n));
			}
			if (log.rfind("log ", 0) == 0) {
				auto path = log.substr(4, log.find('\n') - 4);
				log.erase(0, log.find('\n') + 1);
				if (FILE *f = fopen(path.c_str(), "r")) {
					while (fgets(buf, sizeof(buf), f)) {
						log += buf;
					}
					fclose(f);
				}
			}
			fprintf(stderr, "%s", log.c_str());
			Fail(EIO, "xnvme usfs: the daemon for '%s' stopped before mounting the view", a.members[0].c_str());
		}
		if (ViewMounted(a.view)) {
			close(pipefd[0]);
			return 0;
		}
		usleep(20000);
	}
}

//! Empties the cache of the server of 'pool', as writing 3 to /proc/sys/vm/drop_caches empties the page cache. The
//! server's socket is in XNVME_USFS_SOCKET_DIR, else in /run/xnvme-usfs. Only the socket is used, not the drives.
static int DropCache(const std::string &pool) {
	auto dir = getenv("XNVME_USFS_SOCKET_DIR");
	Client client(std::string(dir && *dir ? dir : "/run/xnvme-usfs") + "/" + pool + ".sock", pool);
	if (client.Pool().cache_fd >= 0) {
		Cache(client.Pool().cache_fd).Clear();
	}
	return 0;
}

int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--help")) {
			Usage(true);
		}
	}
	if (argc >= 2 && !strcmp(argv[1], "cp")) {
		return xnvme_usfs_cp_main(argc - 1, argv + 1);
	}
	if (argc >= 2 && !strcmp(argv[1], "drop-cache")) {
		if (argc != 3) {
			Usage();
		}
		try {
			return DropCache(argv[2]);
		} catch (Error &err) {
			fprintf(stderr, "xnvme-usfs: %s\n", err.what());
			return 1;
		}
	}
	auto a = Parse(argc, argv);
	try {
		if (a.command == "mkfs") {
			return Mkfs(a);
		} else if (a.command == "mount") {
			return Mount(a);
		} else if (a.command == "serve") {
			return Serve(a);
		} else if (a.command == "info") {
			return Info(a);
		}
	} catch (Error &err) {
		fprintf(stderr, "xnvme-usfs: %s\n", err.what());
		return 1;
	}
	Usage();
}
