// POSIX platform layer for dexter

#define _POSIX_C_SOURCE 200809L  // NOLINT: feature-test macro
#define _DEFAULT_SOURCE          // NOLINT: feature-test macro, d_type in struct dirent

#include "dexter.c"

#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h> // rename
#include <stdlib.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

// every primitive below is a stateless syscall, so there is no state to hold
// yet; it grows when one needs a handle or a flag of its own
struct Os {
	int unused;
};

typedef struct {
	void (*fn)(Worker *);
	Worker *ws;
} ParallelArg;

// the one place errno becomes a clause, with a code for the refusals the core
// has to tell apart
static OsError
err_of(int err)
{
	OsError ret = { .code = OS_ERR_FAIL }; // every errno here is a refusal
	switch (err) {
	case ENOENT:
		ret.text = S("no such file or directory");
		ret.code = OS_ERR_MISSING;
		break;
	case ENOTDIR:      ret.text = S("not a directory"); break;
	case EISDIR:       ret.text = S("is a directory"); break;
	case EACCES:       ret.text = S("permission denied"); break;
	case EPERM:        ret.text = S("operation not permitted"); break;
	case EEXIST:       ret.text = S("already exists"); break;
	case ENOSPC:       ret.text = S("no space left"); break;
	case EROFS:        ret.text = S("read-only filesystem"); break;
	case ENAMETOOLONG: ret.text = S("file name too long"); break;
	case ELOOP:        ret.text = S("too many levels of symbolic links"); break;
	case EMFILE:       ret.text = S("too many open files"); break;
	case ENFILE:       ret.text = S("too many open files in system"); break;
	case EXDEV:        ret.text = S("cross-device link"); break;
	case EBADF:        ret.text = S("bad file descriptor"); break;
	default:           ret.text = S("file operation failed"); break;
	}
	return ret;
}

_Noreturn static void
oom(void)
{
	Str msg = S("dexter: out of memory\n");
	ssize_t _ = write(2, msg.s, CAST(size_t, msg.len));
	UNUSED(_);
	_exit(1);
}

//// seam

static OsFile
os_read_file(Os *os, Arena *a, Str path)
{
	UNUSED(os);
	OsFile ret = {0};
	// the platform is the only place that builds a NUL terminated string; a
	// by-value copy of the arena holds that scratch. `cpath` must not be used
	// after the first allocation from `a`, which overwrites the same bytes.
	Arena scratch = *a;
	char *cpath = str_to_cstr(path, &scratch);
	// O_NONBLOCK so that opening somebody's FIFO cannot block us; a regular
	// file ignores it
	int fd = open(cpath, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		ret.err = err_of(errno);
		return ret;
	}
	struct stat st;
	if (fstat(fd, &st) != 0) {
		ret.err = err_of(errno);
		close(fd);
		return ret;
	}
	if (!S_ISREG(st.st_mode)) {
		ret.err = err_fail(S("not a regular file"));
		close(fd);
		return ret;
	}
	if ((u64)st.st_size > (u64)(a->end - a->beg)) {
		ret.err = err_fail(S("file too large")); // the arena's free space is the only limit
		close(fd);
		return ret;
	}
	Size size = CAST(Size, st.st_size);
	u8 *buf = arena_array(a, u8, size);
	Size cur = 0;
	while (cur < size) {
		ssize_t n = read(fd, buf + cur, CAST(size_t, size - cur));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			ret.err = n < 0 ? err_of(errno) : err_fail(S("cannot read the file")); // an error, or a file that shrank
			break;
		}
		cur += n;
	}
	close(fd);
	if (!err_ok(ret.err)) {
		return ret;
	}
	ret.text = (Str){ buf, cur };
	return ret;
}

static OsRead
os_read(Os *os, iptr fd, u8 *buf, Size len)
{
	UNUSED(os);
	ASSERT(len > 0);
	OsRead ret = {0};
	ssize_t n;
	do {
		n = read(CAST(int, fd), buf, CAST(size_t, len));
	} while (n < 0 && errno == EINTR);
	if (n < 0) {
		ret.err = errno == EAGAIN
			? (OsError){ OS_ERR_WOULDBLOCK, S("would block") }
			: err_of(errno);
	} else {
		ret.s = (Str){ buf, n }; // n == 0 is EOF, a prefix of buf
	}
	return ret;
}

static u8
file_kind(mode_t m)
{
	return S_ISREG(m) ? OS_FILE : S_ISDIR(m) ? OS_DIR : OS_OTHER;
}

