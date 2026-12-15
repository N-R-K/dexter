// building blocks shared by every part (included by dexter.c)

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

// complete type in sync.c, its only consumer; the seam only names it
typedef struct Worker Worker;

enum { OS_FILE = 1, OS_DIR, OS_OTHER };
typedef enum { OS_STAT_FOLLOW = 1 << 0 } OsStatFlags;

// every primitive returns its payload with an error: `err_ok` says it worked,
// otherwise `text` holds a static, lower case clause and `code` the refusal the
// core may act on. the payload is not meaningful on failure (os_listing keeps
// the entries it had already pushed: ignore them). no errno escapes.
enum { OS_ERR_NONE = 0, OS_ERR_FAIL, OS_ERR_MISSING, OS_ERR_WOULDBLOCK };

typedef struct { u8 code; Str text; } OsError;
typedef struct { iptr fd; OsError err; } OsFd;
typedef struct { Str text; OsError err; } OsFile;
typedef struct { i64 size; i64 mtime_ns; u8 kind; OsError err; } OsStat;
typedef struct { Str name; u8 kind; } OsEnt;
typedef struct { OsEnt *data; Size len, cap; OsError err; } OsListing;

typedef struct { iptr fd; OsError err; } OsLock;
typedef struct { Str out; i32 status; OsError err; } OsSpawn;
typedef struct { iptr sym; OsError err; } OsSymbol;

// `s` slices the caller's buffer; a zero length with no error is EOF
typedef struct { Str s; OsError err; } OsRead;

// an opaque backend handle for a set of directory watches; the core never
// sees a wd, an fd, a mask or a raw backend event
typedef struct { iptr watch; OsError err; } OsWatcher;
typedef struct { Str path; i32 flags; } WatchEvent; // path absolute, in the drain caller's arena
typedef struct { Size len; OsError err; } OsWatchEvents; // events filled: evs[0..len)

enum {
	WATCH_CHANGED    = 1 << 0,
	WATCH_CREATED    = 1 << 1,
	WATCH_DELETED    = 1 << 2,
	WATCH_MOVED_FROM = 1 << 3,
	WATCH_MOVED_TO   = 1 << 4,
	WATCH_ISDIR      = 1 << 5,
	WATCH_OVERFLOW   = 1 << 6, // path empty: events were lost, do a full refresh
};

static bool
err_ok(OsError err)
{
	return err.code == OS_ERR_NONE;
}

// a refusal that is already described by the platform or the core
static OsError
err_fail(Str text)
{
	return (OsError){ .code = OS_ERR_FAIL, .text = text };
}

typedef struct {
	u8  *buf;
	u8  *off;
	u8  *end;
	Os  *os;
	iptr fd;
	bool err; // sticky: the first failed write turns every later one into a no-op (the session clears it per request)
} Out;

static Out out_silent(void);

