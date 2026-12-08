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
typedef intptr_t   iptr;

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
	Str  head;
	Str  tail;
	bool found;
} StrPair;

typedef enum {
	STR_NOCASE  = 1 << 0,
	STR_REVERSE = 1 << 1,
	STR_HEAD    = 1 << 2,  STR_START = STR_HEAD, STR_PREFIX = STR_HEAD,
	STR_TAIL    = 1 << 3,  STR_END   = STR_TAIL, STR_SUFFIX = STR_TAIL,
	STR_ENDEX   = 1 << 4,
} StrFlags;

#define ASSERT_STR_FLAGS(FLAGS, ALLOWED) ASSERT((((int)(FLAGS)) & ~(int)(ALLOWED)) == 0)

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

typedef enum { OS_LOCK_OK, OS_LOCK_BUSY, OS_LOCK_FAIL } OsLockCode;
typedef struct { iptr fd; OsLockCode code; Str err; } OsLock;
typedef struct { Str out; i32 status; bool ok; Str err; } OsSpawn;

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

enum { OPT_ERR_UNKNOWN = 1, OPT_ERR_TOO_MANY, OPT_ERR_NOT_ENOUGH };

typedef struct {
	Str  *args;
	Size  nargs;
	Str   cur;
	Str   flag;
	Str   arg;
	int   err;
	bool  flag_accepted;
	u8    shortopt_buf[2];
} OptCtx;

typedef struct {
	Str  *data;
	Size  len;
	Size  cap;
} StrVec;

typedef struct {
	u32 name; // name index while building, name-blob offset on disk
	u32 line;
	u16 col;
	u8  kind;
	u8  attr;
} Rec;

typedef struct {
	Str  *names;
	Size  nnames;
	Rec  *recs;
	Size  nrecs;
} Parsed;

typedef struct {
	Str path;
	i64 src_size;
	i64 mtime_ns;
	u64 src_hash;
	u64 path_hash;
} SegMeta;

typedef struct {
	bool ok;
	Str  path;
	u32  format;
	u32  name_count;
	u32  rec_count;
	i64  src_size;
	i64  mtime_ns;
	u64  src_hash;
	u64  path_hash;
} SegHead;

typedef struct {
	Str path;
	Str err;
} PathRes;

typedef struct {
	Size files;
	Size indexed;
	Size skipped;
	Size removed;
	Size errors;
} SyncStats;

enum { SORT_STR = 1 << 0, SORT_REC = 1 << 1 };

//// platform seam: declared here, implemented by main_posix.c or a test

// running out is non-local: the platform writes one line and exits
_Noreturn static void oom(void);

//   os_read_file: the whole regular file into `a`; a file larger than the
//     arena's free space is an error, never oom()
//   os_listing: one level, "." and ".." skipped, names copied into `a`,
//     filesystem order, no sorting
//   os_stat: does not follow symlinks, so a symlink is OS_OTHER
//   os_create: truncating, never follows a symlink
//   os_mkdir: one level; an existing directory is success, anything else
//     already at the path is an error
//   os_write: all the bytes or an error
//   os_spawn: execvp, no shell; stdout captured into `a`, stderr discarded
//   os_lock: non-blocking exclusive flock; fd holds it until os_close
static OsFile    os_read_file(Os *os, Arena *a, Str path);
static OsListing os_listing(Os *os, Arena *a, Str path);
static OsStat    os_stat(Os *os, Arena scratch, Str path);
static OsFd      os_create(Os *os, Arena scratch, Str path);
static OsErr     os_write(Os *os, iptr fd, u8 *buf, Size len);
static OsErr     os_close(Os *os, iptr fd);
static OsErr     os_rename(Os *os, Arena scratch, Str from, Str to);
static OsErr     os_unlink(Os *os, Arena scratch, Str path);
static OsErr     os_mkdir(Os *os, Arena scratch, Str path);
static OsSpawn   os_spawn(Os *os, Arena *a, Str *argv, Size nargs);
static OsLock    os_lock(Os *os, Arena scratch, Str path);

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

static Str
str_shave(Str s, Size n, StrFlags flags)
{
	ASSERT_STR_FLAGS(flags, STR_HEAD | STR_TAIL);
	StrFlags dir = flags & (STR_HEAD | STR_TAIL);
	ASSERT(dir == STR_HEAD || dir == STR_TAIL);
	ASSERT_VALID_STR(s);
	ASSERT(n >= 0 && n <= s.len);
	if (dir == STR_HEAD) {
		if (n > 0) {
			s.s += n;
		}
		s.len -= n;
	} else {
		s.len -= n;
	}
	return s;
}

static Str
str_grab(Str s, Size n, StrFlags flags)
{
	ASSERT_STR_FLAGS(flags, STR_HEAD | STR_TAIL);
	StrFlags dir = flags & (STR_HEAD | STR_TAIL);
	ASSERT(dir == STR_HEAD || dir == STR_TAIL);
	ASSERT_VALID_STR(s);
	ASSERT(n >= 0 && n <= s.len);
	if (dir == STR_TAIL && n > 0) {
		s.s += s.len - n;
	}
	s.len = n;
	return s;
}

static int
str_cmp(Str a, Str b)
{
	ASSERT_VALID_STR(a);
	ASSERT_VALID_STR(b);
	Size len = a.len < b.len ? a.len : b.len;
	for (Size i = 0; i < len; ++i) {
		if (a.s[i] < b.s[i]) {
			return -1;
		} else if (a.s[i] > b.s[i]) {
			return 1;
		}
	}
	return (a.len == b.len) ? 0 : (a.len < b.len) ? -1 : 1;
}

