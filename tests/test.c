// core over the fake platform: no syscalls, just what the core asks for

#include "../src/dexter.c"

// the fake platform: os_write captures what the core prints (fd 2 is the only
// stream the core has), and every other primitive is a stub until a core path
// calls it.
enum { FAKE_CAP = 1 << 13, FAKE_SEG_FD = 7 };

// declared here, defined in harness.c (included below the fake platform)
static void buf_put(void *dst, const void *src, Size n);
static void buf_put_cstr(char *dst, Size cap, Str s);
static Size fake_count(Str *arr, Size n, Str path);

typedef struct {
	Str  path;
	Str  text;
	u8   kind;
	bool fail_read; // os_read_file fails for this entry: worker-error injection
	Size reads;     // os_read_file calls that found this entry; nothing resets it
	i64  mtime_ns;  // 0 reads as the fake's default stat time (12345)
	char pathbuf[256]; // stable storage for materialized paths
} FakeEnt;

struct Os {
	u8         capture[FAKE_CAP];
	Size       captured;
	u8         capture1[FAKE_CAP];
	Size       captured1;
	u8         seg[FAKE_CAP];
	Size       seg_len;
	u8         inbuf[FAKE_CAP * 2];
	Size       in_len, in_pos;
	u8         pool[1 << 16];
	Size       pool_len;
	char       create_path[256];
	bool       create_active;
	WatchEvent queue[256]; // room for multi-batch drain scripts (the batch is 64)
	Size       qlen;
	Str        watch_dirs[32];
	Size       nwatch_dirs;
	char       removed_buf[16][256]; // stable storage for removed watch paths
	Str        watch_removed[16];
	Size       nwatch_removed;
	Size       stat_calls;
	bool       fail_grammar;
	bool       fail_cpp_grammar;
	bool       null_grammar;
	bool       watch_fail;
	Size       lock_calls;
	Size       fail_lock_at; // the lock call that fails (counted from 1); 0 = never
	Size       hold_watch;   // that many os_watch_drain calls return empty first, events stay queued
	Str        spawn_out; // canned os_spawn stdout; absent (`s == NULL`) fails the spawn
	char       spawn_buf[16][256]; // stable copies of the last spawn's argv
	Str        spawn_argv[16];
	Size       spawn_nargs;
	char       symbol_lib[64]; // the last os_symbol request, recorded verbatim
	char       symbol_name[64];
	char       lock_buf[256]; // the last os_lock path
	Str        lock_path;
	FakeEnt    ents[64];
	Size       nents;
};

static FakeEnt *
fake_find(Os *os, Str path)
{
	for (Size i = 0; i < os->nents; ++i) {
		if (str_eq(os->ents[i].path, path)) {
			return &os->ents[i];
		}
	}
	return NULL;
}

static void
fake_add(Os *os, Str path, Str text, u8 kind)
{
	ASSERT(os->nents < ARRLEN(os->ents));
	os->ents[os->nents++] = (FakeEnt){ .path = path, .text = text, .kind = kind };
}

static void
fake_feed(Os *os, Str s)
{
	ASSERT(os->in_len + s.len <= SIZEOF(os->inbuf));
	buf_put(os->inbuf + os->in_len, s.s, s.len);
	os->in_len += s.len;
}

static void
fake_watch_push(Os *os, Str path, i32 flags)
{
	ASSERT(os->qlen < ARRLEN(os->queue));
	os->queue[os->qlen++] = (WatchEvent){ .path = path, .flags = flags };
}

_Noreturn static void
os_oom(void)
{
	ASSERT(false); // a case that runs out of its arena has a bug, not a failure
}

static OsError
os_write(Os *os, iptr fd, u8 *buf, Size len)
{
	if (fd == 1) {
		if (len > FAKE_CAP - os->captured1) {
			return err_fail(S("fake: capture full"));
		}
		buf_put(os->capture1 + os->captured1, buf, len);
		os->captured1 += len;
		return (OsError){0};
	}
	if (fd == 2) {
		if (len > FAKE_CAP - os->captured) {
			return err_fail(S("fake: capture full"));
		}
		buf_put(os->capture + os->captured, buf, len);
		os->captured += len;
		return (OsError){0};
	}
	if (fd == FAKE_SEG_FD) {
		if (len > FAKE_CAP - os->seg_len) {
			return err_fail(S("fake: segment full"));
		}
		buf_put(os->seg + os->seg_len, buf, len);
		os->seg_len += len;
		return (OsError){0};
	}
	return err_fail(S("fake: write failed"));
}

static OsFile
os_read_file(Os *os, Arena *a, Str path)
{
	FakeEnt *e = fake_find(os, path);
	if (e == NULL) {
		return (OsFile){ .err = { OS_ERR_MISSING, S("no such file or directory") } };
	}
	e->reads++;
	if (e->kind != OS_FILE) {
		return (OsFile){ .err = err_fail(S("not a regular file")) };
	}
	if (e->text.len > MAXOF(i32)) {
		// header-only oversize entry: claim the huge length over a small
		// arena slice, as a dup would stage it, so the caller's length
		// check (and its arena rewind) really runs without a 2 GiB copy
		UNUSED(arena_array(a, u8, 16));
		return (OsFile){ .text = e->text };
	}
	if (e->fail_read) {
		return (OsFile){ .err = err_fail(S("fake: read failed")) };
	}
	return (OsFile){ .text = str_dup(a, e->text) };
}

static OsListing
os_listing(Os *os, Arena *a, Str path)
{
	OsListing ret = {0};
	for (Size i = 0; i < os->nents; ++i) {
		if (str_eq(os->ents[i].path, path)) {
			continue;
		}
		if (!str_eq(path_parent(os->ents[i].path), path)) {
			continue;
		}
		Str full = os->ents[i].path;
		Str name = str_dup(a, str_chop(full, '/', STR_REVERSE).tail);
		*vec_push(&ret, a) = (OsEnt){ .name = name, .kind = os->ents[i].kind };
	}
	return ret;
}

static OsStat
os_stat(Os *os, Str path, OsStatFlags flags, Arena scratch)
{
	UNUSED(flags); UNUSED(scratch);
	os->stat_calls++;
	FakeEnt *e = fake_find(os, path);
	if (e == NULL) {
		return (OsStat){ .err = { OS_ERR_MISSING, S("no such file or directory") } };
	}
	i64 mtime_ns = e->mtime_ns != 0 ? e->mtime_ns : 12345;
	return (OsStat){ .size = CAST(i64, e->text.len), .mtime_ns = mtime_ns,
		.kind = e->kind };
}

// files the core creates land here as real entries: writes stage into
// `seg`, a non-.tmp path materializes on close, a .tmp path on rename
static void
fake_materialize(Os *os, Str path, Str bytes)
{
	FakeEnt *e = fake_find(os, path);
	if (e == NULL) {
		ASSERT(os->nents < ARRLEN(os->ents));
		e = &os->ents[os->nents++];
		*e = (FakeEnt){0};
		buf_put_cstr(e->pathbuf, SIZEOF(e->pathbuf), path);
		e->path = (Str){ (u8 *)e->pathbuf, path.len };
		e->kind = OS_FILE;
	}
	ASSERT(os->pool_len + bytes.len <= SIZEOF(os->pool));
	e->text = (Str){ os->pool + os->pool_len, bytes.len };
	buf_put(os->pool + os->pool_len, bytes.s, bytes.len);
	os->pool_len += bytes.len;
}

static OsFd
os_create(Os *os, Str path, Arena scratch)
{
	UNUSED(scratch);
	buf_put_cstr(os->create_path, SIZEOF(os->create_path), path);
	os->create_active = true;
	os->seg_len = 0; // a fresh file replaces the staged bytes
	return (OsFd){ .fd = FAKE_SEG_FD };
}

static OsError
os_close(Os *os, iptr fd)
{
	if (fd == FAKE_SEG_FD && os->create_active) {
		Str path = str_from_cstr(os->create_path);
		if (!str_match(path, S(".tmp"), STR_TAIL)) {
			fake_materialize(os, path, (Str){ os->seg, os->seg_len });
			os->create_active = false;
			os->seg_len = 0;
		}
	}
	return (OsError){0};
}

static OsError
os_rename(Os *os, Str from, Str to, Arena scratch)
{
	UNUSED(scratch);
	if (os->create_active && str_eq(from, str_from_cstr(os->create_path))) {
		fake_materialize(os, to, (Str){ os->seg, os->seg_len });
		os->create_active = false;
		os->seg_len = 0;
	}
	return (OsError){0};
}

static OsError
os_unlink(Os *os, Str path, Arena scratch)
{
	UNUSED(scratch);
	for (Size i = 0; i < os->nents; ++i) {
		if (!str_eq(os->ents[i].path, path)) {
			continue;
		}
		for (Size k = i + 1; k < os->nents; ++k) {
			os->ents[k - 1] = os->ents[k];
			// a materialized path points into its own pathbuf; the shift
			// moved the bytes, so the slice must move with them
			if (os->ents[k - 1].path.s == (u8 *)os->ents[k].pathbuf) {
				os->ents[k - 1].path.s = (u8 *)os->ents[k - 1].pathbuf;
			}
		}
		os->nents--;
		if (os->create_active && str_eq(path, str_from_cstr(os->create_path))) {
			os->create_active = false;
		}
		return (OsError){0};
	}
	return (OsError){ OS_ERR_MISSING, S("no such file or directory") };
}

static OsError
os_mkdir(Os *os, Str path, Arena scratch)
{
	UNUSED(scratch);
	FakeEnt *e = fake_find(os, path);
	if (e != NULL) {
		return e->kind == OS_DIR ? (OsError){0} : err_fail(S("fake: not a directory"));
	}
	ASSERT(os->nents < ARRLEN(os->ents));
	e = &os->ents[os->nents++];
	*e = (FakeEnt){0};
	buf_put_cstr(e->pathbuf, SIZEOF(e->pathbuf), path);
	e->path = (Str){ (u8 *)e->pathbuf, path.len };
	e->text = (Str){0};
	e->kind = OS_DIR;
	return (OsError){0};
}

static OsSpawn
os_spawn(Os *os, Arena *a, Str *argv, Size nargs)
{
	UNUSED(a);
	ASSERT(nargs <= ARRLEN(os->spawn_argv));
	os->spawn_nargs = nargs;
	for (Size i = 0; i < nargs; ++i) {
		buf_put_cstr(os->spawn_buf[i], SIZEOF(os->spawn_buf[i]), argv[i]);
		os->spawn_argv[i] = str_from_cstr(os->spawn_buf[i]);
	}
	if (os->spawn_out.s != NULL) {
		return (OsSpawn){ .out = os->spawn_out, .status = 0 };
	}
	return (OsSpawn){ .err = err_fail(S("fake: not implemented")) };
}

static OsLock
os_lock(Os *os, Str path, Arena scratch)
{
	UNUSED(scratch);
	buf_put_cstr(os->lock_buf, SIZEOF(os->lock_buf), path);
	os->lock_path = str_from_cstr(os->lock_buf);
	++os->lock_calls;
	if (os->fail_lock_at != 0 && os->lock_calls == os->fail_lock_at) {
		return (OsLock){ .err = err_fail(S("fake: lock failed")) };
	}
	return (OsLock){ .fd = 8 };
}

extern const Grammar *tree_sitter_c(void); // the fake suite's linked grammars
extern const Grammar *tree_sitter_cpp(void);

static const Grammar *
null_grammar(void)
{
	return NULL;
}

static OsSymbol
os_symbol(Os *os, Arena *a, Str lib, Str symbol)
{
	UNUSED(a);
	buf_put_cstr(os->symbol_lib, SIZEOF(os->symbol_lib), lib);
	buf_put_cstr(os->symbol_name, SIZEOF(os->symbol_name), symbol);
	if (str_eq(symbol, S("tree_sitter_cpp")) && os->fail_cpp_grammar) {
		return (OsSymbol){ .err = err_fail(S("fake: grammar missing")) };
	}
	if (os->fail_grammar) {
		return (OsSymbol){ .err = err_fail(S("fake: grammar missing")) };
	}
	if (str_eq(symbol, S("tree_sitter_c"))) {
		GrammarFn *fn = os->null_grammar ? null_grammar : tree_sitter_c;
		return (OsSymbol){ .sym = (iptr)fn };
	}
	if (str_eq(symbol, S("tree_sitter_cpp"))) {
		GrammarFn *fn = os->null_grammar ? null_grammar : tree_sitter_cpp;
		return (OsSymbol){ .sym = (iptr)fn };
	}
	return (OsSymbol){ .err = err_fail(S("fake: no such symbol")) };
}