static OsStat
os_stat(Os *os, Str path, OsStatFlags flags, Arena scratch)
{
	UNUSED(os);
	OsStat ret = {0};
	struct stat st;
	char *cpath = str_to_cstr(path, &scratch);
	int status = flags & OS_STAT_FOLLOW ? stat(cpath, &st) : lstat(cpath, &st);
	if (status != 0) {
		ret.err = err_of(errno);
		return ret;
	}
	ret.size = CAST(i64, st.st_size);
	ret.mtime_ns = CAST(i64, st.st_mtim.tv_sec) * 1000000000
		+ CAST(i64, st.st_mtim.tv_nsec);
	ret.kind = file_kind(st.st_mode); // symlinks are OS_OTHER unless FOLLOW was requested
	return ret;
}

static OsListing
os_listing(Os *os, Arena *a, Str path)
{
	UNUSED(os);
	OsListing ret = {0};
	Arena scratch = *a;
	int fd = open(str_to_cstr(path, &scratch),
		O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		ret.err = err_of(errno);
		return ret;
	}
	DIR *dir = fdopendir(fd);
	if (!dir) {
		int err = errno;
		close(fd);
		ret.err = err_of(err);
		return ret;
	}
	for (;;) {
		errno = 0;
		struct dirent *de = readdir(dir);
		if (!de) {
			if (errno != 0) {
				ret.err = err_of(errno);
				break; // whatever was collected stays arena-owned and ignored
			}
			break;
		}
		Str name = str_from_cstr(de->d_name);
		if (str_eq(name, S(".")) || str_eq(name, S(".."))) {
			continue;
		}
		u8 kind;
		if (de->d_type == DT_UNKNOWN) {
			struct stat st;
			if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
				ret.err = err_of(errno);
				break;
			}
			kind = file_kind(st.st_mode);
		} else if (de->d_type == DT_REG) {
			kind = OS_FILE;
		} else if (de->d_type == DT_DIR) {
			kind = OS_DIR;
		} else {
			kind = OS_OTHER;
		}
		Str copy = str_dup(a, name);
		*vec_push(&ret, a) = (OsEnt){ .name = copy, .kind = kind };
	}
	closedir(dir);
	return ret;
}

static OsFd
os_create(Os *os, Str path, Arena scratch)
{
	UNUSED(os);
	int fd = open(str_to_cstr(path, &scratch),
		O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		return (OsFd){ .err = err_of(errno) };
	}
	return (OsFd){ .fd = CAST(iptr, fd) };
}

static OsError
os_write(Os *os, iptr fd, u8 *buf, Size len)
{
	UNUSED(os);
	for (Size cur = 0; cur < len;) {
		ssize_t w = write(CAST(int, fd), buf + cur, CAST(size_t, len - cur));
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			return err_of(errno);
		}
		if (w == 0) {
			return err_fail(S("write made no progress"));
		}
		cur += w;
	}
	return (OsError){0};
}

static OsError
os_close(Os *os, iptr fd)
{
	UNUSED(os);
	if (close(CAST(int, fd)) != 0) {
		return err_of(errno);
	}
	return (OsError){0};
}

static OsError
os_rename(Os *os, Str from, Str to, Arena scratch)
{
	UNUSED(os);
	char *cfrom = str_to_cstr(from, &scratch);
	char *cto = str_to_cstr(to, &scratch);
	if (rename(cfrom, cto) != 0) {
		return err_of(errno);
	}
	return (OsError){0};
}

static OsError
os_unlink(Os *os, Str path, Arena scratch)
{
	UNUSED(os);
	if (unlink(str_to_cstr(path, &scratch)) != 0) {
		return err_of(errno);
	}
	return (OsError){0};
}

static OsError
os_mkdir(Os *os, Str path, Arena scratch)
{
	UNUSED(os);
	char *cpath = str_to_cstr(path, &scratch);
	if (mkdir(cpath, 0700) != 0) {
		if (errno != EEXIST) {
			return err_of(errno);
		}
		struct stat st;
		if (lstat(cpath, &st) != 0 || !S_ISDIR(st.st_mode)) {
			return err_fail(S("a non-directory is in the way"));
		}
	}
	return (OsError){0};
}