static Size
str_index(Str s, u8 ch, StrFlags flags)
{
	ASSERT_STR_FLAGS(flags, STR_REVERSE | STR_ENDEX);
	ASSERT((flags & (STR_REVERSE | STR_ENDEX)) != (STR_REVERSE | STR_ENDEX));
	ASSERT_VALID_STR(s);
	if (flags & STR_REVERSE) for (Size i = s.len - 1; i >= 0; --i) {
		if (s.s[i] == ch) {
			return i;
		}
	} else for (Size i = 0; i < s.len; ++i) {
		if (s.s[i] == ch) {
			return i;
		}
	}
	return (flags & STR_ENDEX) ? s.len : -1;
}

static StrPair
str_chop(Str s, u8 delim, StrFlags flags)
{
	ASSERT_STR_FLAGS(flags, STR_REVERSE);
	StrPair ret = {0};
	Size n = str_index(s, delim, flags);
	ret.found = n >= 0;
	if (!ret.found) {
		n = (flags & STR_REVERSE) ? 0 : s.len;
	}
	ret.head = str_grab(s, n, STR_HEAD);
	ret.tail = str_shave(s, n + (ret.found ? 1 : 0), STR_HEAD);
	return ret;
}

static bool
str_match(Str s, Str match, StrFlags flags)
{
	ASSERT_STR_FLAGS(flags, STR_NOCASE | STR_HEAD | STR_TAIL);
	StrFlags dir = flags & (STR_HEAD | STR_TAIL);
	ASSERT(dir != (STR_HEAD | STR_TAIL));
	ASSERT_VALID_STR(s);
	ASSERT_VALID_STR(match);
	Str slice = s;
	if (dir != 0) {
		if (s.len < match.len) {
			return false;
		}
		slice = str_grab(s, match.len, dir);
	}
	if (!(flags & STR_NOCASE)) {
		return str_eq(slice, match);
	}
	if (slice.len != match.len) {
		return false;
	}
	for (Size i = 0; i < slice.len; ++i) {
		u8 a = slice.s[i];
		u8 b = match.s[i];
		if (a >= 'A' && a <= 'Z') {
			a = (u8)(a + ('a' - 'A'));
		}
		if (b >= 'A' && b <= 'Z') {
			b = (u8)(b + ('a' - 'A'));
		}
		if (a != b) {
			return false;
		}
	}
	return true;
}

static Size
str_index_str(Str hay, Str needle, StrFlags flags)
{
	ASSERT_STR_FLAGS(flags, STR_NOCASE);
	ASSERT_VALID_STR(hay);
	ASSERT_VALID_STR(needle);
	if (needle.len == 0) {
		return 0;
	}
	if (needle.len > hay.len) {
		return -1;
	}

	#define CH(S, I) ((u8)((flags & STR_NOCASE) ? \
		((S).s[I] >= 'A' && (S).s[I] <= 'Z' ? \
		(S).s[I] + ('a' - 'A') : (S).s[I]) : (S).s[I]))
	u8 *hay_start = hay.s;
	u64 needle_hash = 0;
	u64 hay_hash = 0;
	u64 base = 257;
	u64 base_out = 1;
	for (u64 n = (u64)(needle.len - 1), x = base; n > 0; n >>= 1, x *= x) {
		base_out *= (n & 1) ? x : 1;
	}
	for (Size i = 0; i < needle.len; ++i) {
		needle_hash = needle_hash * base + CH(needle, i);
		hay_hash = hay_hash * base + CH(hay, i);
	}
	for (;;) {
		if (needle_hash == hay_hash && str_match(hay, needle, flags | STR_HEAD)) {
			return hay.s - hay_start;
		}
		hay = str_shave(hay, 1, STR_HEAD);
		if (hay.len < needle.len) {
			return -1;
		}
		hay_hash = (hay_hash - CH(hay, -1) * base_out) * base
			+ CH(hay, needle.len - 1);
	}
	#undef CH
}

//// Arena

static Arena
arena_create(u8 *start, Size size)
{
	ASSERT(size >= 0);
	static _Alignas(max_align_t) u8 empty;
	Arena ret = {0};
	ret.beg = start ? start : &empty;
	ret.end = start ? start + size : &empty;
	return ret;
}