static void
os_parallel(Os *os, Worker *ws, i32 n, void (*fn)(Worker *))
{
	UNUSED(os);
	for (i32 i = 0; i < n; ++i) {
		fn(ws + i);
	}
}

enum { FAKE_WATCH = 1 };

static OsRead
os_read(Os *os, iptr fd, u8 *buf, Size len)
{
	UNUSED(fd);
	ASSERT(len > 0);
	OsRead ret = {0};
	Size avail = os->in_len - os->in_pos;
	Size n = avail < len ? avail : len;
	for (Size i = 0; i < n; ++i) {
		buf[i] = os->inbuf[os->in_pos + i];
	}
	os->in_pos += n;
	ret.s = (Str){ buf, n }; // n == 0 at the end is EOF
	return ret;
}

static OsWatcher
os_watch_open(Os *os, Arena *a)
{
	UNUSED(a);
	OsWatcher ret = {0};
	if (os->watch_fail) {
		ret.err = err_fail(S("fake: watch unavailable"));
		return ret;
	}
	ret.watch = FAKE_WATCH;
	return ret;
}

static OsError
os_watch_close(Os *os, iptr watch)
{
	UNUSED(os); UNUSED(watch);
	return (OsError){0};
}

static OsError
os_watch_add(Os *os, iptr watch, Str dir, Arena *a)
{
	if (watch != FAKE_WATCH) {
		return err_fail(S("fake: watcher is closed"));
	}
	if (os->nwatch_dirs < ARRLEN(os->watch_dirs)) {
		os->watch_dirs[os->nwatch_dirs++] = str_dup(a, dir);
	}
	return (OsError){0};
}

static OsError
os_watch_remove(Os *os, iptr watch, Str dir, Arena scratch)
{
	UNUSED(scratch);
	if (watch != FAKE_WATCH) {
		return err_fail(S("fake: watcher is closed"));
	}
	if (os->nwatch_removed < ARRLEN(os->watch_removed)) {
		Size slot = os->nwatch_removed++;
		buf_put_cstr(os->removed_buf[slot], SIZEOF(os->removed_buf[slot]), dir);
		os->watch_removed[slot] = (Str){ (u8 *)os->removed_buf[slot], dir.len };
	}
	return (OsError){0};
}

static OsWatchEvents
os_watch_drain(Os *os, iptr watch, WatchEvent *evs, Size max, Arena *a)
{
	OsWatchEvents ret = {0};
	if (watch != FAKE_WATCH) {
		ret.err = err_fail(S("fake: watcher is closed"));
		return ret;
	}
	if (os->hold_watch) {
		os->hold_watch--;
		return ret;
	}
	Size n = os->qlen < max ? os->qlen : max;
	for (Size i = 0; i < n; ++i) {
		evs[i].path = str_dup(a, os->queue[i].path);
		evs[i].flags = os->queue[i].flags;
	}
	for (Size i = n; i < os->qlen; ++i) {
		os->queue[i - n] = os->queue[i];
	}
	os->qlen -= n;
	ret.len = n;
	return ret;
}

#include "harness.c"

typedef struct {
	i32 *data;
	Size len, cap;
} I32Vec;

// below-seam complex: interleaved-allocation growth copy cannot be forced deterministically through the seam
static void
test_vec(Arena *a)
{
	// an interleaved allocation keeps the backing block off the front, so
	// growth has to copy the elements
	Arena c = *a;
	I32Vec w = {0};
	for (Size i = 0; i < 20; ++i) {
		*vec_push(&w, &c) = CAST(i32, i);
		UNUSED(arena_array(&c, u8, 1));
	}
	CHECK(w.len == 20);
	for (Size i = 0; i < w.len; ++i) {
		CHECK_ROW("vec-copy", i, w.data[i] == CAST(i32, i));
	}
}

// below-seam complex: i64 extremes are unreachable through seam outputs (counts and columns stay small)
static void
test_out(Arena *a)
{
	// integers, including both ends of i64
	static const struct { i64 n; Str want; } CASES[] = {
		{ 0,             SC("0") },
		{ -1,            SC("-1") },
		{ MAXOF(i64),    SC("9223372036854775807") },
		{ MINOF(i64),    SC("-9223372036854775808") },
		{ 1234567890123, SC("1234567890123") },
	};
	for (Size i = 0; i < ARRLEN(CASES); ++i) {
		Os cap_os = {0};
		Arena s = *a;
		Out *co = out_create(&s, &cap_os, 2, 64);
		out_i64(co, CASES[i].n);
		out_flush(co);
		Str got = str_from_span(cap_os.capture, cap_os.capture + cap_os.captured);
		CHECK_ROW("out_i64", i, str_eq(got, CASES[i].want));
	}
}

// fuzzy on purpose: routing and exit codes are the behavior, the literal
// text is not — pin the load-bearing lines so a reflowed column or a
// version bump stays green while garbled or misrouted output goes red
static bool
looks_like_usage(Str s)
{
	return str_match(s, S("usage: dexter "), STR_HEAD)
		&& str_index_str(s, S("commands:"), 0x0) >= 0
		&& str_index_str(s, S("session"), 0x0) >= 0
		&& str_index_str(s, S("--version"), 0x0) >= 0;
}

static bool
looks_like_version(Str s)
{
	return str_match(s, S("dexter v"), STR_HEAD)
		&& str_index_str(s, S("Copyright"), 0x0) >= 0;
}

static void
test_usage(Arena *a)
{
	Os os = {0};
	AppCtx ctx = {0};
	ctx.mem = *a;
	ctx.ncpu = 1;
	CHECK(dexter_run(&os, &ctx) == 2);
	CHECK(looks_like_usage(str_from_span(os.capture, os.capture + os.captured)));
	CHECK(os.captured1 == 0); // the usage never touches stdout
}

// --help/--version are global: before the NAME operand, with or without a
// subcommand; stdout, exit 0, stderr silent
static void
test_help_version(Arena scratch)
{
	struct {
		Str args[4];
		Size nargs;
		bool version;
	} cases[] = {
		{ { S("--help") }, 1, false },
		{ { S("-h") }, 1, false },
		{ { S("def"), S("--help") }, 2, false },
		{ { S("vim-highlight"), S("-h") }, 2, false },
		{ { S("--version") }, 1, true },
		{ { S("-v") }, 1, true },
		{ { S("session"), S("--version") }, 2, true },
	};
	for (Size i = 0; i < ARRLEN(cases); ++i) {
		Os os = {0};
		AppCtx ctx = {0};
		ctx.mem = scratch;
		ctx.ncpu = 1;
		ctx.args = cases[i].args;
		ctx.nargs = cases[i].nargs;
		CHECK_ROW("help-version", i, dexter_run(&os, &ctx) == 0);
		Str got = str_from_span(os.capture1, os.capture1 + os.captured1);
		CHECK_ROW("help-version-text", i, cases[i].version ? looks_like_version(got) : looks_like_usage(got));
		CHECK(os.captured == 0); // nothing on stderr
	}
}

static void
test_cli_errors(Arena scratch)
{
	Os os = {0};
	AppCtx ctx = {0};
	ctx.mem = scratch;
	ctx.ncpu = 1;
	Str *cases[] = {
		(Str[]){ S("sync") },
		(Str[]){ S("--bogus") },
		(Str[]){ S("def"), S("--root"), S("/tmp"), S("foo") },
		(Str[]){ S("refs"), S("-q"), S("foo") },
		(Str[]){ S("init"), S("--path"), S("/tmp") },
		(Str[]){ S("init"), S("one"), S("two") },
		(Str[]){ S("vim-highlight"), S("extra") },
		(Str[]){ S("callers") },
		(Str[]){ S("callers"), S("--at"), S("1:1"), S("foo") },
		(Str[]){ S("init"), S("--at"), S("1:1") },
		(Str[]){ S("vim-highlight"), S("--at"), S("1:1") },
		(Str[]){ S("def"), S("--at"), S("0:1"), S("foo") },
		(Str[]){ S("def"), S("--at"), S("1:0"), S("foo") },
		(Str[]){ S("def"), S("--at"), S("x:1"), S("foo") },
		(Str[]){ S("refs"), S("--at"), S("1"), S("foo") },
		(Str[]){ S("refs"), S("--at"), S("1:2:3"), S("foo") },
		(Str[]){ S("def"), S("--at"), S("1:"), S("foo") },
		(Str[]){ S("session"), S("one"), S("two") },
		(Str[]){ S("session"), S("--at"), S("1:1") },
		(Str[]){ S("session"), S("--path"), S("/tmp"), S("/p") },
		(Str[]){ S("assign") },
		(Str[]){ S("assign"), S("--at"), S("1"), S("foo") },
	};
	Size nargs[] = { 1, 1, 4, 3, 3, 3, 2, 1, 4, 3, 3, 4, 4, 4, 4, 4, 4, 3, 3, 4, 1, 4 };
	// the exact diagnostic per case, in case order: any single byte of output
	// must not pass for the right complaint
	Str wants[] = {
		SC("dexter: unknown subcommand: sync\n"),
		SC("dexter: option `--bogus`: unknown flag\n"),
		SC("dexter: option `--root`: unknown flag\n"),
		SC("dexter: option `-q`: unknown flag\n"),
		SC("dexter: option `--path`: unknown flag\n"),
		SC("dexter: init accepts at most one ROOT\n"),
		SC("dexter: unexpected argument: extra\n"),
		SC("dexter: callers needs one NAME\n"),
		SC("dexter: option `--at`: unknown flag\n"),
		SC("dexter: option `--at`: unknown flag\n"),
		SC("dexter: option `--at`: unknown flag\n"),
		SC("dexter: option `--at`: invalid LINE:COL\n"),
		SC("dexter: option `--at`: invalid LINE:COL\n"),
		SC("dexter: option `--at`: invalid LINE:COL\n"),
		SC("dexter: option `--at`: invalid LINE:COL\n"),
		SC("dexter: option `--at`: invalid LINE:COL\n"),
		SC("dexter: option `--at`: invalid LINE:COL\n"),
		SC("dexter: session accepts at most one ROOT\n"),
		SC("dexter: option `--at`: unknown flag\n"),
		SC("dexter: session accepts --path or ROOT, not both\n"),
		SC("dexter: assign needs one NAME\n"),
		SC("dexter: option `--at`: invalid LINE:COL\n"),
	};
	for (Size i = 0; i < ARRLEN(cases); ++i) {
		os.captured = 0;
		ctx.args = cases[i];
		ctx.nargs = nargs[i];
		CHECK_ROW("cli-error", i, dexter_run(&os, &ctx) == 2);
		Str got = str_from_span(os.capture, os.capture + os.captured);
		if (i == 0) {
			// an unknown subcommand bails with the same usage after its diagnostic line
			CHECK_ROW("cli-diagnostic", i, str_match(got, wants[i], STR_HEAD)
				&& looks_like_usage(str_shave(got, wants[i].len, STR_HEAD)));
		} else {
			CHECK_ROW("cli-diagnostic", i, str_eq(got, wants[i]));
		}
	}
}

