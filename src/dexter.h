// cross-module declarations for the unity build (included once by dexter.c)
//
// not standalone: dexter.c's prelude (width typedefs, base macros) comes
// first. included exactly once by construction -- every TU reaches it only
// via dexter.c -- so there is no include guard; a second inclusion fails
// loudly with redefinitions. holds the types/constants shared across
// modules, plus prototypes for everything not defined in core.c (grouped
// under the defining file below): core.c comes first in the include
// chain, so its definitions precede every use and need no declaration
// here. subsystem-local symbols get no declaration anywhere

//// core types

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

#define STR_WS S(" \t\n\r")

typedef struct {
	u8 *beg;
	u8 *end;
} Arena;

enum { ARENA_ZERO = 0x1, ARENA_SOFTFAIL = 0x2 };

// opaque: main_posix.c defines it, a test platform defines its own
typedef struct Os Os;

// complete type in sync.c, its only consumer; the seam only names it
typedef struct Worker Worker;

// opaque: parse.c casts it to the real language type at its two parser
// sites; a Grammar is never completed anywhere
typedef struct Grammar Grammar;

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

typedef struct {
	u8  *buf;
	u8  *off;
	u8  *end;
	Os  *os;
	iptr fd;
	bool err; // sticky: the first failed write turns every later one into a no-op (the session clears it per request)
} Out;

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

typedef struct { Str text; bool ok; } PctRes;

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

typedef struct { Size line, col; bool ok; } AtHit;

//// macros

// 37 chunks: 8, 16, 32, ... up to 2^40-8 elements in total; {0} is empty and
// chunks are allocated once and never moved (see the bag helpers in core.c)
#define BAG(T) \
	T *bag_chunks[37]; \
	Size len

#define out_strv(O, ...) \
	out_strv_((O), (Str []){ __VA_ARGS__ }, ARRLEN((Str []){ __VA_ARGS__ }))

//// segment types

// index record: sorted here, laid out by the segment format
// 16 bytes on disk: an i32 name offset, an i32 scope offset (-1 for none), i32
// line, u16 col and the two one-byte role fields (kind, attr)
// col stays u16: packed record field, clamped at emit (the clamp is the contract)
typedef struct {
	i32 name;  // name index while building, name-blob offset on disk
	i32 scope; // name index while building, name-blob offset on disk, -1 = none
	i32 line;
	u16 col;
	u8  kind;
	u8  attr;
} Rec;

typedef struct { BAG(Rec); } RecBag;

// a building name: the text slice plus the raw slot it was pushed at, so
// sorting by text can still remap records to their unique rank
typedef struct {
	u8 *s;
	i32 len;
	i32 orig;
} NameEnt;

typedef struct { BAG(NameEnt); } NameBag;
typedef struct { BAG(Str); } StrBag;

typedef struct {
	StrBag names; // sorted and unique; len is the unique count
	RecBag recs;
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
	i32  format;
	i64  name_count;
	i64  names_bytes;
	i64  rec_count;
	i64  src_size;
	i64  mtime_ns;
	u64  src_hash;
	u64  path_hash;
	Size front_len;
} SegHead;

// completed in segment.c, the only file that touches its fields
typedef struct SegEntry SegEntry;

typedef struct {
	Arena     pool;
	Arena     rewind; // the empty pool, assigned back on flush; never allocated through
	SegEntry *root;
} SegsStore;

enum { SEGS_WANT_RECS = 0x1 };

// a segment's place in a `def` walk: `idx` indexes the listing, `score`
// counts the path components it shares with the buffer file; sorted by
// score descending, `idx` ascending on ties, so ties keep listing order
typedef struct { Size idx; Size score; } SegOrder;

enum {
	SEG_MAGIC_LEN = 8,
	SEG_HEADER_LEN = 80,
	SEG_REC_LEN = 16,
	SEG_FORMAT = 4,
	SEG_CODEC = 0,
};

// a blob offset in a segment, or a scope's text in one: -1/empty when absent,
// `ok` false when what was read is damaged
typedef struct { i32 off; bool ok; } OffHit;
typedef struct { Str text; bool ok; } ScopeHit;

// a canonical segment name parsed to its hash: `ok` false when the name is
// not exactly 16 uppercase hex digits + `.seg`
typedef struct { u64 hash; bool ok; } SegHash;

// one segment load: `recs.s == NULL` when records weren't loaded,
// non-NULL (len 0 allowed) when they were; `defs` is the PA_DEF records
// retained in the session pool, NULL when none are retained
typedef struct {
	Str     front; // NULL when !ok
	SegHead head;
	Str     recs;  // NULL when not loaded; non-NULL (possibly len 0) when loaded
	Str     defs;
	bool    ok;
} SegLoad;

//// parse types

enum { LANG_NONE = 0, LANG_C, LANG_CPP, LANG_COUNT };

// what a name is: the symbol kind for a definition/declaration, the best guess
// for a reference
enum {
	PK_NAME = 0, // a plain name, or a reference whose kind is unknown
	PK_FUNC,
	PK_TYPE,
	PK_VAR,
	PK_FIELD,
	PK_ENUM,
	PK_MACRO,
	PK_PARAM,
};

// how a name appears
enum {
	PA_NONE = 0,
	PA_DEF,
	PA_DECL,
	PA_CALL,
	PA_USE,
	PA_ASSIGN,
};

typedef const Grammar *GrammarFn(void);

typedef struct { i32 loaded; OsError err[LANG_COUNT]; } InitLangsRes;

//// sync and query types