static OsSpawn
os_spawn(Os *os, Arena *a, Str *argv, Size nargs)
{
	UNUSED(os);
	OsSpawn ret = {0};
	bool spawned = false;
	int fd = -1;
	pid_t pid = -1;
	if (nargs == 0) {
		ret.err = err_fail(S("empty argv"));
	}

	// the child's argv only has to live until posix_spawnp returns, so it is
	// built in a copy of the arena and `a` keeps its front for the output
	Arena scratch = *a;
	if (err_ok(ret.err)) {
		char **cargv = arena_array(&scratch, char *, nargs + 1);
		for (Size i = 0; i < nargs; ++i) {
			cargv[i] = str_to_cstr(argv[i], &scratch);
		}
		cargv[nargs] = NULL;

		// one checklist: each step runs only if the ones before it worked,
		// and `e` holds the first error
		posix_spawn_file_actions_t actions;
		int pipefd[2] = { -1, -1 };
		int e = posix_spawn_file_actions_init(&actions);
		bool have_actions = e == 0;

		e = e ? e : (pipe(pipefd) == 0 ? 0 : errno); // NOLINT(android-cloexec-pipe): pipe is appropriate here, we don't want CLOEXEC
		e = e ? e : posix_spawn_file_actions_adddup2(&actions, pipefd[1], 1);
		e = e ? e : posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
		e = e ? e : posix_spawn_file_actions_addclose(&actions, pipefd[0]);
		e = e ? e : posix_spawn_file_actions_addclose(&actions, pipefd[1]);
		e = e ? e : posix_spawnp(&pid, cargv[0], &actions, NULL, cargv, environ);
		spawned = e == 0;

		if (have_actions) {
			posix_spawn_file_actions_destroy(&actions);
		}
		if (pipefd[1] >= 0) {
			close(pipefd[1]);
		}
		if (e != 0) {
			ret.err = err_of(e);
			if (pipefd[0] >= 0) {
				close(pipefd[0]);
			}
		} else {
			fd = pipefd[0];
		}
	}

	u8 *buf = NULL;
	Size len = 0;
	if (err_ok(ret.err)) {
		// the whole free arena in one buffer, rewound to fit the output;
		// free space is the only limit, as in os_read_file
		Size cap = a->end - a->beg;
		buf = arena_array(a, u8, cap);
		for (;;) {
			if (len == cap) {
				// full: an exactly-filled arena would leave the caller no space
				ret.err = err_fail(S("output too large"));
				break;
			}
			ssize_t n = read(fd, buf + len, CAST(size_t, cap - len));
			if (n < 0 && errno == EINTR) {
				continue;
			}
			if (n < 0) {
				ret.err = err_of(errno);
				break;
			}
			if (n == 0) {
				break;
			}
			len += (Size)n;
		}
		close(fd);
	}

	int status = 0;
	if (err_ok(ret.err)) {
		for (;;) {
			pid_t w = waitpid(pid, &status, 0);
			if (w < 0 && errno == EINTR) {
				continue;
			}
			if (w < 0) {
				ret.err = err_of(errno);
			}
			break;
		}
	} else if (spawned) {
		// a child that ran has to be reaped either way; closing the pipe
		// above is what ends it
		UNUSED(waitpid(pid, NULL, 0));
	}

	if (err_ok(ret.err)) {
		ret.out = (Str){ buf, len };
		if (WIFEXITED(status)) {
			ret.status = CAST(i32, WEXITSTATUS(status));
		} else if (WIFSIGNALED(status)) {
			ret.status = CAST(i32, 128 + WTERMSIG(status));
		} else {
			ret.status = 1;
		}
	}
	if (buf != NULL) {
		arena_rewind(a, err_ok(ret.err) ? buf + len : buf);
	}
	return ret;
}

static OsLock
os_lock(Os *os, Str path, Arena scratch)
{
	UNUSED(os);
	OsLock ret = {0};
	int fd = open(str_to_cstr(path, &scratch), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) {
		ret.err = err_of(errno);
		return ret;
	}
	for (;;) {
		if (flock(fd, LOCK_EX) == 0) {
			break;
		}
		if (errno == EINTR) {
			continue;
		}
		ret.err = err_of(errno);
		close(fd);
		return ret;
	}
	ret.fd = CAST(iptr, fd);
	return ret;
}