// below-seam catastrophic: hostile segment headers must be rejected without reading past the buffer
// below-seam complex: the on-disk segment layout is a versioned format pin
static void
test_segment(Arena *a)
{
	Os os = {0};
	Parsed p = {0};
	*bag_push(&p.names, a) = S("bar");
	*bag_push(&p.names, a) = S("foo");
	*bag_push(&p.recs, a) = (Rec){ 1, 0,  30, 2, 2, 0 }; // foo, scoped to bar
	*bag_push(&p.recs, a) = (Rec){ 0, -1, 10, 1, 1, 0 }; // bar, no scope
	*bag_push(&p.recs, a) = (Rec){ 1, 1,  5,  3, 2, 0 }; // foo, scoped to foo

	SegMeta meta = {0};
	meta.path = S("src/main.c");
	meta.src_size = 123;
	meta.mtime_ns = 456;
	meta.src_hash = str_hash(S("src"));
	meta.path_hash = str_hash(meta.path);

	Arena scratch = *a;
	OsError err = segment_write(&os, FAKE_SEG_FD, p, meta, scratch);
	CHECK(err_ok(err));

	SegHead h = segment_head((Str){ os.seg, os.seg_len });
	CHECK(h.ok);
	CHECK(h.format == 0); // the on-disk format version, pinned as a literal
	CHECK(h.name_count == 2);
	CHECK(h.rec_count == 3);
	CHECK(h.src_size == 123);
	CHECK(h.mtime_ns == 456);
	CHECK(str_eq(h.path, S("src/main.c")));
	CHECK(h.src_hash == meta.src_hash);
	CHECK(h.path_hash == meta.path_hash);

	Str bytes = { os.seg, os.seg_len };
	const u8 *bp = bytes.s;
	i64 path_len = load_i64le(bp + 16);
	i64 names_bytes = load_i64le(bp + 40);
	Size names_off = SEG_HEADER_LEN + path_len;
	CHECK(str_eq((Str){ bytes.s + names_off, 3 }, S("bar")));
	CHECK(bytes.s[names_off + 3] == 0);
	CHECK(str_eq((Str){ bytes.s + names_off + 4, 3 }, S("foo")));

	// the name table holds an i32 blob offset per name
	Size offs_off = names_off + names_bytes;
	CHECK(load_i32le(bytes.s + offs_off + 0) == 0);
	CHECK(load_i32le(bytes.s + offs_off + 4) == 4);

	// records are {i32 name, i32 scope, i32 line, u16 col, u8 kind, u8 attr}:
	// sorted by name, scope offsets converted like name offsets, -1 kept
	Size recs_off = offs_off + 2 * SIZEOF(i32);
	CHECK(load_i32le(bytes.s + recs_off + 0) == 0);       // bar
	CHECK(load_i32le(bytes.s + recs_off + 4) == -1);      // no scope
	CHECK(load_i32le(bytes.s + recs_off + 16 + 0) == 4);  // foo
	CHECK(load_i32le(bytes.s + recs_off + 16 + 4) == 4);  // scoped to foo
	CHECK(load_i32le(bytes.s + recs_off + 16 + 8) == 5);
	CHECK(load_u16le(bytes.s + recs_off + 16 + 12) == 3);
	CHECK(load_i32le(bytes.s + recs_off + 32 + 0) == 4);  // foo
	CHECK(load_i32le(bytes.s + recs_off + 32 + 4) == 0);  // scoped to bar
	CHECK(load_i32le(bytes.s + recs_off + 32 + 8) == 30);
	CHECK(os.seg_len == recs_off + 3 * 16); // header+path+blob+offsets+3 records, nothing past
	CHECK(segment_data_ok(bytes, h));

	// records out of (name, line, col, kind, attr) order are damage, one
	// flip per field: the first foo (line 5) ahead of the second (line
	// 30) at line 31 inverts it
	os.seg[recs_off + 16 + 8] = 31;
	CHECK(!segment_data_ok(bytes, h));
	os.seg[recs_off + 16 + 8] = 5;
	CHECK(segment_data_ok(bytes, h));
	os.seg[recs_off + 32 + 0] = 0; // second foo claims bar's offset, after foo
	CHECK(!segment_data_ok(bytes, h));
	os.seg[recs_off + 32 + 0] = 4;
	os.seg[recs_off + 16 + 8] = 30; // equal line, col 3 ahead of col 2
	CHECK(!segment_data_ok(bytes, h));
	os.seg[recs_off + 16 + 12] = 2; // equal line and col, kind 3 ahead of kind 2
	os.seg[recs_off + 16 + 14] = 3;
	CHECK(!segment_data_ok(bytes, h));
	os.seg[recs_off + 16 + 14] = 2; // equal to kind, attr 1 ahead of attr 0
	os.seg[recs_off + 16 + 15] = 1;
	CHECK(!segment_data_ok(bytes, h));
	os.seg[recs_off + 16 + 8] = 5;
	os.seg[recs_off + 16 + 12] = 3;
	os.seg[recs_off + 16 + 15] = 0;
	CHECK(segment_data_ok(bytes, h));

	// a scope offset outside the blob is damage segment_data_ok rejects
	os.seg[recs_off + 4] = 0xfe; os.seg[recs_off + 5] = 0xff;
	os.seg[recs_off + 6] = 0xff; os.seg[recs_off + 7] = 0xff; // scope = -2
	CHECK(!segment_data_ok(bytes, h));
	os.seg[recs_off + 4] = 0xff; os.seg[recs_off + 5] = 0x27;
	os.seg[recs_off + 6] = 0; os.seg[recs_off + 7] = 0;       // scope = 9999
	CHECK(!segment_data_ok(bytes, h));

	// a short file and a hostile header are rejected, not read past
	CHECK(!segment_head((Str){ bytes.s, bytes.len - 1 }).ok);
	CHECK(!segment_head((Str){ bytes.s, SEG_HEADER_LEN }).ok);
	u8 bad[SEG_HEADER_LEN];
	memcpy(bad, bytes.s, SEG_HEADER_LEN);
	for (Size i = 0; i < 8; ++i) {
		bad[16 + i] = 0xff; // path_len = -1
	}
	CHECK(!segment_head((Str){ bad, SEG_HEADER_LEN }).ok);
	memcpy(bad, bytes.s, SEG_HEADER_LEN);
	for (Size i = 0; i < 8; ++i) {
		bad[24 + i] = 0xff; // name_count = -1
	}
	CHECK(!segment_head((Str){ bad, SEG_HEADER_LEN }).ok);
}

static bool
parsed_find(Parsed p, Str name, u8 kind, u8 attr, i32 *line, u16 *col)
{
	for (Size i = 0; i < p.recs.len; ++i) {
		Rec r = *bag_at(&p.recs, i);
		if (r.kind != kind || r.attr != attr || r.name < 0) {
			continue;
		}
		if (CAST(Size, r.name) < p.names.len && str_eq(*bag_at(&p.names, CAST(Size, r.name)), name)) {
			if (line != NULL) { *line = r.line; }
			if (col != NULL) { *col = r.col; }
			return true;
		}
	}
	return false;
}

static bool
parsed_has(Parsed p, Str name, u8 kind, u8 attr)
{
	return parsed_find(p, name, kind, attr, NULL, NULL);
}

// how many records carry this name/kind/attr: existence alone cannot tell a
// duplicated or spurious record from the one site a snippet really has
static Size
parsed_count(Parsed p, Str name, u8 kind, u8 attr)
{
	Size n = 0;
	for (Size i = 0; i < p.recs.len; ++i) {
		Rec r = *bag_at(&p.recs, i);
		if (r.kind == kind && r.attr == attr && r.name >= 0 &&
		    CAST(Size, r.name) < p.names.len &&
		    str_eq(*bag_at(&p.names, CAST(Size, r.name)), name)) {
			++n;
		}
	}
	return n;
}

// some record of this name/kind/attr carries this scope (empty = no scope)
static bool
parsed_has_scope(Parsed p, Str name, u8 kind, u8 attr, Str scope)
{
	for (Size i = 0; i < p.recs.len; ++i) {
		Rec r = *bag_at(&p.recs, i);
		if (r.kind != kind || r.attr != attr || r.name < 0 ||
		    CAST(Size, r.name) >= p.names.len || !str_eq(*bag_at(&p.names, CAST(Size, r.name)), name)) {
			continue;
		}
		Str got = (Str){0};
		if (r.scope >= 0) {
			if (CAST(Size, r.scope) >= p.names.len) {
				continue;
			}
			got = *bag_at(&p.names, CAST(Size, r.scope));
		}
		if (str_eq(got, scope)) {
			return true;
		}
	}
	return false;
}

// below-seam complex: extraction kind/scope tuples the def/refs/callers seam collapses; it cannot distinguish them
static void
test_parse_c_funcs(Arena scratch)
{
	GrammarFn *langs[LANG_COUNT] = {0};
	langs[LANG_C] = tree_sitter_c;
	langs[LANG_CPP] = tree_sitter_cpp;
	Arena s;
	// a prototype, a definition with params and a local, and a call to it
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("add.c"), S(
			"int add(int x, int y);\n"
			"int add(int x, int y) { int z = x + y; return z; }\n"
			"int main(void) { return add(1, 2); }\n"));
		CHECK(parsed_count(p, S("add"), PK_FUNC, PA_DEF) == 1);
		CHECK(parsed_count(p, S("x"), PK_PARAM, PA_DEF) == 2);
		CHECK(parsed_count(p, S("x"), PK_NAME, PA_USE) == 1);
		CHECK(parsed_has(p, S("add"),  PK_FUNC,  PA_DECL));
		CHECK(parsed_has(p, S("add"),  PK_FUNC,  PA_DEF));
		CHECK(parsed_has(p, S("add"),  PK_FUNC,  PA_CALL));
		CHECK(parsed_has(p, S("x"),    PK_PARAM, PA_DEF));
		CHECK(parsed_has(p, S("y"),    PK_PARAM, PA_DEF));
		CHECK(parsed_has(p, S("z"),    PK_VAR,   PA_DEF));
		CHECK(parsed_has(p, S("main"), PK_FUNC,  PA_DEF));
		// the definition's own name is recorded once, not also as a plain use
		CHECK(!parsed_has(p, S("add"), PK_NAME, PA_USE));
		CHECK(parsed_has(p, S("x"), PK_NAME, PA_USE));
		// scopes: the function itself is file-scoped, its params, local and
		// uses are scoped to it, the prototype's params are file-scoped, and
		// a call from main is scoped to main
		CHECK(parsed_has_scope(p, S("add"), PK_FUNC, PA_DEF, (Str){0}));
		CHECK(parsed_has_scope(p, S("x"), PK_PARAM, PA_DEF, S("add")));
		CHECK(parsed_has_scope(p, S("x"), PK_PARAM, PA_DEF, (Str){0}));
		CHECK(parsed_has_scope(p, S("z"), PK_VAR, PA_DEF, S("add")));
		CHECK(parsed_has_scope(p, S("x"), PK_NAME, PA_USE, S("add")));
		CHECK(parsed_has_scope(p, S("add"), PK_FUNC, PA_CALL, S("main")));
	}

	// the same local name in two functions and at file scope
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("v.c"), S(
			"int v;\n"
			"int f(void) { int v = 1; return v; }\n"
			"int g(void) { int v = 2; return v; }\n"));
		CHECK(parsed_has_scope(p, S("v"), PK_VAR, PA_DEF, (Str){0}));
		CHECK(parsed_has_scope(p, S("v"), PK_VAR, PA_DEF, S("f")));
		CHECK(parsed_has_scope(p, S("v"), PK_VAR, PA_DEF, S("g")));
		CHECK(parsed_has_scope(p, S("v"), PK_NAME, PA_USE, S("f")));
		CHECK(parsed_has_scope(p, S("v"), PK_NAME, PA_USE, S("g")));
	}

	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("m.c"), S(
			"#define MAX(a, b) ((a) > (b) ? (a) : (b))\n"));
		CHECK(parsed_has(p, S("MAX"), PK_MACRO, PA_DEF));
		CHECK(!parsed_has(p, S("MAX"), PK_NAME, PA_USE));
	}

	// extern is a declaration, the following definition is the symbol
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("g.c"), S("extern int gvar;\nint gvar;\n"));
		CHECK(parsed_has(p, S("gvar"), PK_VAR, PA_DECL));
		CHECK(parsed_has(p, S("gvar"), PK_VAR, PA_DEF));
	}

	// a syntax error is advisory: the walk still extracts what parsed
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("bad.c"), S(
			"int f(void) { return 0; }\n"
			"int g(void) { return 1\n"));
		CHECK(parsed_count(p, S("f"), PK_FUNC, PA_DEF) == 1);
		CHECK(parsed_has(p, S("f"), PK_FUNC, PA_DEF));
	}

}