static void *
arena_alloc(Arena *a, Size cnt, Size size, Size align, int flags)
{
	ASSERT(size > 0);
	ASSERT(cnt >= 0);
	ASSERT(align > 0 && (align & (align - 1)) == 0);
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

//// hash / hex

static u64
str_hash(Str s)
{
	ASSERT_VALID_STR(s);
	u64 h = 55555;
	for (Size i = 0; i < s.len; ++i) {
		h ^= s.s[i];
		h *= 1111111111111111111u;
	}
	h ^= (u64)s.len;
	h *= 1111111111111111111u;
	h ^= h >> 33;
	return h;
}

static Str
hex_u64(u8 out[16], u64 x)
{
	static const u8 hex[] = "0123456789ABCDEF";
	for (Size i = 15; i >= 0; --i) {
		out[i] = hex[x & 0xf];
		x >>= 4;
	}
	return (Str){ out, 16 };
}

//// path helpers

static bool
path_abs(Str p)
{
	return p.len > 0 && p.s != NULL && p.s[0] == '/';
}

static Str
path_join(Arena *a, Str dir, Str name)
{
	ASSERT_VALID_STR(dir);
	ASSERT_VALID_STR(name);
	Str base = str_dup(a, dir);
	if (!(dir.len > 0 && str_match(dir, S("/"), STR_TAIL))) {
		base = str_cat(a, base, S("/"));
	}
	return str_cat(a, base, name);
}

static Str
path_parent(Str p)
{
	ASSERT_VALID_STR(p);
	StrPair pair = str_chop(p, '/', STR_REVERSE);
	if (!pair.found) {
		return S(".");
	}
	if (pair.head.len == 0) {
		return S("/");
	}
	return pair.head;
}

static void
path_canon_push(StrVec *parts, Arena *a, Str path)
{
	Str rest = path;
	for (;;) {
		StrPair pair = str_chop(rest, '/', 0x0);
		Str part = pair.head;
		if (part.len == 0 || str_eq(part, S("."))) {
			/* skip */
		} else if (str_eq(part, S(".."))) {
			if (parts->len > 0) {
				parts->len--;
			}
		} else {
			*vec_push(parts, a) = part;
		}
		if (!pair.found) {
			break;
		}
		rest = pair.tail;
	}
}

static Str
path_canon(Arena *a, Str base, Str p)
{
	ASSERT_VALID_STR(p);
	if (!path_abs(p) && base.s == NULL) {
		return (Str){0};
	}
	StrVec parts = {0};
	if (!path_abs(p)) {
		ASSERT_VALID_STR(base);
		path_canon_push(&parts, a, base);
	}
	path_canon_push(&parts, a, p);

	Str out = S("/");
	for (Size i = 0; i < parts.len; ++i) {
		if (i == 0) {
			out = str_dup(a, S("/"));
			out = str_cat(a, out, parts.data[i]);
		} else {
			out = str_cat(a, out, S("/"));
			out = str_cat(a, out, parts.data[i]);
		}
	}
	return out;
}

static bool
strs_has(Str *v, Size n, Str key)
{
	Size lo = 0;
	Size hi = n;
	while (lo < hi) {
		Size mid = lo + (hi - lo) / 2;
		int c = str_cmp(v[mid], key);
		if (c < 0) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return lo < n && str_eq(v[lo], key);
}

//// little-endian

static void
out_u16le(Out *out, u16 v)
{
	u8 b[2];
	b[0] = (u8)(v & 0xff);
	b[1] = (u8)((v >> 8) & 0xff);
	out_str(out, (Str){ b, 2 });
}

static void
out_u32le(Out *out, u32 v)
{
	u8 b[4];
	b[0] = (u8)(v & 0xff);
	b[1] = (u8)((v >> 8) & 0xff);
	b[2] = (u8)((v >> 16) & 0xff);
	b[3] = (u8)((v >> 24) & 0xff);
	out_str(out, (Str){ b, 4 });
}

static void
out_u64le(Out *out, u64 v)
{
	u8 b[8];
	for (Size i = 0; i < 8; ++i) {
		b[i] = (u8)((v >> (8 * i)) & 0xff);
	}
	out_str(out, (Str){ b, 8 });
}

static void
out_i64le(Out *out, i64 v)
{
	out_u64le(out, (u64)v);
}

static u16
load_u16le(const u8 *p)
{
	return (u16)p[0] | (u16)((u16)p[1] << 8);
}

static u32
load_u32le(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64
load_u64le(const u8 *p)
{
	u64 v = 0;
	for (Size i = 0; i < 8; ++i) {
		v |= (u64)p[i] << (8 * i);
	}
	return v;
}

static i64
load_i64le(const u8 *p)
{
	u64 u = load_u64le(p);
	if (u <= (u64)MAXOF(i64)) {
		return (i64)u;
	}
	return (i64)(u - ((u64)MAXOF(i64) + 1)) + MINOF(i64);
}

//// sort

static int
rec_cmp(Rec a, Rec b)
{
	if (a.name < b.name) { return -1; }
	if (a.name > b.name) { return 1; }
	if (a.line < b.line) { return -1; }
	if (a.line > b.line) { return 1; }
	if (a.col < b.col) { return -1; }
	if (a.col > b.col) { return 1; }
	if (a.kind < b.kind) { return -1; }
	if (a.kind > b.kind) { return 1; }
	if (a.attr < b.attr) { return -1; }
	if (a.attr > b.attr) { return 1; }
	return 0;
}

static void
sort_swap(u8 *a, u8 *b, Size item_size)
{
	for (Size i = 0; i < item_size; ++i) {
		u8 t = a[i];
		a[i] = b[i];
		b[i] = t;
	}
}

static int
sort_cmp(u8 *base, Size a, Size b, int kind)
{
	switch (kind) {
	case SORT_STR:
		return str_cmp(*(Str *)(base + a), *(Str *)(base + b));
	case SORT_REC:
		return rec_cmp(*(Rec *)(base + a), *(Rec *)(base + b));
	default:
		ASSERT(0);
	}
	return 0;
}

static Size
sort_parent(Size pos, Size item_size, Size lsbit)
{
	pos -= item_size;
	if (pos & lsbit) {
		pos -= item_size;
	}
	return pos / 2;
}

static void
sort(void *v, Size n, int kind)
{
	Size item_size = 0;
	switch (kind) {
	case SORT_STR:
		item_size = SIZEOF(Str);
		break;
	case SORT_REC:
		item_size = SIZEOF(Rec);
		break;
	default:
		ASSERT(0);
	}
	if (n <= 1) {
		return;
	}

	u8 *p = v;
	Size size = n * item_size;
	Size root = (n / 2) * item_size;
	Size lsbit = item_size & (0 - item_size);
	bool skip = false;

	for (;;) {
		if (root > 0) {
			root -= skip ? (item_size * 2) : item_size;
		} else if (size > (item_size * 4)) {
			size -= item_size;
			sort_swap(p, p + size, item_size);
			skip = sort_cmp(p, item_size, item_size + item_size, kind) <= 0;
			root = skip ? (item_size * 2) : item_size;
			size -= item_size;
			sort_swap(p + root, p + size, item_size);
		} else if (size > 0) {
			size -= item_size;
			sort_swap(p, p + size, item_size);
		} else {
			break;
		}

		Size leaf = root;
		for (;;) {
			Size left = (leaf * 2) + item_size;
			Size right = left + item_size;
			if (left >= size) {
				break;
			}
			leaf = left;
			if (right < size && sort_cmp(p, right, left, kind) >= 0) {
				leaf = right;
			}
		}
		Size pos = leaf;
		while (pos != root && sort_cmp(p, root, pos, kind) >= 0) {
			pos = sort_parent(pos, item_size, lsbit);
		}
		Size correct = pos;
		while (pos != root) {
			pos = sort_parent(pos, item_size, lsbit);
			sort_swap(p + pos, p + correct, item_size);
		}
	}
}

static void
sort_str(Str *v, Size n)
{
	sort(v, n, SORT_STR);
}

static void
sort_rec(Rec *v, Size n)
{
	sort(v, n, SORT_REC);
}

//// segment

enum {
	SEG_MAGIC_LEN = 8,
	SEG_HEADER_LEN = 64,
	SEG_FORMAT = 1,
	SEG_CODEC = 0,
};

static OsErr
segment_write(Os *os, Arena scratch, iptr fd, Parsed parsed, SegMeta meta)
{
	for (Size i = 1; i < parsed.nnames; ++i) {
		ASSERT(str_cmp(parsed.names[i - 1], parsed.names[i]) < 0);
	}
	Size names_bytes = 0;
	for (Size i = 0; i < parsed.nnames; ++i) {
		if (names_bytes > PTRDIFF_MAX - (parsed.names[i].len + 1)) {
			oom();
		}
		names_bytes += parsed.names[i].len + 1;
	}

	u32 *noff = NULL;
	if (parsed.nnames > 0) {
		noff = arena_array(&scratch, u32, parsed.nnames);
		u32 cur = 0;
		for (Size i = 0; i < parsed.nnames; ++i) {
			noff[i] = cur;
			Size n = parsed.names[i].len + 1;
			ASSERT(n <= (Size)MAXOF(u32) - (Size)cur);
			cur = (u32)((Size)cur + n);
		}
	}
	for (Size i = 0; i < parsed.nrecs; ++i) {
		ASSERT(parsed.recs[i].name < (u32)parsed.nnames);
		parsed.recs[i].name = noff[parsed.recs[i].name];
	}
	sort_rec(parsed.recs, parsed.nrecs);

	Out *out = out_create(&scratch, os, fd, 1 << 14);
	out_str(out, S("DXTRDEV1"));
	out_u32le(out, SEG_FORMAT);
	out_u32le(out, SEG_CODEC);
	out_u32le(out, CAST(u32, meta.path.len));
	out_u32le(out, CAST(u32, parsed.nnames));
	out_u32le(out, CAST(u32, parsed.nrecs));
	out_u32le(out, CAST(u32, names_bytes));
	out_i64le(out, meta.src_size);
	out_i64le(out, meta.mtime_ns);
	out_u64le(out, meta.src_hash);
	out_u64le(out, meta.path_hash);

	out_str(out, meta.path);
	for (Size i = 0; i < parsed.nnames; ++i) {
		out_str(out, parsed.names[i]);
		out_str(out, S("\0"));
	}
	for (Size i = 0; i < parsed.nnames; ++i) {
		out_u32le(out, noff[i]);
	}
	for (Size i = 0; i < parsed.nrecs; ++i) {
		out_u32le(out, parsed.recs[i].name);
		out_u32le(out, parsed.recs[i].line);
		out_u16le(out, parsed.recs[i].col);
		{
			u8 b[2];
			b[0] = parsed.recs[i].kind;
			b[1] = parsed.recs[i].attr;
			out_str(out, (Str){ b, 2 });
		}
	}
	out_flush(out);
	if (out->err) {
		return (OsErr){ .err = S("cannot write the segment") };
	}
	return (OsErr){ .ok = true };
}

static SegHead
segment_head(Str bytes)
{
	SegHead ret = {0};
	if (bytes.len < SEG_HEADER_LEN) {
		return ret;
	}
	if (!str_eq(str_grab(bytes, SEG_MAGIC_LEN, STR_HEAD), S("DXTRDEV1"))) {
		return ret;
	}
	const u8 *p = bytes.s;
	u32 format = load_u32le(p + 8);
	u32 codec = load_u32le(p + 12);
	u32 path_len = load_u32le(p + 16);
	u32 name_count = load_u32le(p + 20);
	u32 rec_count = load_u32le(p + 24);
	u32 names_bytes = load_u32le(p + 28);
	i64 src_size = load_i64le(p + 32);
	i64 mtime_ns = load_i64le(p + 40);
	u64 src_hash = load_u64le(p + 48);
	u64 path_hash = load_u64le(p + 56);
	if (format != SEG_FORMAT || codec != SEG_CODEC) {
		return ret;
	}
	if ((Size)path_len > bytes.len - SEG_HEADER_LEN) {
		return ret;
	}
	Size need = SEG_HEADER_LEN + (Size)path_len + (Size)names_bytes;
	if (need < SEG_HEADER_LEN) {
		return ret;
	}
	Size name_count_s = (Size)name_count;
	Size rec_count_s = (Size)rec_count;
	Size max_names = (Size)(MAXOF(Size) / (Size)SIZEOF(u32));
	Size max_recs = (Size)(MAXOF(Size) / 12);
	if (name_count_s > max_names || rec_count_s > max_recs) {
		return ret;
	}
	Size off_bytes = name_count_s * (Size)SIZEOF(u32);
	Size rec_bytes = rec_count_s * 12;
	if (need > bytes.len - off_bytes) {
		return ret;
	}
	need += off_bytes;
	if (need > bytes.len - rec_bytes) {
		return ret;
	}

	ret.ok = true;
	ret.path = (Str){ bytes.s + SEG_HEADER_LEN, (Size)path_len };
	ret.format = format;
	ret.name_count = name_count;
	ret.rec_count = rec_count;
	ret.src_size = src_size;
	ret.mtime_ns = mtime_ns;
	ret.src_hash = src_hash;
	ret.path_hash = path_hash;
	(void)names_bytes;
	return ret;
}

static Str
segment_path(Arena *a, Str seg_dir, Str rel)
{
	u8 hex[16];
	Str name = hex_u64(hex, str_hash(rel));
	Str base = path_join(a, seg_dir, name);
	return str_cat(a, base, S(".seg"));
}

static Parsed
parse_source(Os *os, Arena *a, Str rel, Str src)
{
	(void)os;
	(void)a;
	(void)rel;
	(void)src;
	return (Parsed){0};
}

//// cli

static const Str OPT_ERR_MSG[] = {
	[OPT_ERR_UNKNOWN]   = SC("unknown flag"),
	[OPT_ERR_TOO_MANY]   = SC("doesn't accept any argument"),
	[OPT_ERR_NOT_ENOUGH] = SC("requires an argument"),
};

static int
opt_next(OptCtx *opt)
{
	if (opt->err) {
		return 0;
	}
	if (!opt->flag_accepted && opt->flag.len > 0) {
		opt->err = OPT_ERR_UNKNOWN;
		return 0;
	}
	if (opt->arg.s != NULL) {
		opt->err = OPT_ERR_TOO_MANY;
		return 0;
	}
	if (opt->nargs == 0 && opt->cur.len == 0) {
		return 0;
	}
	opt->flag_accepted = false;
	if (opt->cur.len == 0) {
		Str flag = opt->args[0];
		opt->args++;
		opt->nargs--;
		if (str_eq(flag, S("--"))) {
			return 0;
		} else if (str_match(flag, S("--"), STR_PREFIX) && flag.len > 2) {
			StrPair c = str_chop(flag, '=', 0x0);
			opt->flag = c.head;
			opt->arg = c.found ? c.tail : (Str){0};
			return 1;
		} else if (str_match(flag, S("-"), STR_PREFIX) && flag.len > 1) {
			opt->cur = str_shave(flag, 1, STR_HEAD);
			goto shortopt;
		} else {
			opt->args--;
			opt->nargs++;
			return 0;
		}
	} else {
shortopt:
		opt->shortopt_buf[0] = '-';
		opt->shortopt_buf[1] = opt->cur.s[0];
		opt->flag = (Str){ opt->shortopt_buf, 2 };
		opt->cur = str_shave(opt->cur, 1, STR_HEAD);
		return 1;
	}
}

static int
opt_arg(OptCtx *opt, Str *out)
{
	if (opt->flag.len == 2) {
		if (opt->cur.len > 0) {
			*out = opt->cur;
			opt->cur = (Str){0};
			return 1;
		}
	} else {
		ASSERT(str_match(opt->flag, S("--"), STR_PREFIX));
		if (opt->arg.s != NULL) {
			*out = opt->arg;
			opt->arg = (Str){0};
			return 1;
		}
	}
	if (opt->nargs == 0) {
		opt->err = OPT_ERR_NOT_ENOUGH;
		return 0;
	}
	*out = opt->args[0];
	opt->args++;
	opt->nargs--;
	return 1;
}

static int
opt(OptCtx *opt, u8 sopt, Str lopt)
{
	bool match = false;
	ASSERT(sopt || lopt.len > 0);
	if (opt->flag.len == 2) {
		match = sopt && opt->flag.s[1] == sopt;
	} else {
		ASSERT(str_match(opt->flag, S("--"), STR_PREFIX));
		match = str_eq(str_shave(opt->flag, 2, STR_HEAD), lopt);
	}
	if (match) {
		opt->flag_accepted = true;
	}
	return match;
}

//// sync

static bool
is_c_source(Str name)
{
	return str_match(name, S(".c"), STR_TAIL) || str_match(name, S(".h"), STR_TAIL);
}

static Str
sync_err_path(Str err)
{
	if (err.s == NULL) {
		return S("failed");
	}
	return err;
}

static PathRes
sync_root(Os *os, Arena *a, AppCtx *ctx, Str root_arg)
{
	PathRes ret = {0};
	if (root_arg.s != NULL) {
		if (!path_abs(root_arg) && ctx->cwd.s == NULL) {
			ret.err = S("cannot resolve --root: current directory is unknown");
			return ret;
		}
		Str canon = path_canon(a, ctx->cwd, root_arg);
		if (canon.s == NULL) {
			ret.err = S("cannot resolve --root");
			return ret;
		}
		ret.path = canon;
		return ret;
	}

	if (ctx->cwd.s == NULL) {
		ret.err = S("current directory is unknown");
		return ret;
	}
	Str cur = ctx->cwd;
	for (;;) {
		Str git = path_join(a, cur, S(".git"));
		Str hg = path_join(a, cur, S(".hg"));
		Str svn = path_join(a, cur, S(".svn"));
		OsStat st = os_stat(os, *a, git);
		if (st.ok) {
			ret.path = cur;
			return ret;
		}
		st = os_stat(os, *a, hg);
		if (st.ok) {
			ret.path = cur;
			return ret;
		}
		st = os_stat(os, *a, svn);
		if (st.ok) {
			ret.path = cur;
			return ret;
		}
		Str parent = path_parent(cur);
		if (str_eq(parent, cur)) {
			break;
		}
		cur = parent;
	}
	ret.path = ctx->cwd;
	return ret;
}

static PathRes
sync_cache_base(Arena *a, AppCtx *ctx)
{
	PathRes ret = {0};
	Str base = ctx->env.XDG_CACHE_HOME;
	if (base.s == NULL || base.len == 0) {
		if (ctx->env.HOME.s == NULL || ctx->env.HOME.len == 0) {
			ret.err = S("neither XDG_CACHE_HOME nor HOME is set");
			return ret;
		}
		base = path_join(a, ctx->env.HOME, S(".cache"));
	}
	if (!path_abs(base) && ctx->cwd.s == NULL) {
		ret.err = S("cannot resolve cache directory: current directory is unknown");
		return ret;
	}
	Str canon = path_canon(a, ctx->cwd, base);
	if (canon.s == NULL) {
		ret.err = S("cannot resolve cache directory");
		return ret;
	}
	ret.path = canon;
	return ret;
}

static Str
sync_index_dir(Arena *a, Str cache_base, Str root)
{
	u8 hex[16];
	Str h = hex_u64(hex, str_hash(root));
	Str base = path_join(a, cache_base, S("dexter"));
	return path_join(a, base, h);
}

static OsErr
mkdir_p(Os *os, Arena *a, Str path)
{
	StrVec parts = {0};
	Str rest = path;
	for (;;) {
		StrPair pair = str_chop(rest, '/', 0x0);
		Str part = pair.head;
		if (part.len == 0 || str_eq(part, S("."))) {
			/* skip */
		} else if (str_eq(part, S(".."))) {
			if (parts.len > 0) {
				parts.len--;
			}
		} else {
			*vec_push(&parts, a) = part;
		}
		if (!pair.found) {
			break;
		}
		rest = pair.tail;
	}

	Str cur = S("/");
	for (Size i = 0; i < parts.len; ++i) {
		if (i == 0) {
			cur = str_cat(a, S("/"), parts.data[i]);
		} else {
			cur = str_cat(a, cur, S("/"));
			cur = str_cat(a, cur, parts.data[i]);
		}
		OsErr err = os_mkdir(os, *a, cur);
		if (!err.ok) {
			return err;
		}
	}
	return (OsErr){ .ok = true };
}

static OsErr
sync_ensure(Os *os, Arena *a, Str index, Str root)
{
	OsErr err = mkdir_p(os, a, index);
	if (!err.ok) {
		return err;
	}
	Str seg_dir = path_join(a, index, S("seg"));
	err = mkdir_p(os, a, seg_dir);
	if (!err.ok) {
		return err;
	}

	Str root_path = path_join(a, index, S("root"));
	OsFd fd = os_create(os, *a, root_path);
	if (!fd.ok) {
		return (OsErr){ .err = fd.err };
	}
	{
		OsErr w = os_write(os, fd.fd, root.s, root.len);
		OsErr c = os_close(os, fd.fd);
		if (!w.ok) {
			return w;
		}
		if (!c.ok) {
			return c;
		}
	}
	return (OsErr){ .ok = true };
}

static OsErr
sync_format(Os *os, Arena *a, Str index)
{
	Str seg_dir = path_join(a, index, S("seg"));
	Str fmt_path = path_join(a, index, S("format"));
	OsFile fmt = os_read_file(os, a, fmt_path);
	bool stale = true;
	if (fmt.ok && str_eq(fmt.text, S("1\n"))) {
		stale = false;
	}
	if (!stale) {
		return (OsErr){ .ok = true };
	}
	{
		Arena scratch = *a;
		OsListing ls = os_listing(os, &scratch, seg_dir);
		if (ls.ok) {
			for (Size i = 0; i < ls.len; ++i) {
				Arena tmp = scratch;
				Str name = ls.data[i].name;
				Str p = path_join(&tmp, seg_dir, name);
				(void)os_unlink(os, tmp, p);
			}
		}
	}
	{
		OsFd f = os_create(os, *a, fmt_path);
		if (!f.ok) {
			return (OsErr){ .err = f.err };
		}
		OsErr w = os_write(os, f.fd, (u8 *)"1\n", 2);
		OsErr c = os_close(os, f.fd);
		if (!w.ok) {
			return w;
		}
		if (!c.ok) {
			return c;
		}
	}
	return (OsErr){ .ok = true };
}

static bool
git_list(Os *os, Arena *a, Str root, StrVec *files)
{
	Str argv[9];
	argv[0] = S("git");
	argv[1] = S("-C");
	argv[2] = root;
	argv[3] = S("ls-files");
	argv[4] = S("-co");
	argv[5] = S("--exclude-standard");
	argv[6] = S("--");
	argv[7] = S("*.c");
	argv[8] = S("*.h");
	OsSpawn sp = os_spawn(os, a, argv, ARRLEN(argv));
	if (!sp.ok || sp.status != 0) {
		return false;
	}
	Str rest = sp.out;
	for (;;) {
		StrPair pair = str_chop(rest, '\n', 0x0);
		Str line = pair.head;
		if (line.len > 0 && is_c_source(line)) {
			*vec_push(files, a) = str_dup(a, line);
		}
		if (!pair.found) {
			break;
		}
		rest = pair.tail;
	}
	return true;
}

static OsErr
walk_list(Os *os, Arena *a, Str root, Str rel, StrVec *files)
{
	Str dir = rel.len == 0 ? root : path_join(a, root, rel);
	OsListing ls = os_listing(os, a, dir);
	if (!ls.ok) {
		return (OsErr){ .err = ls.err };
	}
	for (Size i = 0; i < ls.len; ++i) {
		Str name = ls.data[i].name;
		if (name.len > 0 && name.s[0] == '.') {
			continue;
		}
		Str child_rel = rel.len == 0 ? str_dup(a, name) : path_join(a, rel, name);
		if (ls.data[i].kind == OS_DIR) {
			OsErr err = walk_list(os, a, root, child_rel, files);
			if (!err.ok) {
				return err;
			}
		} else if (ls.data[i].kind == OS_FILE && is_c_source(name)) {
			*vec_push(files, a) = child_rel;
		}
	}
	return (OsErr){ .ok = true };
}

static OsErr
sync_discover(Os *os, Arena *a, Str root, StrVec *files)
{
	files->data = NULL;
	files->len = 0;
	files->cap = 0;
	if (git_list(os, a, root, files)) {
		return (OsErr){ .ok = true };
	}
	files->data = NULL;
	files->len = 0;
	files->cap = 0;
	return walk_list(os, a, root, (Str){0}, files);
}

static bool
sync_current(Os *os, Arena scratch, Str seg_path, Str rel, i64 size, i64 mtime_ns)
{
	/* TODO: read only the header once a raw read/pread seam exists */
	OsFile seg = os_read_file(os, &scratch, seg_path);
	if (!seg.ok) {
		return false;
	}
	SegHead h = segment_head(seg.text);
	if (!h.ok || h.format != SEG_FORMAT) {
		return false;
	}
	if (!str_eq(h.path, rel)) {
		return false;
	}
	if (h.path_hash != str_hash(rel)) {
		return false;
	}
	if (h.src_size != size || h.mtime_ns != mtime_ns) {
		return false;
	}
	return true;
}

static OsErr
sync_store(Os *os, Arena scratch, Str seg_path, Str rel, Str src, i64 size, i64 mtime_ns)
{
	Parsed parsed = parse_source(os, &scratch, rel, src);
	SegMeta meta = {0};
	meta.path = rel;
	meta.src_size = size;
	meta.mtime_ns = mtime_ns;
	meta.src_hash = str_hash(src);
	meta.path_hash = str_hash(rel);

	Str tmp = str_cat(&scratch, seg_path, S(".tmp"));
	OsFd fd = os_create(os, scratch, tmp);
	if (!fd.ok) {
		return (OsErr){ .err = fd.err };
	}
	OsErr err = segment_write(os, scratch, fd.fd, parsed, meta);
	OsErr close_err = os_close(os, fd.fd);
	if (!err.ok) {
		(void)os_unlink(os, scratch, tmp);
		return err;
	}
	if (!close_err.ok) {
		(void)os_unlink(os, scratch, tmp);
		return close_err;
	}
	OsErr rn = os_rename(os, scratch, tmp, seg_path);
	if (!rn.ok) {
		(void)os_unlink(os, scratch, tmp);
		return rn;
	}
	return (OsErr){ .ok = true };
}

static void
sync_sweep(Os *os, Arena *a, Str seg_dir, StrVec *files, SyncStats *st, Out *log)
{
	OsListing ls = os_listing(os, a, seg_dir);
	if (!ls.ok) {
		return;
	}
	for (Size i = 0; i < ls.len; ++i) {
		Arena scratch = *a;
		Str name = ls.data[i].name;
		Str full = path_join(&scratch, seg_dir, name);
		if (str_match(name, S(".tmp"), STR_TAIL)) {
			OsErr err = os_unlink(os, scratch, full);
			if (err.ok) {
				st->removed++;
				out_strv(log, S("removed "), name, S("\n"));
			}
			continue;
		}
		if (!str_match(name, S(".seg"), STR_TAIL)) {
			continue;
		}
		OsFile seg = os_read_file(os, &scratch, full);
		bool remove = false;
		Str rpath = {0};
		if (!seg.ok) {
			remove = true;
		} else {
			SegHead h = segment_head(seg.text);
			if (!h.ok || h.format != SEG_FORMAT) {
				remove = true;
			} else if (!strs_has(files->data, files->len, h.path)) {
				remove = true;
				rpath = h.path;
			}
		}
		if (remove) {
			OsErr err = os_unlink(os, scratch, full);
			if (err.ok) {
				st->removed++;
				out_strv(log, S("removed "));
				if (rpath.s != NULL) {
					out_str(log, rpath);
				} else {
					out_str(log, name);
				}
				out_str(log, S("\n"));
			}
		}
	}
}

static int
cmd_sync(Os *os, AppCtx *ctx, Str *args, Size nargs)
{
	bool quiet = false;
	Str root_arg = {0};
	OptCtx o = { .args = args, .nargs = nargs };
	while (opt_next(&o)) {
		Str arg = {0};
		if (opt(&o, 'q', S("quiet"))) {
			quiet = true;
		} else if (opt(&o, 0, S("root")) && opt_arg(&o, &arg)) {
			root_arg = arg;
		}
	}
	if (o.err) {
		Out *err = out_create(&ctx->mem, os, 2, 1024);
		out_strv(err, S("dexter: option `"), o.flag, S("`: "), OPT_ERR_MSG[o.err], S("\n"));
		out_flush(err);
		return 2;
	}
	if (o.nargs > 0) {
		Out *err = out_create(&ctx->mem, os, 2, 1024);
		out_strv(err, S("dexter: unexpected argument: "), o.args[0], S("\n"));
		out_flush(err);
		return 2;
	}

	Arena a = ctx->mem;
	Out *out = out_create(&a, os, quiet ? -2 : 1, 4096);
	Out *err = out_create(&a, os, 2, 1024);

	PathRes root = sync_root(os, &a, ctx, root_arg);
	if (root.path.s == NULL) {
		out_strv(err, S("dexter: "), sync_err_path(root.err), S("\n"));
		out_flush(err);
		return 1;
	}
	PathRes cache = sync_cache_base(&a, ctx);
	if (cache.path.s == NULL) {
		out_strv(err, S("dexter: "), sync_err_path(cache.err), S("\n"));
		out_flush(err);
		return 1;
	}
	Str index = sync_index_dir(&a, cache.path, root.path);
	OsErr ensure = sync_ensure(os, &a, index, root.path);
	if (!ensure.ok) {
		out_strv(err, S("dexter: cannot prepare index: "), sync_err_path(ensure.err), S("\n"));
		out_flush(err);
		return 1;
	}

	Str lock_path = path_join(&a, index, S("lock"));
	OsLock lock = os_lock(os, a, lock_path);
	if (lock.code == OS_LOCK_BUSY) {
		out_str(err, S("dexter: another sync is running\n"));
		out_flush(err);
		return 0;
	}
	if (lock.code != OS_LOCK_OK) {
		out_strv(err, S("dexter: cannot lock index: "), sync_err_path(lock.err), S("\n"));
		out_flush(err);
		return 1;
	}

	{
		OsErr fmt = sync_format(os, &a, index);
		if (!fmt.ok) {
			out_strv(err, S("dexter: cannot prepare index: "), sync_err_path(fmt.err), S("\n"));
			out_flush(err);
			(void)os_close(os, lock.fd);
			return 1;
		}
	}

	StrVec files = {0};
	OsErr disc = sync_discover(os, &a, root.path, &files);
	if (!disc.ok) {
		out_strv(err, S("dexter: cannot list sources: "), sync_err_path(disc.err), S("\n"));
		out_flush(err);
		(void)os_close(os, lock.fd);
		return 1;
	}
	sort_str(files.data, files.len);
	u8 *keep = arena_array_zero(&a, u8, files.len);

	SyncStats st = {0};
	Str seg_dir = path_join(&a, index, S("seg"));
	for (Size i = 0; i < files.len; ++i) {
		Arena scratch = a;
		Str rel = files.data[i];
		Str abs = path_join(&scratch, root.path, rel);
		OsStat stt = os_stat(os, scratch, abs);
		st.files++;
		Str seg_path = segment_path(&scratch, seg_dir, rel);
		if (!stt.ok) {
			if (str_eq(stt.err, S("no such file or directory"))) {
				OsErr rm = os_unlink(os, scratch, seg_path);
				if (rm.ok) {
					st.removed++;
					out_strv(out, S("removed "), rel, S("\n"));
				}
				continue;
			}
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), sync_err_path(stt.err), S("\n"));
			keep[i] = 1;
			continue;
		}
		if (stt.kind != OS_FILE) {
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": not a regular file\n"));
			keep[i] = 1;
			continue;
		}
		keep[i] = 1;
		if (sync_current(os, scratch, seg_path, rel, stt.size, stt.mtime_ns)) {
			st.skipped++;
			continue;
		}
		OsFile src = os_read_file(os, &scratch, abs);
		if (!src.ok) {
			if (str_eq(src.err, S("no such file or directory"))) {
				OsErr rm = os_unlink(os, scratch, seg_path);
				if (rm.ok) {
					st.removed++;
					out_strv(out, S("removed "), rel, S("\n"));
				}
				keep[i] = 0;
				continue;
			}
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), sync_err_path(src.err), S("\n"));
			continue;
		}
		OsErr wr = sync_store(os, scratch, seg_path, rel, src.text, stt.size, stt.mtime_ns);
		if (!wr.ok) {
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), sync_err_path(wr.err), S("\n"));
			continue;
		}
		st.indexed++;
		out_strv(out, S("indexed "), rel, S("\n"));
	}

	StrVec live = {0};
	for (Size i = 0; i < files.len; ++i) {
		if (keep[i]) {
			*vec_push(&live, &a) = files.data[i];
		}
	}
	sync_sweep(os, &a, seg_dir, &live, &st, out);

	out_strv(out, S("files="));
	out_i64(out, st.files);
	out_strv(out, S(" indexed="));
	out_i64(out, st.indexed);
	out_strv(out, S(" skipped="));
	out_i64(out, st.skipped);
	out_strv(out, S(" removed="));
	out_i64(out, st.removed);
	out_strv(out, S(" errors="));
	out_i64(out, st.errors);
	out_str(out, S("\n"));
	out_flush(out);
	out_flush(err);
	(void)os_close(os, lock.fd);
	if (st.errors > 0) {
		return 1;
	}
	return 0;
}