// what the platform knows and the core needs; shiba's shape
typedef struct {
	Arena mem;   // the platform's block; copy it by value for scratch
	Arena work;  // the arena commands allocate from: == mem one-shot, a carve of it in a session
	Arena perm;  // session only: the retained carve out of work, front kept current; empty otherwise
	Out  *out;   // buffered stdout, recreated by each dexter_run
	Out  *err;   // buffered stderr, recreated by each dexter_run
	Str  *args;  // argv[1..], borrowed from the platform
	Size  nargs;
	Str   cwd;   // absolute, borrowed
	i32   ncpu;  // logical processors, at least 1
	struct { // raw environment values, borrowed
		Str DEXTER_NTHREADS; // s == NULL when unset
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

// the command line as dexter_run collects it: every field stays absent
// (`s == NULL`) until its option is seen, and a command reads these instead of
// looking at argv again
typedef struct {
	Str  root; // init's optional ROOT operand
	Str  path; // a query's optional --path PATH
	Str  name; // the one NAME the read commands take
	Size at_line, at_col; // --at LINE:COL, 1-based; 0 when absent
	bool has_at;
} Cli;

typedef struct {
	Str  *data;
	Size  len;
	Size  cap;
} StrVec;

// 37 chunks: 8, 16, 32, ... up to 2^40-8 elements in total; {0} is empty and
// chunks are allocated once and never moved (see the bag helpers below)
#define BAG(T) \
	T *bag_chunks[37]; \
	Size len

typedef struct { BAG(Str); } StrBag;
typedef struct { BAG(i32); } I32Bag;

//// platform seam: declared here, implemented by main_posix.c or a test

// running out is non-local: the platform writes one line and exits
_Noreturn static void oom(void);

//   os_read_file: the whole regular file into `a`; a file larger than the
//     arena's free space is an error, never oom()
//   os_listing: one level, "." and ".." skipped, names copied into `a`,
//     filesystem order, no sorting
//   os_stat: lstat by default; OS_STAT_FOLLOW uses stat and reports the target
//   os_create: truncating, never follows a symlink
//   os_mkdir: one level; an existing directory is success, anything else
//     already at the path is an error
//   os_write: all the bytes or an error
//   os_spawn: execvp, no shell; stdout captured into `a`, stderr discarded
//   os_symbol: appends the platform library extension to `lib`, loads it by
//     bare soname (the platform search path, never a path in `lib`), and
//     resolves `symbol` in it; the address comes back in `sym` as an `iptr`,
//     the library is never closed, and a failure's text is copied into `a`
// every query refreshes under the exclusive lock: contenders wait and rerun
// freshness rather than failing busy or reading before the first update finishes
//   os_lock: blocking exclusive flock, retrying interruptions; fd holds it
//     until os_close
static OsFile    os_read_file(Os *os, Arena *a, Str path);
static OsListing os_listing(Os *os, Arena *a, Str path);
static OsStat    os_stat(Os *os, Str path, OsStatFlags flags, Arena scratch);
static OsFd      os_create(Os *os, Str path, Arena scratch);
static OsError   os_write(Os *os, iptr fd, u8 *buf, Size len);
static OsError   os_close(Os *os, iptr fd);
static OsError   os_rename(Os *os, Str from, Str to, Arena scratch);
static OsError   os_unlink(Os *os, Str path, Arena scratch);
static OsError   os_mkdir(Os *os, Str path, Arena scratch);
static OsSpawn   os_spawn(Os *os, Arena *a, Str *argv, Size nargs);
static OsLock    os_lock(Os *os, Str path, Arena scratch);
static OsSymbol  os_symbol(Os *os, Arena *a, Str lib, Str symbol);
//   os_parallel: run fn(ws+i) for i in [0, n), ws+0 on the caller and the rest
//     on new threads; a slot whose thread cannot start is skipped (the
//     shared queue in fn still covers its share). Returns when all have
//     ended; n == 1 runs fn(ws) on the caller alone
static void      os_parallel(Os *os, Worker *ws, i32 n, void (*fn)(Worker *));
//   os_read: up to `len` bytes from `fd` into `buf`, allocating nothing;
//     interruptions retry inside, a nonblocking fd with nothing ready
//     reports OS_ERR_WOULDBLOCK
static OsRead    os_read(Os *os, iptr fd, u8 *buf, Size len);
//   watches report changes to entries directly inside a watched directory
//     (non-recursive). `os_watch_add` is idempotent, and re-adding a renamed
//     directory updates its registry path. `os_watch_open` and
//     `os_watch_add` allocate the backend's retained state in `a`, so it
//     must outlive the watcher; `os_watch_drain` allocates the event paths
//     in its `a`, so they are consumed before the caller rewinds it.
//     `os_watch_remove` retains nothing and takes scratch by value, like
//     `os_stat`. `os_watch_drain` is nonblocking, returns at most `max`
//     events, and nothing pending is lost silently: excess stays pending
//     for the next drain, and a kernel overflow surfaces as one
//     WATCH_OVERFLOW event
static OsWatcher    os_watch_open(Os *os, Arena *a);
static OsError      os_watch_close(Os *os, iptr watch);
static OsError      os_watch_add(Os *os, iptr watch, Str dir, Arena *a);
static OsError      os_watch_remove(Os *os, iptr watch, Str dir, Arena scratch);
static OsWatchEvents os_watch_drain(Os *os, iptr watch, WatchEvent *evs, Size max, Arena *a);

// source bytes feed i32 offsets/lines in core, so the bound is enforced
// once here, not per platform; os_read_file already stats, kind-checks
// and arena-checks underneath
static OsFile
read_source_file(Os *os, Arena *a, Str path)
{
	Arena rewind = *a;
	OsFile f = os_read_file(os, a, path);
	if (err_ok(f.err) && f.text.len > MAXOF(i32)) {
		*a = rewind; // drop the oversized text, do not keep it in the arena
		return (OsFile){ .err = err_fail(S("file too large")) };
	}
	return f;
}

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

// gives back everything allocated after `p`, which the caller must own
static void
arena_rewind(Arena *a, u8 *p)
{
	ASSERT(p <= a->beg);
	a->beg = p;
}

#define arena_item(A, T)      ((T *)arena_alloc((A), 1, SIZEOF(T), (Size)_Alignof(T), ARENA_ZERO))
#define arena_array(A, T, N)  ((T *)arena_alloc((A), (N), SIZEOF(T), (Size)_Alignof(T), 0))
#define arena_array_zero(A, T, N) ((T *)arena_alloc((A), (N), SIZEOF(T), (Size)_Alignof(T), ARENA_ZERO))
#define arena_item_soft(A, T) ((T *)arena_alloc((A), 1, SIZEOF(T), (Size)_Alignof(T), ARENA_ZERO | ARENA_SOFTFAIL))
#define arena_array_soft(A, T, N) ((T *)arena_alloc((A), (N), SIZEOF(T), (Size)_Alignof(T), ARENA_SOFTFAIL))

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

// str_dup that reports failure as {NULL, 0} instead of taking the oom path
static Str
str_dup_soft(Arena *a, Str s)
{
	ASSERT_VALID_STR(s);
	Str ret = { arena_array_soft(a, u8, s.len), s.len };
	if (ret.s == NULL) {
		return (Str){0};
	}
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

static Out
out_silent(void)
{
	Out ret = { .fd = -2 };
	ret.buf = ret.off = ret.end = (u8 *)"";
	return ret;
}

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
		out->err = !err_ok(os_write(out->os, out->fd, out->buf, n));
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
out_byte(Out *out, u8 ch)
{
	out_str(out, (Str){ &ch, 1 });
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

// percent codec: unreserved bytes pass through, every other byte is %HH
// with uppercase hex. this is the session protocol's string encoding;
// the set matches the URI encoding the Vim client uses, so tabs, newlines
// and `%` itself can never break a line's framing
static bool
pct_plain(u8 ch)
{
	return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z')
		|| (ch >= 'a' && ch <= 'z') || ch == '-' || ch == '_' || ch == '.' || ch == '~';
}

static void
out_str_pct(Out *out, Str s)
{
	ASSERT_VALID_STR(s);
	static const u8 hex[] = "0123456789ABCDEF";
	for (Size i = 0; i < s.len && !out->err; ++i) {
		u8 ch = s.s[i];
		if (pct_plain(ch)) {
			out_byte(out, ch);
		} else {
			u8 buf[3] = { '%', hex[ch >> 4], hex[ch & 0xf] };
			out_str(out, (Str){ buf, ARRLEN(buf) });
		}
	}
}

typedef struct { Str text; bool ok; } PctRes;

static int
pct_hexval(u8 ch)
{
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	if (ch >= 'A' && ch <= 'F') {
		return ch - 'A' + 10;
	}
	if (ch >= 'a' && ch <= 'f') {
		return ch - 'a' + 10;
	}
	return -1;
}

// a `%` not followed by two hex digits is `ok == false`; `text` then holds
// the decoded prefix, which the caller must not use
static PctRes
str_pct_decode(Arena *a, Str s)
{
	ASSERT_VALID_STR(s);
	u8 *buf = arena_array(a, u8, s.len);
	Size n = 0;
	for (Size cur = 0; cur < s.len;) {
		u8 ch = s.s[cur];
		if (ch != '%') {
			buf[n++] = ch;
			++cur;
			continue;
		}
		if (s.len - cur < 3) {
			return (PctRes){ { buf, n }, false };
		}
		int hi = pct_hexval(s.s[cur + 1]);
		int lo = pct_hexval(s.s[cur + 2]);
		if (hi < 0 || lo < 0) {
			return (PctRes){ { buf, n }, false };
		}
		buf[n++] = (u8)(hi * 16 + lo);
		cur += 3;
	}
	return (PctRes){ { buf, n }, true };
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

//// segmented arrays (bag)

static Size
bag__level(Size i)
{
	// i+8 is in [2^(c+3), 2^(c+4)); the first chunk holds 8 elements
	return (Size)(60 - __builtin_clzll((u64)i + 8));
}

static Size
bag__offset(Size i, Size c)
{
	return (Size)((u64)i - (((u64)8 << c) - 8));
}

static void *
bag__push(void **chunks, Arena *a, Size *len, Size esz, Size align)
{
	ASSERT(*len >= 0 && (u64)*len < (((u64)1 << 40) - 8));
	Size i = (*len)++;
	Size c = bag__level(i);
	if (chunks[c] == NULL) {
		chunks[c] = arena_alloc(a, (Size)8 << c, esz, align, 0);
	}
	return (u8 *)chunks[c] + bag__offset(i, c) * esz;
}

static void *
bag__at(void **chunks, Size i, Size len, Size esz)
{
	ASSERT(i >= 0 && i < len);
	Size c = bag__level(i);
	ASSERT(chunks[c] != NULL);
	return (u8 *)chunks[c] + bag__offset(i, c) * esz;
}

#define bag_push(V, A) ( \
	(__typeof__((V)->bag_chunks[0])) bag__push( \
		(void **)(V)->bag_chunks, (A), &(V)->len, \
		SIZEOF((V)->bag_chunks[0][0]), \
		(Size)_Alignof(__typeof__((V)->bag_chunks[0][0]))) \
)

#define bag_at(V, I) ( \
	(__typeof__((V)->bag_chunks[0])) bag__at( \
		(void **)(V)->bag_chunks, (I), (V)->len, \
		SIZEOF((V)->bag_chunks[0][0])) \
)

//// hex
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

// parse_i64's verdict: PARSE_OK carries the value in [lo, hi]; an empty `s`
// is PARSE_EMPTY, never 0, and a magnitude past i64 range is reported against
// the bound it passed (positive overflow is PARSE_TOO_HIGH, negative too low)
enum {
	PARSE_OK = 0,
	PARSE_EMPTY,
	PARSE_INVALID,
	PARSE_TOO_LOW,
	PARSE_TOO_HIGH,
};
typedef struct { i64 val; int err; } I64Res;

// a whole decimal i64 in `s` (one optional leading '-') within [lo, hi]
static I64Res
parse_i64(Str s, i64 lo, i64 hi)
{
	I64Res ret = {0};
	ASSERT(lo <= hi);
	if (s.len <= 0) {
		ret.err = PARSE_EMPTY;
		return ret;
	}
	bool neg = s.s[0] == '-';
	Size i = neg ? 1 : 0;
	if (i >= s.len) {
		ret.err = PARSE_INVALID;
		return ret;
	}
	u64 limit = (u64)MAXOF(i64) + (neg ? 1 : 0);
	u64 mag = 0;
	bool over = false;
	for (; i < s.len; ++i) {
		if (s.s[i] < '0' || s.s[i] > '9') {
			ret.err = PARSE_INVALID;
			return ret;
		}
		u64 d = (u64)(s.s[i] - '0');
		if (over) {
			continue; // keep scanning: a bad digit outranks the overflow
		}
		if (mag > (limit - d) / 10) {
			over = true;
			continue;
		}
		mag = mag * 10 + d;
	}
	if (over) {
		ret.err = neg ? PARSE_TOO_LOW : PARSE_TOO_HIGH;
		return ret;
	}
	if (!neg) {
		ret.val = CAST(i64, mag);
	} else if (mag == (u64)MAXOF(i64) + 1) {
		ret.val = MINOF(i64);
	} else {
		ret.val = -CAST(i64, mag);
	}
	if (ret.val < lo) {
		ret.err = PARSE_TOO_LOW;
		ret.val = 0;
	} else if (ret.val > hi) {
		ret.err = PARSE_TOO_HIGH;
		ret.val = 0;
	}
	return ret;
}

// an --at LINE:COL value: both halves positive i32-bounded values; the
// session protocol parses the same field, so this lives with the other
// core parsers
typedef struct { Size line, col; bool ok; } AtHit;

static AtHit
at_parse(Str s)
{
	AtHit ret = {0};
	StrPair pair = str_chop(s, ':', 0x0);
	if (!pair.found || str_index(pair.tail, ':', 0x0) >= 0) {
		return ret;
	}
	I64Res line = parse_i64(pair.head, 1, CAST(i64, MAXOF(i32)));
	I64Res col = parse_i64(pair.tail, 1, CAST(i64, MAXOF(i32)));
	if (line.err != PARSE_OK || col.err != PARSE_OK) {
		return ret;
	}
	ret.line = line.val;
	ret.col = col.val;
	ret.ok = true;
	return ret;
}

//// serialization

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
out_i32le(Out *out, i32 v)
{
	out_u32le(out, (u32)v);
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

static i32
load_i32le(const u8 *p)
{
	return (i32)load_u32le(p);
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
	return (i64)load_u64le(p);
}

//// chibihash64 v2

static u64
rotl64(u64 x, int n)
{
	return (x << n) | (x >> (-n & 63));
}

static u64
str_hash(Str s)
{
	ASSERT_VALID_STR(s);
	u8 *p = s.s;
	Size l = s.len;

	const u64 K = UINT64_C(0x2B7E151628AED2A7); // digits of e
	u64 seed = 0x67;
	u64 seed2 = rotl64(seed-K, 15) + rotl64(seed-K, 47);
	u64 h[4] = { seed, seed+K, seed2, seed2+(K*K^K) };

	for (; l >= 32; l -= 32) {
		for (int i = 0; i < 4; ++i, p += 8) {
			u64 stripe = load_u64le(p);
			h[i] = (stripe + h[i]) * K;
			h[(i+1)&3] += rotl64(stripe, 27);
		}
	}

	for (; l >= 8; l -= 8, p += 8) {
		h[0] ^= load_u32le(p+0); h[0] *= K;
		h[1] ^= load_u32le(p+4); h[1] *= K;
	}

	if (l >= 4) {
		h[2] ^= load_u32le(p);
		h[3] ^= load_u32le(p + l - 4);
	} else if (l > 0) {
		h[2] ^= p[0];
		h[3] ^= p[l/2] | ((u64)p[l-1] << 8);
	}

	h[0] += rotl64(h[2] * K, 31) ^ (h[2] >> 31);
	h[1] += rotl64(h[3] * K, 31) ^ (h[3] >> 31);
	h[0] *= K; h[0] ^= h[0] >> 31;
	h[1] += h[0];

	u64 x = (u64)s.len * K;
	x ^= rotl64(x, 29);
	x += seed;
	x ^= h[1];

	x ^= rotl64(x, 15) ^ rotl64(x, 42);
	x *= K;
	x ^= rotl64(x, 13) ^ rotl64(x, 31);

	return x;
}

//// cli

static const Str OPT_ERR_MSG[] = {
	[OPT_ERR_UNKNOWN]    = SC("unknown flag"),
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