// below-seam complex: extraction kind/scope tuples the def/refs/callers seam collapses; it cannot distinguish them
static void
test_parse_c_types(Arena scratch)
{
	GrammarFn *langs[LANG_COUNT] = {0};
	langs[LANG_C] = tree_sitter_c;
	langs[LANG_CPP] = tree_sitter_cpp;
	Arena s;
	// a typedef'd struct with a field, and an enum with two constants
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("t.h"), S(
			"typedef struct S { int n; } S;\n"
			"enum E { A, B = 2 };\n"));
		CHECK(parsed_has(p, S("S"), PK_TYPE,  PA_DEF));
		CHECK(parsed_has(p, S("n"), PK_FIELD, PA_DEF));
		CHECK(parsed_has(p, S("E"), PK_TYPE,  PA_DEF));
		CHECK(parsed_has(p, S("A"), PK_ENUM,  PA_DEF));
		CHECK(parsed_has(p, S("B"), PK_ENUM,  PA_DEF));
		// the field and enumerator names are definitions, not uses
		CHECK(!parsed_has(p, S("n"), PK_NAME, PA_USE));
		CHECK(!parsed_has(p, S("A"), PK_NAME, PA_USE));
		// a field is scoped to its tag; an enum constant keeps the enclosing
		// (here file) scope, never the enum's name
		CHECK(parsed_has_scope(p, S("n"), PK_FIELD, PA_DEF, S("S")));
		CHECK(parsed_has_scope(p, S("A"), PK_ENUM, PA_DEF, (Str){0}));
		CHECK(!parsed_has_scope(p, S("A"), PK_ENUM, PA_DEF, S("E")));
	}

	// an anonymous struct's fields take the typedef name; a named tag wins
	// over it; an enum constant in a function takes the function as scope
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("t2.h"), S(
			"typedef struct { int m; } T;\n"
			"typedef struct S2 { int k; } Alias2;\n"
			"int f(void) { enum E2 { B }; return B; }\n"));
		CHECK(parsed_has_scope(p, S("m"), PK_FIELD, PA_DEF, S("T")));
		CHECK(parsed_has_scope(p, S("k"), PK_FIELD, PA_DEF, S("S2")));
		CHECK(!parsed_has_scope(p, S("k"), PK_FIELD, PA_DEF, S("Alias2")));
		CHECK(parsed_has_scope(p, S("B"), PK_ENUM, PA_DEF, S("f")));
		CHECK(!parsed_has_scope(p, S("B"), PK_ENUM, PA_DEF, S("E2")));
	}

	// an anonymous struct in a function keeps the function as its fields'
	// scope, and a return type's enumerator stays at file scope while its
	// use in the body takes the function
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("anon.c"), S(
			"int f(void) { struct { int m; } v; return v.m; }\n"
			"enum E { A } g(void) { return A; }\n"));
		CHECK(parsed_has_scope(p, S("m"), PK_FIELD, PA_DEF, S("f")));
		CHECK(parsed_has_scope(p, S("A"), PK_ENUM, PA_DEF, (Str){0}));
		CHECK(parsed_has_scope(p, S("A"), PK_NAME, PA_USE, S("g")));
	}

}

// below-seam complex: extraction kind/scope tuples the def/refs/callers seam collapses; it cannot distinguish them
static void
test_parse_cpp_names(Arena scratch)
{
	GrammarFn *langs[LANG_COUNT] = {0};
	langs[LANG_C] = tree_sitter_c;
	langs[LANG_CPP] = tree_sitter_cpp;
	Arena s;
	// a qualified definition records the tail and the full name at one site,
	// both on the tail's column; a qualified call records both too
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("w.cpp"), S(
			"class Widget { public: void draw(int s); };\n"
			"void Widget::draw(int s) { }\n"
			"namespace outer { namespace inner { int free_fn(int x) { return x; } } }\n"
			"int caller(void) { outer::inner::free_fn(1); Widget w; w.draw(2); return 0; }\n"));
		i32 line = 0, line2 = 0;
		u16 col = 0, col2 = 0;
		CHECK(parsed_find(p, S("draw"), PK_FUNC, PA_DEF, &line, &col));
		CHECK(parsed_find(p, S("Widget::draw"), PK_FUNC, PA_DEF, &line2, &col2));
		CHECK(line == 2 && line2 == 2 && col == col2 && col == 14);
		CHECK(parsed_has(p, S("draw"), PK_FUNC, PA_DECL));
		CHECK(parsed_find(p, S("outer::inner::free_fn"), PK_FUNC, PA_CALL, &line2, &col2));
		CHECK(line2 == 4);
		CHECK(parsed_has(p, S("free_fn"), PK_FUNC, PA_CALL));
		CHECK(parsed_has(p, S("free_fn"), PK_FUNC, PA_DEF));
	}

	// in-class methods (incl. pointer-returning) are declarations, fields
	// keep the class as scope, and a C fn-pointer field stays a field
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("w.hpp"), S(
			"class Widget { public: Widget *make(); void draw(); int count_; };\n"));
		CHECK(parsed_has(p, S("make"), PK_FUNC, PA_DECL));
		CHECK(!parsed_has(p, S("make"), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("draw"), PK_FUNC, PA_DECL));
		CHECK(parsed_has_scope(p, S("count_"), PK_FIELD, PA_DEF, S("Widget")));
		Parsed q = parse_source(langs, &s, S("s.c"), S(
			"struct S { void (*fp)(int); };\n"));
		CHECK(parsed_has(q, S("fp"), PK_FIELD, PA_DEF));
		CHECK(!parsed_has(q, S("fp"), PK_FUNC, PA_DECL));
	}

	// whole-name records: destructor, operator, conversion operator, alias
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("w2.cpp"), S(
			"class Widget { public: ~Widget(); bool operator==(const Widget &o) const; operator bool() const; };\n"
			"Widget::~Widget() { }\n"
			"bool Widget::operator==(const Widget &o) const { return true; }\n"
			"using NameVec = NameList;\n"));
		CHECK(parsed_has(p, S("~Widget"), PK_FUNC, PA_DECL));
		CHECK(parsed_has(p, S("~Widget"), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("Widget::~Widget"), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("operator=="), PK_FUNC, PA_DECL));
		CHECK(parsed_has(p, S("operator=="), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("Widget::operator=="), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("operator bool"), PK_FUNC, PA_DECL));
		CHECK(parsed_has(p, S("NameVec"), PK_TYPE, PA_DEF));
	}

	// a qualified name carrying a grammar ERROR (an out-of-line conversion
	// operator) extracts nothing, least of all a bogus definition
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("bad.cpp"), S(
			"bool Widget::operator bool() const { return true; }\n"));
		CHECK(!parsed_has(p, S("bool"), PK_FUNC, PA_DEF));
		CHECK(p.recs.len == 0);
	}

	// the valid out-of-line conversion spelling parses cleanly: both trimmed
	// records, and no phantom use under the untrimmed span
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("conv.cpp"), S(
			"Widget::operator bool() const { return true; }\n"));
		CHECK(parsed_has(p, S("operator bool"), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("Widget::operator bool"), PK_FUNC, PA_DEF));
		CHECK(!parsed_has(p, S("operator bool() const"), PK_NAME, PA_USE));
		CHECK(!parsed_has(p, S("operator bool"), PK_NAME, PA_USE));
	}

}

// below-seam complex: extraction kind/scope tuples the def/refs/callers seam collapses; it cannot distinguish them
static void
test_parse_cpp_templates(Arena scratch)
{
	GrammarFn *langs[LANG_COUNT] = {0};
	langs[LANG_C] = tree_sitter_c;
	langs[LANG_CPP] = tree_sitter_cpp;
	Arena s;
	// a templated qualified definition is one definition pair, not a use too;
	// names inside template arguments of a qualified spelling are still uses
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("tf.cpp"), S(
			"void ns::foo<int>() { }\n"
			"int f(void) { std::vector<Widget> v; return 0; }\n"));
		CHECK(parsed_has(p, S("foo"), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("ns::foo<int>"), PK_FUNC, PA_DEF));
		CHECK(!parsed_has(p, S("foo"), PK_FUNC, PA_USE));
		CHECK(!parsed_has(p, S("foo"), PK_NAME, PA_USE));
		CHECK(parsed_has(p, S("Widget"), PK_NAME, PA_USE));
		CHECK(parsed_has(p, S("vector"), PK_NAME, PA_USE));
	}

	// a method returning a function pointer is a method, not a field
	s = scratch;
	{
		Parsed p = parse_source(langs, &s, S("fp.hpp"), S(
			"class W { public: void (*make())(int); void (*fp)(int); };\n"));
		CHECK(parsed_has(p, S("make"), PK_FUNC, PA_DECL));
		CHECK(parsed_has(p, S("fp"), PK_FIELD, PA_DEF));
	}

	// an explicit specialization takes its template's name; template
	// parameters themselves are not recorded, their uses still are
	s = scratch;
	{
		i32 line = 0;
		u16 col = 0;
		Parsed p = parse_source(langs, &s, S("box.cpp"), S(
			"template <typename T> class Box { public: T get(); T val_; };\n"));
		CHECK(parsed_find(p, S("Box"), PK_TYPE, PA_DEF, &line, &col) && line == 1);
		Size t_uses = 0;
		for (Size i = 0; i < p.recs.len; ++i) {
			Rec *r = bag_at(&p.recs, i);
			if (r->name >= 0 && CAST(Size, r->name) < p.names.len &&
			    str_eq(*bag_at(&p.names, CAST(Size, r->name)), S("T"))) {
				t_uses++;
				CHECK(r->attr == PA_USE);
			}
		}
		CHECK(t_uses == 2); // the two uses; the parameter itself is not walked
		Parsed q = parse_source(langs, &s, S("boxd.cpp"), S(
			"template<> class Box<double> { public: double v; };\n"));
		CHECK(parsed_find(q, S("Box"), PK_TYPE, PA_DEF, &line, &col) && line == 1);
	}

}

// below-seam catastrophic: a source past the i32 size bound must be rejected and the arena rewound, never wrapped or kept
static void
test_read_source_file(Arena scratch)
{
	Os os = {0};
	// the header claims a size past the i32 bound over a tiny buffer: the
	// fake read hands it back uncopied, and the length check must reject
	// it (and rewind the arena) rather than keep the text
	fake_add(&os, S("/p/huge.c"), (Str){ (u8 *)"x", CAST(Size, MAXOF(i32)) + 1 }, OS_FILE);
	u8 *front_before = scratch.beg;
	OsFile f = read_source_file(&os, &scratch, S("/p/huge.c"));
	CHECK(!err_ok(f.err));
	CHECK(str_eq(f.err.text, S("file too large")));
	CHECK(scratch.beg == front_before); // the rejected text is rewound, not kept
}

static u8 *fake_perm_front;

static int
session_run_feed(Os *os, Arena base)
{
	AppCtx ctx = {0};
	ctx.mem = base;
	ctx.cwd = S("/p");
	ctx.ncpu = 1;
	Str args[] = { S("session"), S("/p") };
	ctx.args = args;
	ctx.nargs = 2;
	os->captured1 = 0;
	int status = dexter_run(os, &ctx);
	fake_perm_front = ctx.perm.beg;
	return status;
}

static int
session_run_feed_path(Os *os, Arena base)
{
	AppCtx ctx = {0};
	ctx.mem = base;
	ctx.cwd = S("/p");
	ctx.ncpu = 1;
	Str args[] = { S("session"), S("--path"), S("/p/a.c") };
	ctx.args = args;
	ctx.nargs = 3;
	os->captured1 = 0;
	int status = dexter_run(os, &ctx);
	fake_perm_front = ctx.perm.beg;
	return status;
}

static Str
captured1(Os *os)
{
	return (Str){ os->capture1, os->captured1 };
}

static int
fake_run_args(Os *os, Arena base, Str *args, Size nargs)
{
	AppCtx ctx = {0};
	ctx.mem = base;
	ctx.cwd = S("/p");
	ctx.ncpu = 1;
	ctx.args = args;
	ctx.nargs = nargs;
	os->captured1 = 0;
	return dexter_run(os, &ctx);
}