//// entry

static int
dexter_run(Os *os, AppCtx *ctx)
{
	Arena scratch = ctx->mem;
	Out *err = out_create(&scratch, os, 2, 4096);
	if (ctx->nargs < 1) {
		out_str(err, S(
			"usage: dexter <command> [options]\n"
			"\n"
			"commands:\n"
			"  sync    [-q] [--root DIR]   reindex the sources under DIR\n"
			"  def     NAME                jump to the definition of NAME\n"
			"  refs    NAME                list every occurrence of NAME\n"
			"  callers NAME                list every caller of NAME\n"
			"\n"
			"only sync is implemented yet\n"));
		out_flush(err);
		return 2;
	}

	Str cmd = ctx->args[0];
	Str *args = ctx->args + 1;
	Size nargs = ctx->nargs - 1;
	if (str_eq(cmd, S("sync"))) {
		return cmd_sync(os, ctx, args, nargs);
	}

	out_str(err, S(
		"usage: dexter <command> [options]\n"
		"\n"
		"commands:\n"
		"  sync    [-q] [--root DIR]   reindex the sources under DIR\n"
		"  def     NAME                jump to the definition of NAME\n"
		"  refs    NAME                list every occurrence of NAME\n"
		"  callers NAME                list every caller of NAME\n"
		"\n"
		"only sync is implemented yet\n"));
	out_flush(err);
	return 2;
}
