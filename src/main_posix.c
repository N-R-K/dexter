// POSIX platform layer for dexter

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE // d_type in struct dirent

#include "dexter.c"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h> // rename
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// every primitive below is a stateless syscall, so there is no state to hold
// yet; it grows when one needs a handle or a flag of its own
struct Os {
	int unused;
};

static Str
err_text(int err)
{
	switch (err) {
	case ENOENT:       return S("no such file or directory");
	case ENOTDIR:      return S("not a directory");
	case EISDIR:       return S("is a directory");
	case EACCES:       return S("permission denied");
	case EPERM:        return S("operation not permitted");
	case EEXIST:       return S("already exists");
	case ENOSPC:       return S("no space left");
	case EROFS:        return S("read-only filesystem");
	case ENAMETOOLONG: return S("file name too long");
	case ELOOP:        return S("too many levels of symbolic links");
	case EMFILE:       return S("too many open files");
	case ENFILE:       return S("too many open files in system");
	case EXDEV:        return S("cross-device link");
	case EBADF:        return S("bad file descriptor");
	default:           return S("file operation failed");
	}
}

static Str
env_str(char *name)
{
	return str_from_cstr(getenv(name));
}

_Noreturn static void
oom(void)
{
	Str msg = S("dexter: out of memory\n");
	ssize_t _ = write(2, msg.s, CAST(size_t, msg.len));
	(void)_;
	_exit(1);
}

//// seam

static OsFile
os_read_file(Os *os, Arena *a, Str path)
{
	(void)os;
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
		ret.err = err_text(errno);
		return ret;
	}
	struct stat st;
	if (fstat(fd, &st) != 0) {
		ret.err = err_text(errno);
		close(fd);
		return ret;
	}
	if (!S_ISREG(st.st_mode)) {
		ret.err = S("not a regular file");
		close(fd);
		return ret;
	}
	if (st.st_size < 0 || (u64)st.st_size > (u64)(a->end - a->beg)) {
		ret.err = S("file too large"); // the arena's free space is the only limit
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
			ret.err = S("cannot read the file"); // an error, or a file that shrank
			break;
		}
		cur += n;
	}
	close(fd);
	if (ret.err.s != NULL) {
		return ret;
	}
	ret.text = (Str){ buf, cur };
	ret.ok = true;
	return ret;
}

static OsStat
os_stat(Os *os, Arena scratch, Str path)
{
	(void)os;
	OsStat ret = {0};
	struct stat st;
	if (lstat(str_to_cstr(path, &scratch), &st) != 0) {
		ret.err = err_text(errno);
		return ret;
	}
	if (st.st_size < 0) {
		ret.err = S("negative file size");
		return ret;
	}
	ret.size = CAST(i64, st.st_size);
	ret.mtime_ns = CAST(i64, st.st_mtim.tv_sec) * 1000000000
		+ CAST(i64, st.st_mtim.tv_nsec);
	if (S_ISREG(st.st_mode)) {
		ret.kind = OS_FILE;
	} else if (S_ISDIR(st.st_mode)) {
		ret.kind = OS_DIR;
	} else {
		ret.kind = OS_OTHER; // lstat: a symlink is never followed here
	}
	ret.ok = true;
	return ret;
}