// grammar loading at the seam: a missing grammar skips only its language,
// loudly, and only no grammar at all is fatal (docs/architecture.md)
static void
test_grammar_seam(Arena scratch)
{
	{
		Os os = {0};
		os.fail_cpp_grammar = true;
		fake_add(&os, S("/p"), S(""), OS_DIR);
		fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
		fake_add(&os, S("/p/b.cc"), S("int beta;\n"), OS_FILE);
		Str iargs[] = { S("init"), S("/p") };
		CHECK(fake_run_args(&os, scratch, iargs, ARRLEN(iargs)) == 0);
		CHECK(str_index_str(captured1(&os), S("indexed a.c\n"), 0x0) >= 0);
		CHECK(str_index_str(captured1(&os), S("indexed b.cc"), 0x0) < 0);
		Str err = str_from_span(os.capture, os.capture + os.captured);
		check_str(err, S("dexter: cannot load grammar for C++ (libtree-sitter-cpp): fake: grammar missing; skipping C++ files\n"));
		Str dargs[] = { S("def"), S("alpha") };
		CHECK(fake_run_args(&os, scratch, dargs, ARRLEN(dargs)) == 0);
		CHECK(str_index_str(captured1(&os), S("a.c:1:5:"), 0x0) >= 0);
		Str bargs[] = { S("def"), S("beta") };
		CHECK(fake_run_args(&os, scratch, bargs, ARRLEN(bargs)) == 0);
		CHECK(captured1(&os).len == 0); // the skipped language never answers
	}
	{
		Os os = {0};
		os.fail_grammar = true;
		fake_add(&os, S("/p"), S(""), OS_DIR);
		fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
		Str iargs[] = { S("init"), S("/p") };
		CHECK(fake_run_args(&os, scratch, iargs, ARRLEN(iargs)) == 1);
		CHECK(captured1(&os).len == 0);
		Str err = str_from_span(os.capture, os.capture + os.captured);
		check_str(err, S("dexter: cannot load grammar for C (libtree-sitter-c): fake: grammar missing; skipping C files\n"
			"dexter: no tree-sitter grammar available; install the grammar for your language (e.g. libtree-sitter-c): fake: grammar missing\n"));
	}
	{
		// a grammar entry returning NULL fails the probe: set_language
		// accepts a NULL language, so init must reject it outright
		Os os = {0};
		os.null_grammar = true;
		fake_add(&os, S("/p"), S(""), OS_DIR);
		fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
		Str iargs[] = { S("init"), S("/p") };
		CHECK(fake_run_args(&os, scratch, iargs, ARRLEN(iargs)) == 1);
		CHECK(captured1(&os).len == 0);
		Str err = str_from_span(os.capture, os.capture + os.captured);
		CHECK(str_index_str(err, S("dexter: cannot load grammar for C (libtree-sitter-c): "), 0x0) >= 0);
		CHECK(str_index_str(err, S("dexter: no tree-sitter grammar available"), 0x0) >= 0);
	}
}

// a name in the middle of the sorted records answers with exactly its own
// run, in record order: names before and after it must not leak in, and its
// first hit must not be skipped
static void
test_query_run(Arena scratch)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int aaa;\nint mid;\nint zzz;\nint mid;\n"), OS_FILE);
	Str iargs[] = { S("init"), S("/p") };
	CHECK(fake_run_args(&os, scratch, iargs, ARRLEN(iargs)) == 0);
	Str rargs[] = { S("refs"), S("mid") };
	CHECK(fake_run_args(&os, scratch, rargs, ARRLEN(rargs)) == 0);
	check_str(captured1(&os), S("/p/a.c:2:5: int mid;\n/p/a.c:4:5: int mid;\n"));
	Str dargs[] = { S("def"), S("aaa") };
	CHECK(fake_run_args(&os, scratch, dargs, ARRLEN(dargs)) == 0);
	check_str(captured1(&os), S("/p/a.c:1:5: int aaa;\n"));
	Str zargs[] = { S("def"), S("zzz") };
	CHECK(fake_run_args(&os, scratch, zargs, ARRLEN(zargs)) == 0);
	check_str(captured1(&os), S("/p/a.c:3:5: int zzz;\n"));
}

// a hit's text is read only from a file that actually emits, and once per
// segment however many hits it has: `alpha` is defined in a.c and only
// assigned twice in b.c, so `def alpha` must leave b.c's text unread even
// though b.c's name table mentions alpha, and `refs alpha`, which emits from
// both files, must read each of them once
static void
test_hit_text_reads(Arena scratch)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("void f(void) { alpha = 1; alpha = 2; }\n"), OS_FILE);
	Str iargs[] = { S("init"), S("/p") };
	CHECK(fake_run_args(&os, scratch, iargs, ARRLEN(iargs)) == 0);
	FakeEnt *ae = fake_find(&os, S("/p/a.c"));
	FakeEnt *be = fake_find(&os, S("/p/b.c"));
	CHECK(ae != NULL && be != NULL);
	Size ra = ae->reads, rb = be->reads; // init parsed both sources
	Str dargs[] = { S("def"), S("alpha") };
	CHECK(fake_run_args(&os, scratch, dargs, ARRLEN(dargs)) == 0);
	check_str(captured1(&os), S("/p/a.c:1:5: int alpha;\n"));
	CHECK(ae->reads == ra + 1); // the emitting file is read once
	CHECK(be->reads == rb);     // a segment that emits nothing is not read
	// refs emits from both files, so each is read once however many hits it
	// has; hit order across files is listing order, which the fixture does
	// not fix, so only b.c's two hits are looked for by content
	Str rargs[] = { S("refs"), S("alpha") };
	CHECK(fake_run_args(&os, scratch, rargs, ARRLEN(rargs)) == 0);
	Str refs = captured1(&os);
	CHECK(str_index_str(refs, S("/p/b.c:1:16: void f"), 0x0) >= 0);
	CHECK(str_index_str(refs, S("/p/b.c:1:27: void f"), 0x0) >= 0);
	CHECK(ae->reads == ra + 2);
	CHECK(be->reads == rb + 1);
}

static void
session_fixture_init(Os *os, Arena base, Str want)
{
	Arena ia = base;
	AppCtx ictx = {0};
	ictx.mem = ia;
	ictx.cwd = S("/p");
	ictx.ncpu = 1;
	Str iargs[] = { S("init"), S("/p") };
	ictx.args = iargs;
	ictx.nargs = 2;
	CHECK(dexter_run(os, &ictx) == 0);
	check_str(captured1(os), want); // the whole init summary, not a substring of it
}

static void
test_session(Arena *a)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\nint setb(void) { bsym = 1; }\n"), OS_FILE); // bsym write at 2:18
	fake_add(&os, S("/p/sub"), S(""), OS_DIR);
	fake_add(&os, S("/p/sub/deep"), S(""), OS_DIR);
	fake_add(&os, S("/p/sub/deep/c.c"), S("int csym;\n"), OS_FILE);
	fake_add(&os, S("/p/sp ace.c"), S("int gamma;\n"), OS_FILE);

	session_fixture_init(&os, *a, S("indexed a.c\nindexed b.c\nindexed sp ace.c\nindexed sub/deep/c.c\nfiles=4 indexed=4 skipped=0 removed=0 errors=0\n"));

	// protocol basics over one scripted stdin: hits are TSV with no text
	// field, framing ends each reply, a bad request errors and the loop
	// continues, and quit ends the session (the last def is never read)
	fake_feed(&os, S("def\talpha\t\t\nrefs\talpha\t\t\nassign\talpha\t\t\nassign\tbsym\t\t\nbogus\ndef\t%zz\t\t\ndef\t\nquit\textra\nrefresh\textra\nhighlight\textra\nquit\ndef\talpha\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(
		".\thello\t1\t%2Fp\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
		".\tok\n"
		"%2Fp%2Fb.c\t2\t18\n.\tok\n"
		"!\tunknown request\n.\terror\n"
		"!\tbad request\n.\terror\n"
		"!\tbad request\n.\terror\n"
		"!\tbad request\n.\terror\n"
		"!\tbad request\n.\terror\n"
		"!\tbad request\n.\terror\n"));
	// watches cover the root and every ancestor of a source dir, so the
	// intermediate sub/ is watched perm though only sub/deep/ holds a file
	CHECK(fake_count(os.watch_dirs, os.nwatch_dirs, S("/p")) == 1);
	CHECK(fake_count(os.watch_dirs, os.nwatch_dirs, S("/p/sub")) == 1);
	CHECK(fake_count(os.watch_dirs, os.nwatch_dirs, S("/p/sub/deep")) == 1);

	// a same-size edit is invisible to the stat check, so only the watch
	// event's forced re-index can surface the new name: no event, no beta
	FakeEnt *a_ent = fake_find(&os, S("/p/a.c"));
	CHECK(a_ent != NULL);
	a_ent->text = S("int beta; \n");
	os.stat_calls = 0;
	fake_feed(&os, S("def\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n"));
	Size stats_plain = os.stat_calls;

	// with the event queued the same query finds beta, at the cost of
	// the changed file's stat (plus the lock-path ensure), not the tree's
	os.stat_calls = 0;
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
	// exactly the dirty file's stat plus the lock-path ensure, per the
	// derivation above: not the tree's, and not nothing
	CHECK(os.stat_calls - stats_plain == 2);

	// percent-encoded fields round-trip: a path with a space keys the
	// ordering, and the hit path comes back encoded
	fake_feed(&os, S("def\tgamma\t%2Fp%2Fsp%20ace.c\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fsp%20ace.c\t1\t5\n.\tok\n"));

	// an unterminated final line at EOF is still answered, then exit 0
	fake_feed(&os, S("def\tbeta\t\t"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));

	// identical requests must not grow the retained arena: the perm
	// front after one request equals the front after two hundred
	fake_feed(&os, S("def\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	u8 *front1 = fake_perm_front;
	for (Size i = 0; i < 200; ++i) {
		fake_feed(&os, S("def\tbeta\t\t\n"));
	}
	CHECK(session_run_feed(&os, *a) == 0);
	CHECK(fake_perm_front == front1);
	// hello line (15) plus 200 def replies of "%2Fp%2Fa.c\t1\t5\n.\tok\n" (20)
	CHECK(captured1(&os).len == 15 + 200 * 20);

	// an overlong line errors and is drained to its newline, so the next
	// request is answered normally
	Arena ba = *a;
	u8 *big = arena_array(&ba, u8, 9000);
	for (Size i = 0; i < 9000; ++i) {
		big[i] = 'x';
	}
	fake_feed(&os, (Str){ big, 4000 });
	fake_feed(&os, (Str){ big + 4000, 4000 });
	fake_feed(&os, (Str){ big + 8000, 1000 });
	fake_feed(&os, S("\ndef\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(
		".\thello\t1\t%2Fp\n"
		"!\trequest line too long\n.\terror\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"));

	// spawned by --path (the root re-resolved from the file), the
	// highlight verb answers with the cached file's path
	fake_feed(&os, S("highlight\nquit\n"));
	CHECK(session_run_feed_path(&os, *a) == 0);
	check_str(captured1(&os), S(
		".\thello\t1\t%2Fp\n"
		"%2Fp%2F.dexter%2Fhighlight\n.\tok\n"));

	// replacing an in-session file with a non-regular one (a symlink on a
	// real fs) drops its segment (the startup sweep here; the dirty path's
	// own delete is pinned by test_session_nonregular_dirty): no hits, no warning
	a_ent->kind = OS_OTHER;
	Size err_mark = os.captured;
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n"));
	CHECK(os.captured == err_mark);
}

static Size
fake_count(Str *arr, Size n, Str path)
{
	Size c = 0;
	for (Size i = 0; i < n; ++i) {
		if (str_eq(arr[i], path)) {
			++c;
		}
	}
	return c;
}

// directory events through classify: created, root loss, rename, delete
static void
test_session_dirs(Arena scratch)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	fake_add(&os, S("/p/sub"), S(""), OS_DIR);
	fake_add(&os, S("/p/sub/deep"), S(""), OS_DIR);
	fake_add(&os, S("/p/sub/deep/c.c"), S("int csym;\n"), OS_FILE);
	fake_add(&os, S("/p/sp ace.c"), S("int gamma;\n"), OS_FILE);
	session_fixture_init(&os, scratch, S("indexed a.c\nindexed b.c\nindexed sp ace.c\nindexed sub/deep/c.c\nfiles=4 indexed=4 skipped=0 removed=0 errors=0\n"));

	// a created directory: the /p/newdir entry is deliberately absent, so
	// this run's startup discovery cannot see the subtree (a real create
	// lands mid-session, after discovery) and only classify's scan of the
	// CREATED event can find inner/x.c or watch inner/
	fake_add(&os, S("/p/newdir/inner"), S(""), OS_DIR);
	fake_add(&os, S("/p/newdir/inner/x.c"), S("int xsym;\n"), OS_FILE);
	Size watches_mark = os.nwatch_dirs;
	fake_watch_push(&os, S("/p/newdir"), WATCH_CREATED | WATCH_ISDIR);
	fake_feed(&os, S("def\txsym\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fnewdir%2Finner%2Fx.c\t1\t5\n.\tok\n"));
	CHECK(fake_count(os.watch_dirs + watches_mark,
		os.nwatch_dirs - watches_mark, S("/p/newdir/inner")) == 1);
	// newdir itself is watched twice by derivation: once before the scan
	// (so creates during it queue), once after, with the dirs on the way
	// to a scanned source
	CHECK(fake_count(os.watch_dirs + watches_mark,
		os.nwatch_dirs - watches_mark, S("/p/newdir")) == 2);

	// losing the root itself is an overflow: the warning is specific to
	// the root branch, and the query must answer from the full refresh
	// (bravo), never from the stale segment (bsym). DELETE_SELF on a
	// directory watch reaches classify as DELETED|ISDIR (watch_flags_of)
	// the overflow flag itself, called directly: over the loop the
	// startup full refresh (which runs before the startup drain)
	// masks it, since it indexes bravo anyway
	{
		Arena ea = scratch;
		Out *err = out_create(&ea, &os, 2, 4096);
		Session s = {0};
		s.perm = ea; // allocate only through the copy that lives in the struct
		s.root = S("/p");
		s.watch = FAKE_WATCH;
		s.watching = true;
		AppCtx ctx = {0};
		ctx.err = err;
		WatchEvent ev = { .path = S("/p"), .flags = WATCH_DELETED | WATCH_ISDIR };
		ClassRes res = {0};
		Arena req = ea;
		session_classify_events(&s, &os, &ctx, &ev, 1, &req, &res);
		CHECK(res.overflow);
		CHECK(!s.watching);
	}

	FakeEnt *b_ent = fake_find(&os, S("/p/b.c"));
	CHECK(b_ent != NULL);
	b_ent->text = S("int bravo;\n");
	Size captured_mark = os.captured;
	Size removed_mark = os.nwatch_removed;
	fake_watch_push(&os, S("/p"), WATCH_DELETED | WATCH_ISDIR);
	fake_feed(&os, S("def\tbravo\t\t\ndef\tbsym\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fb.c\t1\t5\n.\tok\n.\tok\n"));
	Str warn = { os.capture + captured_mark, os.captured - captured_mark };
	CHECK(str_index_str(warn, S("root directory removed"), 0x0) >= 0);
	CHECK(fake_count(os.watch_removed + removed_mark,
		os.nwatch_removed - removed_mark, S("/p")) == 1);

	// a renamed directory: /p/sub2 has no entry of its own, so startup
	// discovery misses the moved subtree and only the MOVED_TO scan can
	// index csym at its new path (and watch sub2/deep); MOVED_FROM drops
	// the old watch, and the single reply must name the new path only
	UNUSED(os_unlink(&os, S("/p/sub"), scratch));
	FakeEnt *deep = fake_find(&os, S("/p/sub/deep"));
	FakeEnt *c_ent = fake_find(&os, S("/p/sub/deep/c.c"));
	CHECK(deep != NULL && c_ent != NULL);
	deep->path = S("/p/sub2/deep");
	c_ent->path = S("/p/sub2/deep/c.c");
	Size adds_mark = os.nwatch_dirs;
	removed_mark = os.nwatch_removed;
	fake_watch_push(&os, S("/p/sub"), WATCH_MOVED_FROM | WATCH_ISDIR);
	fake_watch_push(&os, S("/p/sub2"), WATCH_MOVED_TO | WATCH_ISDIR);
	fake_feed(&os, S("def\tcsym\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fsub2%2Fdeep%2Fc.c\t1\t5\n.\tok\n"));
	CHECK(fake_count(os.watch_dirs + adds_mark,
		os.nwatch_dirs - adds_mark, S("/p/sub2/deep")) == 1);
	CHECK(fake_count(os.watch_removed + removed_mark,
		os.nwatch_removed - removed_mark, S("/p/sub")) == 1);

	// deleting the moved directory: restoring its entry lets startup
	// discovery see csym again, so only classify's DELETED handling (the
	// queued deletions under the prefix) can stop it answering, and its
	// watch must be dropped
	fake_add(&os, S("/p/sub2"), S(""), OS_DIR);
	removed_mark = os.nwatch_removed;
	fake_watch_push(&os, S("/p/sub2/deep"), WATCH_DELETED | WATCH_ISDIR);
	fake_feed(&os, S("def\tcsym\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n"));
	CHECK(fake_count(os.watch_removed + removed_mark,
		os.nwatch_removed - removed_mark, S("/p/sub2/deep")) == 1);
}