// lookup output modes, shared with query.c (which is included after sync.c,
// so the session loop needs the enum and the prototype up here)
enum { LOOKUP_CLI = 0, LOOKUP_TSV };
// which records a query answers: one bit per parse attribute
enum { Q_ALL = 0xFF, Q_DEF = 1 << PA_DEF, Q_CALL = 1 << PA_CALL, Q_ASSIGN = 1 << PA_ASSIGN };

typedef struct {
	Str     path;
	OsError err;
} PathRes;

typedef struct {
	StrVec  files;
	OsError err;
	bool    git; // the listing came from git ls-files, not the walk
} DiscoverRes;

typedef struct {
	DiscoverRes disc;
	bool        has_disc;
} DiscoverIn;

typedef struct {
	Str     root;
	Str     index;
	OsError err;
} IndexRes;

// the retained file table a session keeps across refreshes: paths and
// stats in the keep arena, sorted by path; `langs` is a LANG_COUNT table.
// sorted by path: the retained refresh merges it line-by-line with the
// sorted discovery list (survivors keep their path and stat slots),
// workers are addressed by index, and lookup is binary search — a
// hash-trie would need a collect-and-sort rebuild to diff deletes and
// gains nothing at repo scale
typedef struct {
	StrVec     files;
	OsStat    *stats;
	GrammarFn **langs;
	bool       git;
} FileTable;

//// prototypes

// running out is non-local: the platform writes one line and exits
_Noreturn static void os_oom(void);

// platform seam: declared here, implemented by main_posix.c or a test
//   os_read_file: the whole regular file into `a`; a file larger than the
//     arena's free space is an error, never os_oom()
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
static OsWatcher     os_watch_open(Os *os, Arena *a);
static OsError       os_watch_close(Os *os, iptr watch);
static OsError       os_watch_add(Os *os, iptr watch, Str dir, Arena *a);
static OsError       os_watch_remove(Os *os, iptr watch, Str dir, Arena scratch);
static OsWatchEvents os_watch_drain(Os *os, iptr watch, WatchEvent *evs, Size max, Arena *a);

//////// utils.c

static bool     path_abs(Str p);
static bool     path_is_under(Str s, Str pre);
static Str      path_rel_under(Str root, Str abs);
static bool     path_has_dot_component(Str rel);
static Str      path_join(Arena *a, Str dir, Str name);
static Str      path_parent(Str p);
static Str      path_canon(Arena *a, Str base, Str p);
static Size     path_common_score(Str src_rel, Str buf_rel);

//////// segment.c

static OsError  segment_write(Os *os, iptr fd, Parsed parsed, SegMeta meta, Arena scratch);
static SegHead  segment_head(Str bytes);
static bool     segment_data_ok(Str bytes, SegHead h);
static SegLoad  segment_load(SegsStore *store, Os *os, Arena *a, Str seg_path, int flags);
static OffHit   segment_name_off(Str front, SegHead h, Str name);
static ScopeHit segment_scope_str(Str front, SegHead h, i32 off);
static Str      segment_name(Arena *a, Str rel);
static SegHash  segment_name_hash(Str name);
static Str      segment_path(Arena *a, Str seg_dir, Str rel);
static void     segs_invalidate(SegsStore *store, Str name);
static void     segs_clear(SegsStore *store);

//////// sort.c

static void     sort_str(Str *v, Size n);
static void     sort_nameent(NameBag *v);
static void     sort_rec(RecBag *v);
static void     sort_segorder(SegOrder *v, Size n);
static Size     strs_lower_bound(Str *v, Size n, Str key);
static Size     strs_bsearch(Str *v, Size n, Str key);
static Size     strs_sortuniq(Str *v, Size n);

//////// parse.c

static u8           lang_of(Str rel);
static InitLangsRes parse_init_langs(Os *os, Arena *a, StrVec files, GrammarFn **langs);
static Parsed       parse_source(GrammarFn *langs[], Arena *a, Str rel, Str src);

//////// sync.c

static IndexRes    sync_find(Os *os, Arena *a, AppCtx *ctx, Str path_arg);
static DiscoverRes sync_discover(Os *os, Arena *a, Str root);
static bool        sync_refresh_dirty(Os *os, AppCtx *ctx, Str root, Str index,
                                      Str seg_dir, FileTable *tab, Arena *perm,
                                      StrVec *dirty, StrVec *del, Arena *req,
                                      bool force);
static int         sync_update_disc(Os *os, AppCtx *ctx, Str root, Str index, Out *out, Out *err, Arena *keep, FileTable *tab, DiscoverIn pre, Arena scratch);
static int         sync_update(Os *os, AppCtx *ctx, Str root, Str index, Out *out, Out *err, Arena *keep, FileTable *tab, Arena scratch);
static PathRes     sync_init_root(Os *os, Arena *a, AppCtx *ctx, Str root_arg);
static OsLock      sync_lock_index(Os *os, Str index, Out *err, Arena scratch);
static bool        sync_layout_current(Os *os, Str index, Arena scratch);
static int         sync_finish(Os *os, iptr lock_fd, int status, Out *out, Out *err);
static int         cmd_init(Os *os, AppCtx *ctx, Cli cli);

//////// query.c

static int         lookup_prepared(Os *os, AppCtx *ctx, Str root, Str index, Cli cli, u8 attr_mask, int mode, SegsStore *store, Arena scratch);
static int         cmd_lookup(Os *os, AppCtx *ctx, Cli cli, u8 attr_mask);
static int         cmd_vim_highlight(Os *os, AppCtx *ctx, Cli cli);

//////// session.c

static int         cmd_session(Os *os, AppCtx *ctx, Cli cli);