static OsSymbol
os_symbol(Os *os, Arena *a, Str lib, Str symbol)
{
	UNUSED(os);
	Arena scratch = *a;
	Str soname = str_cat(&scratch, lib, S(".so")); // POSIX extension; a macOS platform says .dylib here
	char *clib = str_to_cstr(soname, &scratch);
	char *csym = str_to_cstr(symbol, &scratch);
	void *handle = dlopen(clib, RTLD_NOW | RTLD_LOCAL);
	if (handle == NULL) {
		const char *e = dlerror();
		Str text = e != NULL ? str_from_cstr(e) : S("cannot load library");
		// dlerror's text dies at the next dl call; the caller prints it after return
		return (OsSymbol){ .err = { OS_ERR_FAIL, str_dup(a, text) } };
	}
	UNUSED(dlerror()); // clear, so a NULL result below means no such symbol
	void *sym = dlsym(handle, csym);
	if (sym == NULL) {
		const char *e = dlerror();
		Str text = e != NULL ? str_from_cstr(e) : S("no such symbol");
		return (OsSymbol){ .err = { OS_ERR_FAIL, str_dup(a, text) } };
	}
	// never dlclose: a one-shot process, exit reclaims
	return (OsSymbol){ .sym = (iptr)sym };
}

#include "watcher_inotify.c"

static void *
parallel_run(void *argp)
{
	ParallelArg arg = *(ParallelArg *)argp;
	arg.fn(arg.ws);
	return NULL;
}

static void
os_parallel(Os *os, Worker *ws, i32 n, void (*fn)(Worker *))
{
	UNUSED(os);
	ASSERT(n > 0);
	Size nw = n;
	for (Size i = 1; i < nw; ++i) {
		pthread_t th;
		// fn and ws+i ride in the thread's own scratch copy; the trampoline
		// reads them before sync_worker reuses the space per file
		Arena sc = ws[i].scratch;
		ParallelArg *a = arena_item(&sc, ParallelArg);
		*a = (ParallelArg){ .fn = fn, .ws = ws + i };
		if (pthread_create(&th, NULL, parallel_run, a) == 0) {
			ws[i].os_thread_handle = (iptr)th;
		}
	}
	fn(ws); // a slot that could not start is skipped: the shared queue
	// in fn still draws every file on the caller and the started workers
	for (Size i = 1; i < nw; ++i) {
		if (ws[i].os_thread_handle != 0) {
			UNUSED(pthread_join((pthread_t)ws[i].os_thread_handle, NULL));
			ws[i].os_thread_handle = 0;
		}
	}
}

//// startup

// a caller may start us with 0..2 closed; give those numbers /dev/null, so no
// primitive can take them by accident and a report cannot land in a cache file
static void
std_fds(void)
{
	// a session whose client went away must see EPIPE on its sticky Out and
	// exit, not die by SIGPIPE mid-reply (one-shot commands just fail flush)
	UNUSED(signal(SIGPIPE, SIG_IGN));
	// each open takes the lowest free fd, so looping until past 2 fills
	// whichever standard fds are missing; /dev/null is required, so a
	// failed open is fatal rather than leaving a standard fd closed
	int fd;
	while ((fd = open("/dev/null", O_RDWR)) <= 2) { // NOLINT(android-cloexec-open): standard fds are inherited on purpose
		if (fd < 0) {
			abort();
		}
	}
	close(fd);
}

static Str
get_cwd(Arena *a)
{
	// the whole free arena in one call, rewound to fit what was used;
	Size cap = a->end - a->beg;
	char *buf = arena_array(a, char, cap);
	if (!getcwd(buf, CAST(size_t, cap))) {
		arena_rewind(a, (u8 *)buf);
		return (Str){0}; // absent: the caller must not trust a relative path then
	}
	Str ret = str_from_cstr(buf);
	arena_rewind(a, ret.s + ret.len);
	return ret;
}

int
main(int argc, char **argv)
{
	std_fds();
	Size cap = (Size)3 << 29; // 1.5 GiB
	void *raw = mmap(NULL, CAST(size_t, cap), PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (raw == MAP_FAILED) {
		oom();
	}

	Os os = {0};
	AppCtx ctx = {0};
	ctx.mem = arena_create(raw, cap);
	ctx.nargs = argc > 1 ? CAST(Size, argc) - 1 : 0;
	ctx.args = arena_array(&ctx.mem, Str, ctx.nargs);
	for (Size i = 0; i < ctx.nargs; ++i) {
		ctx.args[i] = str_from_cstr(argv[i + 1]);
	}
	ctx.cwd = get_cwd(&ctx.mem);
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	ctx.ncpu = CAST(i32, MAX(1, MIN(ncpu, MAXOF(i32))));
	ctx.env.DEXTER_NTHREADS = str_from_cstr(getenv("DEXTER_NTHREADS"));

	int status = dexter_run(&os, &ctx);
#if DEBUG
	munmap(raw, CAST(size_t, cap)); // let the leak checker see a clean process
#endif
	return status;
}