// root "/" and dotfiles: git trusts listing, walk skips
static void
test_session_classify_paths(Arena scratch)
{
	{
		Os os = {0};
		Arena ea = scratch;
		Out *err = out_create(&ea, &os, 2, 4096);
		Session s = {0};
		s.perm = ea; // allocate only through the copy that lives in the struct
		s.root = S("/");
		s.watch = FAKE_WATCH;
		s.watching = true;
		AppCtx ctx = {0};
		ctx.err = err;
		WatchEvent ev = { .path = S("/a.c"), .flags = WATCH_CHANGED };
		ClassRes res = {0};
		session_classify_events(&s, &os, &ctx, &ev, 1, &s.perm, &res);
		CHECK(res.dirty.len == 1 && str_eq(res.dirty.data[0], S("a.c")));
		CHECK(res.del.len == 0 && !res.overflow);
	}

	// git tracks .config/x.c and new dotted dir; walk skips both
	for (Size mode = 0; mode < 2; ++mode) {
		bool git_mode = mode == 0;
		Os os = {0};
		if (git_mode) {
			os.spawn_out = S(".config/x.c\n");
		}
		fake_add(&os, S("/p"), S(""), OS_DIR);
		fake_add(&os, S("/p/.config"), S(""), OS_DIR);
		fake_add(&os, S("/p/.config/x.c"), S("int xsym;\n"), OS_FILE);
		fake_add(&os, S("/p/.newdir"), S(""), OS_DIR);
		fake_add(&os, S("/p/.newdir/y.c"), S("int ysym;\n"), OS_FILE);
		Arena ta = scratch;
		DiscoverRes disc = sync_discover(&os, &ta, S("/p"));
		// the discovery spawn itself: git ls-files over every source pattern,
		// recorded by the fake (a canned success must not hide garbage argv)
		static const Str SPAWN_WANT[] = {
			SC("git"), SC("-C"), SC("/p"), SC("ls-files"), SC("-co"),
			SC("--exclude-standard"), SC("--"), SC("*.c"), SC("*.h"),
			SC("*.cc"), SC("*.cpp"), SC("*.cxx"), SC("*.hh"), SC("*.hpp"),
			SC("*.hxx"),
		};
		CHECK(os.spawn_nargs == ARRLEN(SPAWN_WANT));
		for (Size ai = 0; ai < ARRLEN(SPAWN_WANT); ++ai) {
			CHECK_ROW("spawn-argv", ai, str_eq(os.spawn_argv[ai], SPAWN_WANT[ai]));
		}
		CHECK_ROW("disc-mode", mode, disc.git == git_mode);
		CHECK_ROW("disc-mode", mode, disc.files.len == (git_mode ? 1 : 0));
		Out *err = out_create(&ta, &os, 2, 4096);
		Session s = {0};
		s.perm = ta; // allocate only through the copy that lives in the struct
		s.root = S("/p");
		s.tab.files = disc.files;
		s.tab.git = disc.git;
		s.watch = FAKE_WATCH;
		s.watching = true;
		AppCtx ctx = {0};
		ctx.err = err;
		WatchEvent ev = { .path = S("/p/.config/x.c"), .flags = WATCH_CHANGED };
		ClassRes res = {0};
		session_classify_events(&s, &os, &ctx, &ev, 1, &s.perm, &res);
		CHECK_ROW("dirty-mode", mode, res.dirty.len == (git_mode ? 1 : 0)
			&& (!git_mode || str_eq(res.dirty.data[0], S(".config/x.c"))));
		os.spawn_out = S(".newdir/y.c\n");
		WatchEvent dev = { .path = S("/p/.newdir"), .flags = WATCH_CREATED | WATCH_ISDIR };
		ClassRes dres = {0};
		session_classify_events(&s, &os, &ctx, &dev, 1, &s.perm, &dres);
		CHECK_ROW("dirty-mode", mode, dres.dirty.len == (git_mode ? 1 : 0)
			&& (!git_mode || str_eq(dres.dirty.data[0], S(".newdir/y.c"))));
	}
}