static OsListing
os_listing(Os *os, Arena *a, Str path)
{
	(void)os;
	OsListing ret = {0};
	Arena scratch = *a;
	int fd = open(str_to_cstr(path, &scratch),
		O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		ret.err = err_text(errno);
		return ret;
	}
	DIR *dir = fdopendir(fd);
	if (!dir) {
		int err = errno;
		close(fd);
		ret.err = err_text(err);
		return ret;
	}
	for (;;) {
		errno = 0;
		struct dirent *de = readdir(dir);
		if (!de) {
			if (errno != 0) {
				ret.err = err_text(errno);
				break; // whatever was collected stays arena-owned and ignored
			}
			ret.ok = true;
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
				ret.err = err_text(errno);
				break;
			}
			if (S_ISREG(st.st_mode)) {
				kind = OS_FILE;
			} else if (S_ISDIR(st.st_mode)) {
				kind = OS_DIR;
			} else {
				kind = OS_OTHER;
			}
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
os_create(Os *os, Arena scratch, Str path)
{
	(void)os;
	int fd = open(str_to_cstr(path, &scratch),
		O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		return (OsFd){ .err = err_text(errno) };
	}
	return (OsFd){ .fd = CAST(iptr, fd), .ok = true };
}

static OsErr
os_write(Os *os, iptr fd, u8 *buf, Size len)
{
	(void)os;
	for (Size cur = 0; cur < len;) {
		ssize_t w = write(CAST(int, fd), buf + cur, CAST(size_t, len - cur));
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			return (OsErr){ .err = err_text(errno) };
		}
		if (w == 0) {
			return (OsErr){ .err = S("write made no progress") };
		}
		cur += w;
	}
	return (OsErr){ .ok = true };
}

static OsErr
os_close(Os *os, iptr fd)
{
	(void)os;
	if (close(CAST(int, fd)) != 0) {
		return (OsErr){ .err = err_text(errno) };
	}
	return (OsErr){ .ok = true };
}

static OsErr
os_rename(Os *os, Arena scratch, Str from, Str to)
{
	(void)os;
	char *cfrom = str_to_cstr(from, &scratch);
	char *cto = str_to_cstr(to, &scratch);
	if (rename(cfrom, cto) != 0) {
		return (OsErr){ .err = err_text(errno) };
	}
	return (OsErr){ .ok = true };
}

static OsErr
os_unlink(Os *os, Arena scratch, Str path)
{
	(void)os;
	if (unlink(str_to_cstr(path, &scratch)) != 0) {
		return (OsErr){ .err = err_text(errno) };
	}
	return (OsErr){ .ok = true };
}

static OsErr
os_mkdir(Os *os, Arena scratch, Str path)
{
	(void)os;
	char *cpath = str_to_cstr(path, &scratch);
	if (mkdir(cpath, 0700) != 0) {
		if (errno != EEXIST) {
			return (OsErr){ .err = err_text(errno) };
		}
		struct stat st;
		if (lstat(cpath, &st) != 0 || !S_ISDIR(st.st_mode)) {
			return (OsErr){ .err = S("a non-directory is in the way") };
		}
	}
	return (OsErr){ .ok = true };
}

//// startup

// grown on ERANGE; a retried size leaves one abandoned buffer in the arena,
// which happens once per process
static Str
get_cwd(Arena *a)
{
	for (Size cap = 256; cap <= (1 << 20); cap *= 2) {
		u8 *buf = arena_array(a, u8, cap);
		if (getcwd((char *)buf, CAST(size_t, cap))) {
			return str_from_cstr((char *)buf);
		}
		if (errno != ERANGE) {
			break;
		}
	}
	return (Str){0}; // absent: the caller must not trust a relative path then
}

int
main(int argc, char **argv)
{
	Size cap = (Size)1 << 30;
	void *raw = mmap(NULL, CAST(size_t, cap), PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (raw == MAP_FAILED) {
		Str msg = S("dexter: cannot reserve memory\n");
		ssize_t _ = write(2, msg.s, CAST(size_t, msg.len));
		(void)_;
		return 1;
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
	ctx.env.HOME = env_str("HOME");
	ctx.env.XDG_CACHE_HOME = env_str("XDG_CACHE_HOME"); // raw: core picks the fallback
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	ctx.ncpu = ncpu > 0 ? CAST(i32, ncpu) : 1;

	int status = dexter_run(&os, &ctx);
#if DEBUG
	munmap(raw, CAST(size_t, cap)); // let the leak checker see a clean process
#endif
	return status;
}
