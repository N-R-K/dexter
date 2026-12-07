// portable core: included by main_posix.c, never compiled alone

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t    u8;
typedef uint16_t   u16;
typedef uint32_t   u32;
typedef uint64_t   u64;
typedef int8_t     i8;
typedef int16_t    i16;
typedef int32_t    i32;
typedef int64_t    i64;
typedef ptrdiff_t  Size;
typedef intptr_t   iptr; // a file handle: an int on POSIX, a HANDLE elsewhere

#define SIZEOF(...)  ((Size)sizeof(__VA_ARGS__))
#define ARRLEN(...)  (SIZEOF(__VA_ARGS__) / SIZEOF(0[__VA_ARGS__]))
#define MAXOF(T)     ((T)-1 < 1 ? ((((T)1 << (SIZEOF(T) * 8 - 2)) - 1) * 2 + 1) : (T)-1)
#define MINOF(T)     ((T)-1 < 1 ? (T)(0 - MAXOF(T) - 1) : (T)0)
#define MIN(A, B)    ((A) < (B) ? (A) : (B))
#define MAX(A, B)    ((A) > (B) ? (A) : (B))
#define S(X)         ((Str){ (u8 *)(X), SIZEOF(X) - 1 })
#define SC(X)        { (u8 *)(X), SIZEOF(X) - 1 }

#ifdef __GNUC__
	// compile debug builds with -fsanitize=undefined -fsanitize-trap
	#define ASSERT(X)  ((X) ? (void)0 : __builtin_unreachable())
#else
	#define ASSERT(X)  ((void)0)
#endif
// unsigned comparisons keep both bounds exact and -Wtype-limits-clean
// X is evaluated more than once: pass a value or variable
#define CAST(T, X)   (ASSERT( \
	(X) > 0 \
		? (u64)(X) - 1 < (u64)MAXOF(T) \
		: (u64)0 - (u64)(X) <= (u64)0 - (u64)MINOF(T) \
	), (T)(X))

//// declarations

typedef struct {
	u8  *s;
	Size len;
} Str;

#define ASSERT_VALID_STR(X) \
	ASSERT((X).len >= 0 && ((X).s != NULL || (X).len == 0))

typedef struct {
	u8 *beg;
	u8 *end;
} Arena;

enum { ARENA_ZERO = 0x1, ARENA_SOFTFAIL = 0x2 };

// opaque: main_posix.c defines it, a test platform defines its own
typedef struct Os Os;

enum { OS_FILE = 1, OS_DIR, OS_OTHER };

// every primitive returns its payload with `ok`; a failure carries a static,
// lower case clause in `err`, and the payload is not meaningful then (os_listing
// keeps the entries it had already pushed: ignore them). no errno escapes.
typedef struct { bool ok; Str err; } OsErr;
typedef struct { iptr fd; bool ok; Str err; } OsFd;
typedef struct { Str text; bool ok; Str err; } OsFile;
typedef struct { i64 size; i64 mtime_ns; u8 kind; bool ok; Str err; } OsStat;
typedef struct { Str name; u8 kind; } OsEnt;
typedef struct { OsEnt *data; Size len, cap; bool ok; Str err; } OsListing;

typedef struct {
	u8  *buf;
	u8  *off;
	u8  *end;
	Os  *os;
	iptr fd;
	bool err; // sticky: the first failed write turns every later one into a no-op
} Out;

// what the platform knows and the core needs; shiba's shape
typedef struct {
	Arena mem;   // the platform's block; copy it by value for scratch
	Str  *args;  // argv[1..], borrowed from the platform
	Size  nargs;
	Str   cwd;   // absolute, borrowed
	i32   ncpu;  // logical processors, at least 1
	struct {
		Str HOME;           // $HOME, empty (`s == NULL`) when unset
		Str XDG_CACHE_HOME; // $XDG_CACHE_HOME, empty (`s == NULL`) when unset
	} env;
} AppCtx;

//// platform seam: declared here, implemented by main_posix.c or a test

// running out is non-local: the platform writes one line and exits
_Noreturn static void oom(void);