// drain beyond one batch: leftover events are consumed by the loop within
// the same apply, not left for a later request
static void
test_session_drain(Arena scratch)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	session_fixture_init(&os, scratch, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));

	// the same-size edit is invisible to the startup stat refresh, so
	// only draining past the first 64-event batch can surface beta: 160
	// fillers put a.c's event in the third batch, past what one batch
	// per apply (startup, then per request) would consume
	FakeEnt *a_ent = fake_find(&os, S("/p/a.c"));
	CHECK(a_ent != NULL);
	a_ent->text = S("int beta; \n");
	for (Size i = 0; i < 160; ++i) {
		fake_watch_push(&os, S("/p/b.c"), WATCH_CHANGED);
	}
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
	CHECK(os.qlen == 0);

	// a dirty refresh re-indexes only its dirty files: another same-size
	// a.c edit under a b.c-only event must stay invisible (the unqueued
	// outcomes are zero-filled, and OUT_PENDING is 0, so leaving them
	// pending would re-index a.c here and surface deli)
	a_ent->text = S("int deli; \n");
	fake_watch_push(&os, S("/p/b.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\tdeli\t\t\ndef\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
}

// whether a whole segment answers for `name` through the real bsearch, not
// merely whether the bytes occur somewhere in the blob
static bool
seg_has_name(Str seg_text, Str name)
{
	SegHead h = segment_head(seg_text);
	if (!h.ok) {
		return false;
	}
	Str front = str_grab(seg_text, h.front_len, STR_HEAD);
	NameHit hit = segment_bsearch(front, h, name);
	return hit.ok && hit.idx >= 0;
}

// a worker error must not commit the fresh stat: the file keeps its old
// stat (and its old segment) so a later refresh retries it
static void
test_session_stat_restore(Arena scratch)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	session_fixture_init(&os, scratch, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));

	FakeEnt *a_ent = fake_find(&os, S("/p/a.c"));
	CHECK(a_ent != NULL);

	// the retained table, called directly: a full refresh cannot observe
	// a wrongly committed stat (it zeroes the slots before its stat pass
	// and gates on the segment header), so the table itself is asserted
	Arena ea = scratch;
	Out *err = out_create(&ea, &os, 2, 4096);
	Session s = {0};
	s.perm = ea; // allocate only through the copy that lives in the struct
	s.root = S("/p");
	s.index = S("/p/.dexter");
	s.seg_dir = S("/p/.dexter/seg");
	s.tab.files.data = arena_array(&s.perm, Str, 1);
	s.tab.files.data[0] = S("a.c");
	s.tab.files.len = 1;
	s.tab.files.cap = 1;
	s.tab.stats = arena_array_zero(&s.perm, OsStat, 1);
	s.tab.stats[0] = (OsStat){ .size = 11, .mtime_ns = 12345, .kind = OS_FILE };
	s.tab.langs = arena_array_zero(&s.perm, GrammarFn *, LANG_COUNT);
	s.tab.langs[LANG_C] = tree_sitter_c;
	AppCtx ctx = {0};
	ctx.err = err;
	ctx.ncpu = 1;
	StrVec dirty = {0};
	dirty.data = arena_array(&s.perm, Str, 1);
	dirty.data[0] = S("a.c");
	dirty.len = 1;
	StrVec del = {0};

	// a same-size edit (the fake mtime moves, as a real write's does)
	// whose read fails: nothing is indexed, so the retained stat must
	// stay at the indexed state and the segment must keep alpha
	a_ent->text = S("int beta; \n");
	a_ent->mtime_ns = 77777;
	a_ent->fail_read = true;
	Size reads_before = a_ent->reads;
	Arena req = s.perm;
	CHECK(!sync_refresh_dirty(&os, &ctx, s.root, s.index, s.seg_dir, &s.tab, &s.perm, &dirty, &del, &req, true));
	CHECK(a_ent->reads == reads_before + 1); // the read was attempted, not skipped
	CHECK(s.tab.stats[0].mtime_ns == 12345 && s.tab.stats[0].size == 11);
	Arena tmp = s.perm;
	Str seg_path = segment_path(&tmp, s.seg_dir, S("a.c"));
	OsFile seg = os_read_file(&os, &tmp, seg_path);
	CHECK(err_ok(seg.err));
	CHECK(seg_has_name(seg.text, S("alpha")));
	CHECK(!seg_has_name(seg.text, S("beta")));

	// clearing the failure retries at the next dirty refresh: the fresh
	// stat commits only now, and the segment holds beta
	a_ent->fail_read = false;
	req = s.perm;
	CHECK(sync_refresh_dirty(&os, &ctx, s.root, s.index, s.seg_dir, &s.tab, &s.perm, &dirty, &del, &req, true));
	CHECK(s.tab.stats[0].mtime_ns == 77777 && s.tab.stats[0].size == 11);
	tmp = s.perm;
	seg_path = segment_path(&tmp, s.seg_dir, S("a.c"));
	seg = os_read_file(&os, &tmp, seg_path);
	CHECK(err_ok(seg.err));
	CHECK(seg_has_name(seg.text, S("beta")));

	// end to end over the session loop: another same-size edit (delta),
	// its stat matched to the segment header so startup skips it, read
	// failing under a CHANGED event: delta is absent and beta still
	// answers from the intact segment
	a_ent->text = S("int delta;\n");
	a_ent->fail_read = true;
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\tdelta\t\t\ndef\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));

	// clearing the failure and sending refresh retries the file: the
	// stat has moved (a real write advances mtime), so the full refresh
	// re-indexes it and delta answers
	a_ent->fail_read = false;
	a_ent->mtime_ns = 99999;
	fake_feed(&os, S("refresh\ndef\tdelta\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
}

// a file replaced by a non-regular one (a symlink on a real fs) drops
// its segment on the dirty refresh itself, with no warning: the table
// entry goes with it, unlike a retained stale segment
static void
test_session_nonregular_dirty(Arena scratch)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	session_fixture_init(&os, scratch, S("indexed a.c\nfiles=1 indexed=1 skipped=0 removed=0 errors=0\n"));

	FakeEnt *a_ent = fake_find(&os, S("/p/a.c"));
	CHECK(a_ent != NULL);

	// the retained table, called directly (as in test_session_stat_restore):
	// a session feed's startup full refresh would remove the segment
	// before the dirty drain ever sees it, masking a dirty-path regression
	Arena ea = scratch;
	Out *err = out_create(&ea, &os, 2, 4096);
	Session s = {0};
	s.perm = ea; // allocate only through the copy that lives in the struct
	s.root = S("/p");
	s.index = S("/p/.dexter");
	s.seg_dir = S("/p/.dexter/seg");
	s.tab.files.data = arena_array(&s.perm, Str, 1);
	s.tab.files.data[0] = S("a.c");
	s.tab.files.len = 1;
	s.tab.files.cap = 1;
	s.tab.stats = arena_array_zero(&s.perm, OsStat, 1);
	s.tab.stats[0] = (OsStat){ .size = 11, .mtime_ns = 12345, .kind = OS_FILE };
	s.tab.langs = arena_array_zero(&s.perm, GrammarFn *, LANG_COUNT);
	s.tab.langs[LANG_C] = tree_sitter_c;
	AppCtx ctx = {0};
	ctx.err = err;
	ctx.ncpu = 1;
	StrVec dirty = {0};
	dirty.data = arena_array(&s.perm, Str, 1);
	dirty.data[0] = S("a.c");
	dirty.len = 1;
	StrVec del = {0};

	// the segment is present before the flip, so its absence afterwards
	// is the dirty refresh's doing, not the fixture's
	Arena tmp = s.perm;
	Str seg_path = segment_path(&tmp, s.seg_dir, S("a.c"));
	OsFile seg = os_read_file(&os, &tmp, seg_path);
	CHECK(err_ok(seg.err));
	CHECK(seg_has_name(seg.text, S("alpha")));

	a_ent->kind = OS_OTHER;
	Arena req = s.perm;
	CHECK(sync_refresh_dirty(&os, &ctx, s.root, s.index, s.seg_dir, &s.tab, &s.perm, &dirty, &del, &req, true));
	CHECK(os.captured == 0); // fd 2: no warning
	CHECK(s.tab.files.len == 0 && filetab_find(&s.tab, S("a.c")) < 0);
	tmp = s.perm;
	seg_path = segment_path(&tmp, s.seg_dir, S("a.c"));
	seg = os_read_file(&os, &tmp, seg_path);
	CHECK(!err_ok(seg.err));
}

// a dirty refresh that cannot prepare/lock the index must fail the
// request ("refresh failed"), not answer from the stale segment: the
// CHANGED event is held past the startup drain so it lands on the
// query, and the lock armed to fail is that query's dirty lock (the
// startup full refresh locks once first)
static void
test_session_lock_fail(Arena scratch)
{
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	session_fixture_init(&os, scratch, S("indexed a.c\nfiles=1 indexed=1 skipped=0 removed=0 errors=0\n"));

	FakeEnt *a_ent = fake_find(&os, S("/p/a.c"));
	CHECK(a_ent != NULL);
	a_ent->text = S("int beta; \n"); // same size and stat: startup skips it
	os.hold_watch = 1;
	os.fail_lock_at = os.lock_calls + 2;
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n!\trefresh failed\n.\terror\n"));
	check_str(os.lock_path, S("/p/.dexter/lock")); // the lock that failed was the index lock

	// clearing the failure and re-queueing the event (the failed
	// attempt consumed it) indexes beta at the next startup drain
	os.fail_lock_at = 0;
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, scratch) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
}

static FakeEnt *
fake_seg_ent(Os *os, Arena scratch, Str rel)
{
	Arena tmp = scratch;
	Str path = segment_path(&tmp, S("/p/.dexter/seg"), rel);
	return fake_find(os, path);
}

// two identical absent-name queries in one session: the first query probes
// each segment once and caches its front, the second is served from the
// pool with no read — contract is delta(two queries) == delta(one query)
static void
test_session_segs_miss_hit(Arena scratch)
{
	Arena gen = scratch;
	Arena *a = &gen;
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	session_fixture_init(&os, *a, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
	FakeEnt *sa = fake_seg_ent(&os, *a, S("a.c"));
	FakeEnt *sb = fake_seg_ent(&os, *a, S("b.c"));
	CHECK(sa != NULL && sb != NULL);
	Size a0 = sa->reads, b0 = sb->reads;
	fake_feed(&os, S("def\tnosuch\t\t\ndef\tnosuch\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n.\tok\n"));
	{
		Os os1 = {0};
		fake_add(&os1, S("/p"), S(""), OS_DIR);
		fake_add(&os1, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
		fake_add(&os1, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
		session_fixture_init(&os1, *a, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
		FakeEnt *s1a = fake_seg_ent(&os1, *a, S("a.c"));
		FakeEnt *s1b = fake_seg_ent(&os1, *a, S("b.c"));
		CHECK(s1a != NULL && s1b != NULL);
		Size a1 = s1a->reads, b1 = s1b->reads;
		fake_feed(&os1, S("def\tnosuch\t\t\n"));
		CHECK(session_run_feed(&os1, *a) == 0);
		check_str(captured1(&os1), S(".\thello\t1\t%2Fp\n.\tok\n"));
		CHECK(sa->reads - a0 == s1a->reads - a1); // contract: two queries cost one query's reads (second is a cache hit)
		CHECK(sb->reads - b0 == s1b->reads - b1);
	}
}

// an edit landing between queries (the watch drain is held past startup
// and the first query, so it lands on the second): only a.c's front is
// invalidated and re-probed; b.c's second probe is a cache hit. both
// segments gain the dirty refresh's whole-highlight read
static void
test_session_segs_edit(Arena scratch)
{
	Arena gen = scratch;
	Arena *a = &gen;
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	session_fixture_init(&os, *a, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
	FakeEnt *sa = fake_seg_ent(&os, *a, S("a.c"));
	FakeEnt *sb = fake_seg_ent(&os, *a, S("b.c"));
	FakeEnt *src = fake_find(&os, S("/p/a.c"));
	CHECK(sa != NULL && sb != NULL && src != NULL);
	Size a0 = sa->reads, b0 = sb->reads, s0 = src->reads;
	src->text = S("int beta; \n"); // same size and stat: startup skips it
	os.hold_watch = 2;
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\talpha\t\t\ndef\tbeta\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(
		".\thello\t1\t%2Fp\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"));
	// contract: only a.c invalidates and re-probes on query 2 — exactly one
	// more read than b.c, whose second probe is a cache hit
	CHECK(sa->reads - a0 == sb->reads - b0 + 1);
	CHECK(src->reads == s0 + 1); // the dirty worker re-reads only a.c
}

// a deletion landing between queries: the second query finds no stale
// hit for the deleted file's name (its segment is unlinked and its front
// invalidated), and b.c's second probe is still a cache hit
static void
test_session_segs_delete(Arena scratch)
{
	Arena gen = scratch;
	Arena *a = &gen;
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	session_fixture_init(&os, *a, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
	FakeEnt *sb = fake_seg_ent(&os, *a, S("b.c"));
	CHECK(sb != NULL);
	Size b0 = sb->reads;
	os.hold_watch = 2;
	fake_watch_push(&os, S("/p/a.c"), WATCH_DELETED);
	fake_feed(&os, S("def\talpha\t\t\ndef\talpha\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(
		".\thello\t1\t%2Fp\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
		".\tok\n"));
	CHECK(fake_seg_ent(&os, *a, S("a.c")) == NULL); // the segment went with it
	// re-found: unlinking a's segment shifted the fake ents array under `sb`
	sb = fake_seg_ent(&os, *a, S("b.c"));
	CHECK(sb != NULL);
	{
		Os os1 = {0};
		fake_add(&os1, S("/p"), S(""), OS_DIR);
		fake_add(&os1, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
		fake_add(&os1, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
		session_fixture_init(&os1, *a, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
		FakeEnt *b1 = fake_seg_ent(&os1, *a, S("b.c"));
		CHECK(b1 != NULL);
		Size c0 = b1->reads;
		fake_feed(&os1, S("def\talpha\t\t\n"));
		CHECK(session_run_feed(&os1, *a) == 0);
		check_str(captured1(&os1), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
		// contract: b.c's second probe is a cache hit — the delete-run delta is
		// the one-query baseline plus the dirty refresh's highlight read (the
		// +1 pins the current sync_current schedule: conscious coupling)
		CHECK(sb->reads - b0 == (b1->reads - c0) + 1);
	}
}

// an explicit refresh clears the cached fronts: the next query re-reads
// every segment instead of answering from the old cache
static void
test_session_segs_refresh(Arena scratch)
{
	Arena gen = scratch;
	Arena *a = &gen;
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	session_fixture_init(&os, *a, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
	FakeEnt *sa = fake_seg_ent(&os, *a, S("a.c"));
	FakeEnt *sb = fake_seg_ent(&os, *a, S("b.c"));
	CHECK(sa != NULL && sb != NULL);
	Size a0 = sa->reads, b0 = sb->reads;
	fake_feed(&os, S("def\tnosuch\t\t\nrefresh\ndef\tnosuch\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n.\tok\n.\tok\n"));
	{
		Os os1 = {0};
		fake_add(&os1, S("/p"), S(""), OS_DIR);
		fake_add(&os1, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
		fake_add(&os1, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
		session_fixture_init(&os1, *a, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
		FakeEnt *a1e = fake_seg_ent(&os1, *a, S("a.c"));
		FakeEnt *b1e = fake_seg_ent(&os1, *a, S("b.c"));
		CHECK(a1e != NULL && b1e != NULL);
		Size a1 = a1e->reads, b1 = b1e->reads;
		fake_feed(&os1, S("def\tnosuch\t\t\n"));
		CHECK(session_run_feed(&os1, *a) == 0);
		check_str(captured1(&os1), S(".\thello\t1\t%2Fp\n.\tok\n"));
		// contract: refresh clears the pool, so each segment costs its gate
		// read plus one re-probe over the one-query baseline (+2 pins the
		// current sync_current schedule: conscious coupling)
		CHECK(sa->reads - a0 == (a1e->reads - a1) + 2);
		CHECK(sb->reads - b0 == (b1e->reads - b1) + 2);
	}
}

// a session over a 64 KiB arena: the pool carve is too small for one
// front+defs payload (over the three-quarters bound), so inserts cache
// nothing and every query re-probes — contract is correct answers at
// one extra probe per file over baseline
static void
test_session_segs_tiny_pool(Arena scratch)
{
	Arena gen = scratch;
	Os os = {0};
	// 270 lines of "int <tag>NNNNNN;\n" per file: 8 bytes of blob and 4
	// of offsets per 7-char name make each front ~3.3 KiB (segment ~7.6
	// KiB, under FAKE_CAP)
	Str srcs[2];
	for (Size f = 0; f < 2; ++f) {
		u8 *buf = arena_array(&gen, u8, 270 * 13 + 1);
		Size p = 0;
		for (Size i = 0; i < 270; ++i) {
			buf[p++] = 'i';
			buf[p++] = 'n';
			buf[p++] = 't';
			buf[p++] = ' ';
			buf[p++] = (u8)(f == 0 ? 'a' : 'b');
			Size v = i;
			for (Size d = 6; d > 0; --d) {
				buf[p + d - 1] = (u8)('0' + (v % 10));
				v /= 10;
			}
			p += 6;
			buf[p++] = ';';
			buf[p++] = '\n';
		}
		srcs[f] = (Str){ buf, p };
	}
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), srcs[0], OS_FILE);
	fake_add(&os, S("/p/b.c"), srcs[1], OS_FILE);
	session_fixture_init(&os, gen, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
	FakeEnt *sa = fake_seg_ent(&os, gen, S("a.c"));
	FakeEnt *sb = fake_seg_ent(&os, gen, S("b.c"));
	CHECK(sa != NULL && sb != NULL);
	Size a0 = sa->reads, b0 = sb->reads;
	Arena small = arena_create(test_mem + (512 << 10), 64 << 10);
	fake_feed(&os, S("def\tnosuch\t\t\ndef\tnosuch\t\t\n"));
	CHECK(session_run_feed(&os, small) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n.\tok\n.\tok\n"));
	{
		Os os1 = {0};
		fake_add(&os1, S("/p"), S(""), OS_DIR);
		fake_add(&os1, S("/p/a.c"), srcs[0], OS_FILE);
		fake_add(&os1, S("/p/b.c"), srcs[1], OS_FILE);
		session_fixture_init(&os1, gen, S("indexed a.c\nindexed b.c\nfiles=2 indexed=2 skipped=0 removed=0 errors=0\n"));
		FakeEnt *a1e = fake_seg_ent(&os1, gen, S("a.c"));
		FakeEnt *b1e = fake_seg_ent(&os1, gen, S("b.c"));
		CHECK(a1e != NULL && b1e != NULL);
		Size a1 = a1e->reads, b1 = b1e->reads;
		fake_feed(&os1, S("def\tnosuch\t\t\ndef\tnosuch\t\t\n"));
		CHECK(session_run_feed(&os1, gen) == 0);
		check_str(captured1(&os1), S(".\thello\t1\t%2Fp\n.\tok\n.\tok\n"));
		// contract: the tiny pool caches nothing (payloads over the bound),
		// costing exactly one extra probe per file over the normal-arena
		// baseline
		CHECK(sa->reads - a0 == (a1e->reads - a1) + 1);
		CHECK(sb->reads - b0 == (b1e->reads - b1) + 1);
	}
}

// a warm `def` is answered from the segment's plucked PA_DEF records: two
// identical defs in one session cost one cold def's segment reads (the
// second reads nothing), and an edit landing between queries invalidates
// the pluck with the front — no stale def survives a dirty refresh
static void
test_session_pluck(Arena scratch)
{
	Arena gen = scratch;
	Arena *a = &gen;
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	session_fixture_init(&os, *a, S("indexed a.c\nfiles=1 indexed=1 skipped=0 removed=0 errors=0\n"));
	FakeEnt *sa = fake_seg_ent(&os, *a, S("a.c"));
	FakeEnt *src = fake_find(&os, S("/p/a.c"));
	CHECK(sa != NULL && src != NULL);
	Size a0 = sa->reads;
	fake_feed(&os, S("def\talpha\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
	Size one_def = sa->reads - a0;
	CHECK(one_def > 0);
	fake_feed(&os, S("def\talpha\t\t\ndef\talpha\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
	CHECK(sa->reads - a0 == 2 * one_def); // contract: the warm def reads no segment

	// the edit's watch event is held past startup and the first query, so
	// alpha is plucked and answered before it lands; the dirty refresh then
	// drops the front and its pluck together, and beta answers instead
	src->text = S("int beta; \n"); // same size and stat: startup skips it
	os.hold_watch = 2;
	fake_watch_push(&os, S("/p/a.c"), WATCH_CHANGED);
	fake_feed(&os, S("def\talpha\t\t\ndef\tbeta\t\t\ndef\talpha\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(
		".\thello\t1\t%2Fp\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
		".\tok\n"));
}

// a planted regular *.seg with a non-canonical name is invisible to the
// index readers: the session's layout check accepts the tree instead of
// refusing to start, a query answers normally, and the startup sweep removes it
static void
test_session_planted_seg(Arena scratch)
{
	Arena gen = scratch;
	Arena *a = &gen;
	Os os = {0};
	fake_add(&os, S("/p"), S(""), OS_DIR);
	fake_add(&os, S("/p/a.c"), S("int alpha;\n"), OS_FILE);
	session_fixture_init(&os, *a, S("indexed a.c\nfiles=1 indexed=1 skipped=0 removed=0 errors=0\n"));
	fake_add(&os, S("/p/.dexter/seg/evil.seg"), S("junk"), OS_FILE);
	fake_feed(&os, S("def\talpha\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(".\thello\t1\t%2Fp\n%2Fp%2Fa.c\t1\t5\n.\tok\n"));
	CHECK(fake_find(&os, S("/p/.dexter/seg/evil.seg")) == NULL);
}

// a large untouched BSS arena: enough for the 128 MiB worker-slice floor to
// admit two workers, without paying to fill the pages
static u8 big_mem[384 << 20];

static void
test_parallel(void)
{
	Os os = {0};
	AppCtx ctx = {0};
	ctx.ncpu = 4;
	CHECK(sync_nthreads(&ctx) == 4);
	ctx.env.DEXTER_NTHREADS = S("");
	CHECK(sync_nthreads(&ctx) == 4);
	ctx.env.DEXTER_NTHREADS = S("abc");
	CHECK(sync_nthreads(&ctx) == 4);
	ctx.env.DEXTER_NTHREADS = S("0");
	CHECK(sync_nthreads(&ctx) == 4);
	ctx.env.DEXTER_NTHREADS = S("-2");
	CHECK(sync_nthreads(&ctx) == 4);
	ctx.env.DEXTER_NTHREADS = S("2x");
	CHECK(sync_nthreads(&ctx) == 4);
	ctx.env.DEXTER_NTHREADS = S(" 2");
	CHECK(sync_nthreads(&ctx) == 4);
	ctx.env.DEXTER_NTHREADS = S("3");
	CHECK(sync_nthreads(&ctx) == 3);
	ctx.env.DEXTER_NTHREADS = S("007");
	CHECK(sync_nthreads(&ctx) == 7);
	ctx.env.DEXTER_NTHREADS = S("2147483648");
	CHECK(sync_nthreads(&ctx) == MAXOF(i32));
	ctx.env.DEXTER_NTHREADS = S("99999999999999999999999");
	CHECK(sync_nthreads(&ctx) == MAXOF(i32));
	ctx.ncpu = 0;
	ctx.env.DEXTER_NTHREADS = (Str){0};
	CHECK(sync_nthreads(&ctx) == 1);

	// a refresh over the fake table with two workers: the fake runs them one
	// after another, and replay must still print in name order
	fake_add(&os, S("/p/a.c"), S("int a;\n"), OS_FILE);
	fake_add(&os, S("/p/b.c"), S("int bb;\n"), OS_FILE);
	fake_add(&os, S("/p/c.c"), S("int ccc;\n"), OS_FILE);
	Arena big = arena_create(big_mem, SIZEOF(big_mem));
	ctx.mem = big;
	ctx.ncpu = 4;
	ctx.env.DEXTER_NTHREADS = S("2");
	Out *out = out_create(&ctx.mem, &os, 2, 1 << 14);
	Out *err = out_create(&ctx.mem, &os, 2, 4096);
	int status = sync_refresh(&os, &ctx, S("/p"), S("/p/.dexter"), out, err, NULL, NULL, ctx.mem);
	out_flush(out);
	out_flush(err);
	CHECK(status == 0);
	check_str(str_from_span(os.capture, os.capture + os.captured), S(
		"indexed a.c\n"
		"indexed b.c\n"
		"indexed c.c\n"
		"files=3 indexed=3 skipped=0 removed=0 errors=0\n"));
}

int
main(void)
{
	Arena a = fresh_arena();
	a = fresh_arena();
	RUN_TEST("vec", test_vec(&a));
	a = fresh_arena();
	RUN_TEST("out", test_out(&a));
	a = fresh_arena();
	RUN_TEST("session", test_session(&a));
	a = fresh_arena();
	RUN_TEST("session_dirs", test_session_dirs(a));
	a = fresh_arena();
	RUN_TEST("session_classify_paths", test_session_classify_paths(a));
	a = fresh_arena();
	RUN_TEST("session_drain", test_session_drain(a));
	a = fresh_arena();
	RUN_TEST("session_stat_restore", test_session_stat_restore(a));
	a = fresh_arena();
	RUN_TEST("session_nonregular_dirty", test_session_nonregular_dirty(a));
	a = fresh_arena();
	RUN_TEST("session_lock_fail", test_session_lock_fail(a));
	a = fresh_arena();
	RUN_TEST("session_segs_miss_hit", test_session_segs_miss_hit(a));
	a = fresh_arena();
	RUN_TEST("session_segs_edit", test_session_segs_edit(a));
	a = fresh_arena();
	RUN_TEST("session_segs_delete", test_session_segs_delete(a));
	a = fresh_arena();
	RUN_TEST("session_segs_refresh", test_session_segs_refresh(a));
	a = fresh_arena();
	RUN_TEST("session_segs_tiny_pool", test_session_segs_tiny_pool(a));
	a = fresh_arena();
	RUN_TEST("session_pluck", test_session_pluck(a));
	a = fresh_arena();
	RUN_TEST("session_planted_seg", test_session_planted_seg(a));
	a = fresh_arena();
	RUN_TEST("usage", test_usage(&a));
	a = fresh_arena();
	RUN_TEST("help-version", test_help_version(a));
	a = fresh_arena();
	RUN_TEST("cli_errors", test_cli_errors(a));
	a = fresh_arena();
	RUN_TEST("segment", test_segment(&a));
	a = fresh_arena();
	RUN_TEST("parse_c_funcs", test_parse_c_funcs(a));
	a = fresh_arena();
	RUN_TEST("parse_c_types", test_parse_c_types(a));
	a = fresh_arena();
	RUN_TEST("parse_cpp_names", test_parse_cpp_names(a));
	a = fresh_arena();
	RUN_TEST("parse_cpp_templates", test_parse_cpp_templates(a));
	a = fresh_arena();
	RUN_TEST("query_run", test_query_run(a));
	a = fresh_arena();
	RUN_TEST("hit_text_reads", test_hit_text_reads(a));
	a = fresh_arena();
	RUN_TEST("grammar_seam", test_grammar_seam(a));
	a = fresh_arena();
	RUN_TEST("read_source_file", test_read_source_file(a));
	a = fresh_arena();
	RUN_TEST("parallel", test_parallel());
	return test_result("test");
}