// A path comes as `Arena scratch` by value: the platform copies it to a
// NUL-terminated string that dies with the copy. `Arena *a` is for results the
// caller keeps. Primitives without a path take neither. Pass the arena as it is
// at the call: an older copy starts behind the live front and overwrites it.
//   os_read_file: the whole regular file into `a`; a file larger than the
//     arena's free space is an error, never oom()
//   os_listing: one level, "." and ".." skipped, names copied into `a`,
//     filesystem order, no sorting
//   os_stat: lstat, so a symlink is OS_OTHER
//   os_create: 0600, truncating, never follows a symlink
//   os_mkdir: one level, 0700; an existing directory is success, anything else
//     already at the path is an error
//   os_write: all the bytes or an error
static OsFile    os_read_file(Os *os, Arena *a, Str path);
static OsListing os_listing(Os *os, Arena *a, Str path);
static OsStat    os_stat(Os *os, Arena scratch, Str path);
static OsFd      os_create(Os *os, Arena scratch, Str path);
static OsErr     os_write(Os *os, iptr fd, u8 *buf, Size len);
static OsErr     os_close(Os *os, iptr fd);
static OsErr     os_rename(Os *os, Arena scratch, Str from, Str to);
static OsErr     os_unlink(Os *os, Arena scratch, Str path);
static OsErr     os_mkdir(Os *os, Arena scratch, Str path);

//// Str

static Str
str_from_span(u8 *beg, u8 *end)
{
	if (beg == end) {
		return (Str){ beg, 0 };
	}
	ASSERT(beg != NULL && end != NULL && beg < end);
	return (Str){ beg, end - beg };
}

static Str
str_from_cstr(const char *s)
{
	Str ret = { (u8 *)s, 0 };
	if (s) {
		for (; ret.s[ret.len] != '\0'; ++ret.len) {}
	}
	return ret;
}

static bool
str_eq(Str a, Str b)
{
	ASSERT_VALID_STR(a);
	ASSERT_VALID_STR(b);
	if (a.len != b.len) {
		return false;
	}
	for (Size i = 0; i < a.len; ++i) {
		if (a.s[i] != b.s[i]) {
			return false;
		}
	}
	return true;
}

//// Arena

static Arena
arena_create(u8 *start, Size size)
{
	ASSERT(size >= 0);
	Arena ret = {0};
	ret.beg = start;
	ret.end = start ? start + size : NULL;
	return ret;
}

static void *
arena_alloc(Arena *a, Size cnt, Size size, Size align, int flags)
{
	ASSERT(size > 0);
	ASSERT(cnt >= 0);
	ASSERT(align > 0 && (align & (align - 1)) == 0);
	if (a->beg == NULL) {
		if (cnt == 0) {
			return NULL;
		}
		oom();
	}
	Size pad = (Size)(-(uintptr_t)a->beg & (uintptr_t)(align - 1));
	Size avail = (a->end - a->beg) - pad;
	if (avail < 0 || cnt > avail / size) {
		if (flags & ARENA_SOFTFAIL) {
			return NULL;
		}
		oom(); // non-local exit; never returns
	}
	u8 *ret = a->beg + pad;
	a->beg += (size * cnt) + pad;
	if (flags & ARENA_ZERO) {
		for (Size i = 0; i < size * cnt; ++i) {
			ret[i] = 0;
		}
	}
	return ret;
}

#define arena_item(A, T)      ((T *)arena_alloc((A), 1, SIZEOF(T), (Size)_Alignof(T), ARENA_ZERO))
#define arena_array(A, T, N)  ((T *)arena_alloc((A), (N), SIZEOF(T), (Size)_Alignof(T), 0))
#define arena_array_zero(A, T, N) ((T *)arena_alloc((A), (N), SIZEOF(T), (Size)_Alignof(T), ARENA_ZERO))

static Str
str_dup(Arena *a, Str s)
{
	ASSERT_VALID_STR(s);
	Str ret = { arena_array(a, u8, s.len), s.len };
	for (Size i = 0; i < s.len; ++i) {
		ret.s[i] = s.s[i];
	}
	return ret;
}

// extends `head` in place if it sits at the arena front
static Str
str_cat(Arena *a, Str head, Str tail)
{
	ASSERT_VALID_STR(head);
	ASSERT_VALID_STR(tail);
	if (head.s == NULL || head.s + head.len != a->beg) {
		head = str_dup(a, head);
	}
	Str appended = str_dup(a, tail);
	ASSERT(head.len == 0 ? head.s == appended.s : head.s + head.len == appended.s);
	head.len += appended.len;
	return head;
}

static char *
str_to_cstr(Str s, Arena *a)
{
	return (char *)str_cat(a, s, S("\0")).s;
}

//// Out

static Out *
out_create(Arena *a, Os *os, iptr fd, Size bufsize)
{
	ASSERT(bufsize > 0);
	Out *ret = arena_item(a, Out);
	ret->buf = arena_array(a, u8, bufsize);
	ret->off = ret->buf;
	ret->end = ret->buf + bufsize;
	ret->os = os;
	ret->fd = fd;
	return ret;
}

static void
out_flush(Out *out)
{
	if (out->fd == -2) {
		return; // silent sink
	}
	Size n = out->off - out->buf;
	out->off = out->buf;
	if (!out->err && n > 0) {
		out->err = !os_write(out->os, out->fd, out->buf, n).ok;
	}
}

static void
out_str(Out *out, Str s)
{
	if (out->fd == -2) {
		return;
	}
	ASSERT_VALID_STR(s);
	u8 *p = s.s;
	u8 *end = s.len > 0 ? p + s.len : p;
	while (!out->err && p < end) {
		if (out->off == out->end) {
			out_flush(out);
		} else {
			while (out->off < out->end && p < end) {
				*out->off++ = *p++;
			}
		}
	}
}

static void
out_strv_(Out *out, Str *sv, Size n)
{
	for (Size i = 0; i < n; ++i) {
		out_str(out, sv[i]);
	}
}
#define out_strv(O, ...) \
	out_strv_((O), (Str []){ __VA_ARGS__ }, ARRLEN((Str []){ __VA_ARGS__ }))

static void
out_i64(Out *out, i64 n)
{
	u8 buf[32];
	u8 *end = buf + ARRLEN(buf);
	u8 *p = end;
	i64 t = n < 0 ? n : -n; // negative handles INT64_MIN without UB
	do {
		*--p = (u8)('0' - (t % 10));
	} while (t /= 10);
	if (n < 0) {
		*--p = '-';
	}
	out_str(out, str_from_span(p, end));
}

//// temporary dynamic arrays

static void *
vec__grow(Arena *a, void *data, Size *cap, Size elemsize, Size align)
{
	ASSERT(*cap >= 0 && elemsize > 0);
	if (data == NULL) {
		ASSERT(*cap == 0);
		data = arena_alloc(a, 0, elemsize, align, 0);
	} else if (a->beg != (u8 *)data + *cap * elemsize) {
		void *copy = arena_alloc(a, *cap, elemsize, align, 0);
		u8 *src = data;
		u8 *dst = copy;
		for (Size i = 0; i < *cap * elemsize; ++i) {
			dst[i] = src[i];
		}
		data = copy;
	}
	Size extend = *cap ? *cap : 4;
	if (extend > PTRDIFF_MAX - *cap) {
		oom();
	}
	arena_alloc(a, extend, elemsize, align, 0);
	*cap += extend;
	return data;
}

#define vec_push(V, A) ( \
	((V)->data = ((V)->len >= (V)->cap) ? \
		vec__grow((A), (V)->data, &(V)->cap, \
			SIZEOF((V)->data[0]), (Size)_Alignof(__typeof__((V)->data[0]))) : \
		(V)->data), \
	(V)->data + (V)->len++ \
)

//// entry

static int
dexter_run(Os *os, AppCtx *ctx)
{
	Arena scratch = ctx->mem;
	Out *out = out_create(&scratch, os, 2, 4096);
	out_str(out, S(
		"usage: dexter <command> [options]\n"
		"\n"
		"commands:\n"
		"  sync    [--root DIR]   reindex the sources under DIR\n"
		"  def     NAME           jump to the definition of NAME\n"
		"  refs    NAME           list every occurrence of NAME\n"
		"  callers NAME           list every caller of NAME\n"
		"\n"
		"no command is implemented yet\n"));
	out_flush(out);
	return 2;
}
