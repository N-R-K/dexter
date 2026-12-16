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
	bool       fail_write;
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
	if (os->fail_write) {
		return err_fail(S("fake: write failed"));
	}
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

static void
test_str(Arena *a)
{
	CHECK(str_eq(S("abc"), S("abc")));
	CHECK(!str_eq(S("abc"), S("abd")));
	CHECK(!str_eq(S("abc"), S("ab")));
	CHECK(str_eq((Str){0}, (Str){0}));

	Str c = str_from_cstr("hello");
	check_str(c, S("hello"));
	CHECK(str_from_cstr(NULL).s == NULL);

	Arena empty = arena_create(NULL, 0);
	CHECK(arena_array(&empty, max_align_t, 0) != NULL);
	Str empty_dup = str_dup(&empty, S(""));
	CHECK(empty_dup.s != NULL);
	CHECK(empty_dup.len == 0);

	Arena d = *a;
	Str dup = str_dup(&d, c);
	CHECK(dup.s != c.s);
	check_str(dup, c);

	// extends in place when the head sits at the arena front
	Arena ip = *a;
	Str head = str_dup(&ip, S("foo"));
	Str cat = str_cat(&ip, head, S("bar"));
	CHECK(cat.s == head.s);
	check_str(cat, S("foobar"));

	// copies when an allocation has moved the front past the head
	Arena cp = *a;
	Str head2 = str_dup(&cp, S("foo"));
	UNUSED(arena_array(&cp, u8, 8));
	Str cat2 = str_cat(&cp, head2, S("baz"));
	CHECK(cat2.s != head2.s);
	check_str(cat2, S("foobaz"));
	check_str(head2, S("foo"));

	char *z = str_to_cstr(c, &cp);
	CHECK(z[5] == '\0');
	CHECK(str_eq(str_from_cstr(z), c));
}

typedef struct {
	i32 *data;
	Size len, cap;
} I32Vec;

static void
test_vec(Arena *a)
{
	Arena g = *a;
	I32Vec v = {0};
	for (Size i = 0; i < 100; ++i) {
		*vec_push(&v, &g) = CAST(i32, i);
	}
	CHECK(v.len == 100);
	CHECK(v.cap >= 100 && v.cap < 200); // holds the elements, no wild over-allocation
	for (Size i = 0; i < v.len; ++i) {
		CHECK_ROW("vec", i, v.data[i] == CAST(i32, i));
	}

	// an interleaved allocation keeps the backing block off the front, so
	// growth has to copy the elements
	Arena c = *a;
	I32Vec w = {0};
	for (Size i = 0; i < 20; ++i) {
		*vec_push(&w, &c) = CAST(i32, i);
		UNUSED(arena_array(&c, u8, 1));
	}
	CHECK(w.len == 20);
	CHECK(w.cap > 20 && w.cap < 40); // holds the elements, no wild over-allocation
	for (Size i = 0; i < w.len; ++i) {
		CHECK_ROW("vec-copy", i, w.data[i] == CAST(i32, i));
	}
}

static void
test_out(Arena *a)
{
	// a flush happens when the buffer is full, not before
	Os os = {0};
	Arena s1 = *a;
	Out *o = out_create(&s1, &os, 2, 4);
	out_str(o, S("ab"));
	CHECK(os.captured == 0);
	out_str(o, S("cd"));
	CHECK(os.captured == 0);
	out_str(o, S("e"));
	CHECK(!o->err);
	CHECK(os.captured == 4);
	out_flush(o);
	CHECK(os.captured == 5);
	check_str(str_from_span(os.capture, os.capture + os.captured), S("abcde"));

	// the silent sink keeps no bytes and never fails
	Os sink_os = {0};
	Arena s2 = *a;
	Out *sink = out_create(&s2, &sink_os, -2, 4);
	out_str(sink, S("nothing at all"));
	out_flush(sink);
	CHECK(!sink->err);
	CHECK(sink_os.captured == 0);

	// one failed write is sticky and the rest is dropped
	Os bad = { .fail_write = true };
	Arena s3 = *a;
	Out *bo = out_create(&s3, &bad, 2, 2);
	out_str(bo, S("abc"));
	CHECK(bo->err);
	out_flush(bo);
	CHECK(bo->err);
	CHECK(bad.captured == 0);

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

static void
test_pct(Arena *a)
{
	// encoding: unreserved bytes pass through, the rest is %HH uppercase
	Os os = {0};
	Arena s1 = *a;
	Out *o = out_create(&s1, &os, 2, 64);
	out_str_pct(o, S("abc-_.~09AZaz"));
	out_flush(o);
	check_str(str_from_span(os.capture, os.capture + os.captured), S("abc-_.~09AZaz"));

	Os os2 = {0};
	Arena s2 = *a;
	Out *o2 = out_create(&s2, &os2, 2, 64);
	out_str_pct(o2, S("/a b\tc%d\ne"));
	out_flush(o2);
	check_str(str_from_span(os2.capture, os2.capture + os2.captured), S("%2Fa%20b%09c%25d%0Ae"));

	// decoding inverts it, lowercase hex included; '+' is a literal
	Arena d = *a;
	PctRes r = str_pct_decode(&d, S("%2f%2F%41a+b"));
	CHECK(r.ok);
	check_str(r.text, S("//Aa+b"));

	// a round trip over bytes that need encoding, utf-8 included
	Os os3 = {0};
	Arena s3 = *a;
	Out *o3 = out_create(&s3, &os3, 2, 128);
	out_str_pct(o3, S("/a b\tc%d\ne\xc3\xa9~"));
	out_flush(o3);
	// the encoded form itself, non-ASCII included: a round trip alone would
	// pass an encoder that emitted the raw UTF-8 bytes
	check_str(str_from_span(os3.capture, os3.capture + os3.captured),
		S("%2Fa%20b%09c%25d%0Ae%C3%A9~"));
	Arena rd = *a;
	PctRes back = str_pct_decode(&rd, str_from_span(os3.capture, os3.capture + os3.captured));
	CHECK(back.ok);
	check_str(back.text, S("/a b\tc%d\ne\xc3\xa9~"));

	// a `%` not followed by two hex digits fails
	static const Str BAD[] = { SC("%"), SC("%1"), SC("%zz"), SC("%1z"), SC("a%") };
	for (Size i = 0; i < ARRLEN(BAD); ++i) {
		Arena bd = *a;
		PctRes br = str_pct_decode(&bd, BAD[i]);
		CHECK_ROW("pct-bad", i, !br.ok);
	}
}

static void
test_usage(Arena *a)
{
	Os os = {0};
	AppCtx ctx = {0};
	ctx.mem = *a;
	ctx.ncpu = 1;
	CHECK(dexter_run(&os, &ctx) == 2);
	check_str(str_from_span(os.capture, os.capture + os.captured), CLI_USAGE);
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
		check_str(str_from_span(os.capture1, os.capture1 + os.captured1),
			cases[i].version ? CLI_VERSION : CLI_USAGE);
		CHECK(os.captured == 0); // nothing on stderr
	}
}

static void
test_cli_errors(Arena scratch)
{
	// built before ctx.mem copies the arena: an unknown subcommand bails with
	// the same usage, one diagnostic line in front of it
	Str sync_err = str_cat(&scratch, S("dexter: unknown subcommand: sync\n"), CLI_USAGE);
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
	};
	Size nargs[] = { 1, 1, 4, 3, 3, 3, 2, 1, 4, 3, 3, 4, 4, 4, 4, 4, 4, 3, 3, 4 };
	// the exact diagnostic per case, in case order: any single byte of output
	// must not pass for the right complaint
	Str wants[] = {
		sync_err,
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
	};
	for (Size i = 0; i < ARRLEN(cases); ++i) {
		os.captured = 0;
		ctx.args = cases[i];
		ctx.nargs = nargs[i];
		CHECK_ROW("cli-error", i, dexter_run(&os, &ctx) == 2);
		CHECK_ROW("cli-diagnostic", i,
			str_eq(str_from_span(os.capture, os.capture + os.captured), wants[i]));
	}
}

static void
test_hash_hex(void)
{
	u64 a = str_hash(S("hello"));
	u64 b = str_hash(S("hello"));
	u64 c = str_hash(S("hello!"));
	CHECK(a == b);
	CHECK(a != c);

	// chibihash64 v2 reference values (seed 0x67), one per length branch
	u8 buf[16];
	check_str(hex_u64(buf, str_hash(S(""))), S("B9CB361DFB5F5F0E"));
	check_str(hex_u64(buf, str_hash(S("a"))), S("E6288B3DDA834A19"));
	check_str(hex_u64(buf, str_hash(S("hello"))), S("18DE9AE6AE6086C0"));
	check_str(hex_u64(buf, str_hash(S("abcdefgh"))), S("6CC413201C472BAA"));
	check_str(hex_u64(buf, str_hash(S("0123456789abcdef0123456789abcdef"))),
	          S("394AB99DC5E1C811"));
	check_str(hex_u64(buf, str_hash(S("0123456789abcdef0123456789abcdefg"))),
	          S("0B3C5B53C7A01340"));
	check_str(hex_u64(buf, 0xdeadbeefULL), S("00000000DEADBEEF"));
}

static void
test_str_more(Arena *a)
{
	// str_trim strips the set from each flagged end only, interior kept
	check_str(str_trim(S("xxhelloxx"), S("x"), STR_HEAD | STR_TAIL), S("hello"));
	check_str(str_trim(S("  hi there  "), S(" "), STR_HEAD | STR_TAIL), S("hi there"));
	check_str(str_trim(S("aaaa"), S("a"), STR_HEAD | STR_TAIL), S(""));
	check_str(str_trim(S(""), S("x"), STR_HEAD | STR_TAIL), S(""));
	check_str(str_trim(S("xxhelloxx"), S("x"), STR_HEAD), S("helloxx"));
	check_str(str_trim(S("xxhelloxx"), S("x"), STR_TAIL), S("xxhello"));

	// src_line: a CRLF ending loses its \r, an out-of-range line is empty
	{
		Arena lm = *a;
		Str src = S("one\r\ntwo\nthree");
		LineVec lines = src_line_map(&lm, src);
		check_str(src_line(src, lines, 1), S("one"));
		check_str(src_line(src, lines, 2), S("two"));
		check_str(src_line(src, lines, 3), S("three"));
		CHECK(src_line(src, lines, 0).s == NULL);
		CHECK(src_line(src, lines, 4).s == NULL);
	}

	CHECK(str_match(S("foo.c"), S(".c"), STR_TAIL));
	CHECK(!str_match(S("foo.cc"), S(".c"), STR_TAIL));
	CHECK(str_cmp(S("a"), S("z")) == -1); // normalized to -1/0/1, gaps > 1 on purpose
	CHECK(str_cmp(S("abc"), S("abc")) == 0);
	CHECK(str_cmp(S("abcd"), S("a")) == 1);

	StrPair p = str_chop(S("a/b/c"), '/', STR_REVERSE);
	check_str(p.head, S("a/b"));
	check_str(p.tail, S("c"));
	CHECK(p.found);
	check_str(path_parent(S("/a/b/c")), S("/a/b"));
	check_str(path_parent(S("foo.c")), S("."));
	check_str(path_parent(S("/foo.c")), S("/"));

	// parse_i64: the whole string must be the number, within [lo, hi]; an
	// empty string is PARSE_EMPTY, never a parsed 0
	CHECK(parse_i64(S("0"), -10, 10).err == PARSE_OK &&
		parse_i64(S("0"), -10, 10).val == 0);
	CHECK(parse_i64(S("-42"), -100, 100).err == PARSE_OK &&
		parse_i64(S("-42"), -100, 100).val == -42);
	CHECK(parse_i64(S("9223372036854775807"), MINOF(i64), MAXOF(i64)).err == PARSE_OK &&
		parse_i64(S("9223372036854775807"), MINOF(i64), MAXOF(i64)).val == MAXOF(i64));
	CHECK(parse_i64(S("-9223372036854775808"), MINOF(i64), MAXOF(i64)).err == PARSE_OK &&
		parse_i64(S("-9223372036854775808"), MINOF(i64), MAXOF(i64)).val == MINOF(i64));
	CHECK(parse_i64(S(""), MINOF(i64), MAXOF(i64)).err == PARSE_EMPTY);
	CHECK(parse_i64(S("-"), MINOF(i64), MAXOF(i64)).err == PARSE_INVALID);
	CHECK(parse_i64(S("12x"), MINOF(i64), MAXOF(i64)).err == PARSE_INVALID);
	CHECK(parse_i64(S("+1"), MINOF(i64), MAXOF(i64)).err == PARSE_INVALID);
	CHECK(parse_i64(S(" 1"), MINOF(i64), MAXOF(i64)).err == PARSE_INVALID);
	CHECK(parse_i64(S("5"), 6, 10).err == PARSE_TOO_LOW);
	CHECK(parse_i64(S("11"), 6, 10).err == PARSE_TOO_HIGH);
	CHECK(parse_i64(S("-5"), -10, -6).err == PARSE_TOO_HIGH);
	CHECK(parse_i64(S("9223372036854775808"), MINOF(i64), MAXOF(i64)).err == PARSE_TOO_HIGH);
	CHECK(parse_i64(S("-9223372036854775809"), MINOF(i64), MAXOF(i64)).err == PARSE_TOO_LOW);
}

static void
test_path(Arena *a)
{
	check_str(path_join(a, S("/tmp"), S("x")), S("/tmp/x"));
	check_str(path_join(a, S("/tmp/"), S("x")), S("/tmp/x"));

	check_str(path_canon(a, S("/a/b"), S("c")), S("/a/b/c"));
	check_str(path_canon(a, S("/a/b"), S("./c")), S("/a/b/c"));
	check_str(path_canon(a, S("/a/b"), S("../c")), S("/a/c"));
	check_str(path_canon(a, S("/a/b"), S("/x//y/./z/..")), S("/x/y"));
	check_str(path_canon(a, S("/a/b"), S("/")), S("/"));
	check_str(path_canon(a, S("/a/../b"), S("c")), S("/b/c"));
	check_str(path_canon(a, S("/a/b"), S("../../../../x")), S("/x"));
	check_str(path_canon(a, S("/"), S("../..")), S("/"));
	check_str(path_rel_under(S("/"), S("/a.c")), S("a.c"));
	check_str(path_rel_under(S("/p"), S("/p/a.c")), S("a.c"));
	check_str(path_rel_under(S("/p"), S("/p/sub/x.c")), S("sub/x.c"));
	CHECK(path_rel_under(S("/"), S("/")).s == NULL);
	CHECK(path_rel_under(S("/p"), S("/p")).s == NULL);
	CHECK(path_rel_under(S("/p"), S("/p/")).s == NULL);
	CHECK(path_rel_under(S("/"), S("//")).s == NULL);
	CHECK(path_rel_under(S("/p"), S("/px.c")).s == NULL);
	CHECK(path_rel_under(S("/p"), S("/q/a.c")).s == NULL);
	// the walk joins into the arena and pops in place: nothing is left behind
	u8 *before = a->beg;
	Str canon = path_canon(a, S("/a/b/c"), S("../../d/e/../f"));
	CHECK(canon.s == before && canon.s + canon.len == a->beg);
	check_str(canon, S("/a/d/f"));
}

static void
test_sort(Arena *a)
{
	Str s[] = { S("b"), S("a"), S("d"), S("c") };
	sort_str(s, ARRLEN(s));
	CHECK(str_eq(s[0], S("a")));
	CHECK(str_eq(s[1], S("b")));
	CHECK(str_eq(s[2], S("c")));
	CHECK(str_eq(s[3], S("d")));

	Str s2[] = { S("g"), S("a"), S("f"), S("d"), S("c"), S("b"), S("e"), S("a") };
	sort_str(s2, ARRLEN(s2));
	check_str(s2[0], S("a"));
	check_str(s2[1], S("a"));
	check_str(s2[2], S("b"));
	check_str(s2[3], S("c"));
	check_str(s2[4], S("d"));
	check_str(s2[5], S("e"));
	check_str(s2[6], S("f"));
	check_str(s2[7], S("g"));

	Str s3[] = { S("b"), S("a"), S("b"), S("a"), S("c") };
	CHECK(strs_sortuniq(s3, ARRLEN(s3)) == 3);
	CHECK(str_eq(s3[0], S("a")) && str_eq(s3[1], S("b")) && str_eq(s3[2], S("c")));
	CHECK(strs_sortuniq(NULL, 0) == 0);
	CHECK(strs_lower_bound(s3, 3, S("b")) == 1);
	CHECK(strs_bsearch(s3, 3, S("b")) == 1 && strs_bsearch(s3, 3, S("z")) == (Size)-1);

	RecBag rb = {0};
	*bag_push(&rb, a) = (Rec){ 2, -1, 10, 1, 1, 0 };
	*bag_push(&rb, a) = (Rec){ 1, -1, 20, 2, 1, 0 };
	*bag_push(&rb, a) = (Rec){ 1, -1, 5,  9, 1, 0 };
	*bag_push(&rb, a) = (Rec){ 1, -1, 5,  1, 2, 0 };
	sort_rec(&rb);
	CHECK(bag_at(&rb, 0)->name == 1 && bag_at(&rb, 0)->line == 5 && bag_at(&rb, 0)->col == 1);
	CHECK(bag_at(&rb, 1)->name == 1 && bag_at(&rb, 1)->line == 5 && bag_at(&rb, 1)->col == 9);
	CHECK(bag_at(&rb, 2)->name == 1 && bag_at(&rb, 2)->line == 20);
	CHECK(bag_at(&rb, 3)->name == 2);

	RecBag rb2 = {0};
	for (Size i = 0; i < 100; ++i) {
		*bag_push(&rb2, a) = (Rec){ CAST(i32, 100 - i), -1, CAST(i32, 100 - i), (u16)i, 1, 0 };
	}
	sort_rec(&rb2);
	CHECK(rb2.len == 100);
	// the literal expected order (name asc, then line, then col): checking
	// with rec_cmp itself could not disagree with the sort
	for (Size i = 0; i < rb2.len; ++i) {
		CHECK_ROW("sort_rec100", i, bag_at(&rb2, i)->name == CAST(i32, i + 1)
			&& bag_at(&rb2, i)->line == CAST(i32, i + 1)
			&& bag_at(&rb2, i)->col == CAST(u16, 99 - i));
	}
}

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
	CHECK(h.format == 3); // the on-disk format version, pinned as a literal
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

	// the name table searched in place: first, last, between and outside
	{
		Str front = str_grab(bytes, h.front_len, STR_HEAD);
		NameHit hit = segment_bsearch(front, h, S("bar"));
		CHECK(hit.ok && hit.idx == 0);
		hit = segment_bsearch(front, h, S("foo"));
		CHECK(hit.ok && hit.idx == 1);
		hit = segment_bsearch(front, h, S("baz"));
		CHECK(hit.ok && hit.idx == -1);
		hit = segment_bsearch(front, h, S("aaa"));
		CHECK(hit.ok && hit.idx == -1);
		hit = segment_bsearch(front, h, S("zzz"));
		CHECK(hit.ok && hit.idx == -1);
		OffHit off = segment_name_off(front, h, S("bar"));
		CHECK(off.ok && off.off == 0);
		off = segment_name_off(front, h, S("foo"));
		CHECK(off.ok && off.off == 4);
		off = segment_name_off(front, h, S("nope"));
		CHECK(off.ok && off.off == -1);
		ScopeHit sh = segment_scope_str(front, h, -1);
		CHECK(sh.ok && sh.text.s == NULL);
		sh = segment_scope_str(front, h, 0);
		CHECK(sh.ok);
		check_str(sh.text, S("bar"));
		sh = segment_scope_str(front, h, 4);
		CHECK(sh.ok);
		check_str(sh.text, S("foo"));
		CHECK(!segment_scope_str(front, h, -2).ok);
		CHECK(!segment_scope_str(front, h, 9999).ok);
	}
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

// parse_source hands segment_write a name table that is sorted and unique
static bool
parsed_names_ok(Parsed p)
{
	for (Size i = 1; i < p.names.len; ++i) {
		if (str_cmp(*bag_at(&p.names, i - 1), *bag_at(&p.names, i)) >= 0) {
			return false;
		}
	}
	return true;
}

static void
test_parse_c(Arena *a)
{
	Os os = {0};
	GrammarFn *langs[LANG_COUNT] = {0};
	langs[LANG_C] = tree_sitter_c;
	langs[LANG_CPP] = tree_sitter_cpp;
	Arena s;

	// a prototype, a definition with params and a local, and a call to it
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("add.c"), S(
			"int add(int x, int y);\n"
			"int add(int x, int y) { int z = x + y; return z; }\n"
			"int main(void) { return add(1, 2); }\n"));
		// hand-counted from the snippet: decl add+x+y, defline
		// add+x+y+z+xuse+yuse+zuse, mainline main+addcall; names add/main/x/y/z
		CHECK(p.names.len == 5 && p.recs.len == 12);
		CHECK(parsed_count(p, S("add"), PK_FUNC, PA_DEF) == 1);
		CHECK(parsed_count(p, S("x"), PK_PARAM, PA_DEF) == 2);
		CHECK(parsed_count(p, S("x"), PK_NAME, PA_USE) == 1);
		CHECK(parsed_names_ok(p));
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
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("v.c"), S(
			"int v;\n"
			"int f(void) { int v = 1; return v; }\n"
			"int g(void) { int v = 2; return v; }\n"));
		// hand-counted: vfile, f, v-in-f, vuse-in-f, g, v-in-g, vuse-in-g
		CHECK(p.names.len == 3 && p.recs.len == 7);
		CHECK(parsed_has_scope(p, S("v"), PK_VAR, PA_DEF, (Str){0}));
		CHECK(parsed_has_scope(p, S("v"), PK_VAR, PA_DEF, S("f")));
		CHECK(parsed_has_scope(p, S("v"), PK_VAR, PA_DEF, S("g")));
		CHECK(parsed_has_scope(p, S("v"), PK_NAME, PA_USE, S("f")));
		CHECK(parsed_has_scope(p, S("v"), PK_NAME, PA_USE, S("g")));
	}

	// a typedef'd struct with a field, and an enum with two constants
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("t.h"), S(
			"typedef struct S { int n; } S;\n"
			"enum E { A, B = 2 };\n"));
		CHECK(parsed_names_ok(p));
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
	s = *a;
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
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("anon.c"), S(
			"int f(void) { struct { int m; } v; return v.m; }\n"
			"enum E { A } g(void) { return A; }\n"));
		CHECK(parsed_has_scope(p, S("m"), PK_FIELD, PA_DEF, S("f")));
		CHECK(parsed_has_scope(p, S("A"), PK_ENUM, PA_DEF, (Str){0}));
		CHECK(parsed_has_scope(p, S("A"), PK_NAME, PA_USE, S("g")));
	}

	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("m.c"), S(
			"#define MAX(a, b) ((a) > (b) ? (a) : (b))\n"));
		CHECK(parsed_has(p, S("MAX"), PK_MACRO, PA_DEF));
		CHECK(!parsed_has(p, S("MAX"), PK_NAME, PA_USE));
	}

	// extern is a declaration, the following definition is the symbol
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("g.c"), S("extern int gvar;\nint gvar;\n"));
		CHECK(parsed_has(p, S("gvar"), PK_VAR, PA_DECL));
		CHECK(parsed_has(p, S("gvar"), PK_VAR, PA_DEF));
	}

	// a syntax error is advisory: the walk still extracts what parsed
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("bad.c"), S(
			"int f(void) { return 0; }\n"
			"int g(void) { return 1\n"));
		CHECK(parsed_count(p, S("f"), PK_FUNC, PA_DEF) == 1);
		CHECK(parsed_has(p, S("f"), PK_FUNC, PA_DEF));
	}

	// one-based line and byte column, from the identifier's start
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("pos.c"), S("int a;\nint b;\n"));
		i32 line = 0;
		u16 col = 0;
		CHECK(parsed_find(p, S("b"), PK_VAR, PA_DEF, &line, &col));
		CHECK(line == 2 && col == 5);
	}

	// unknown languages index as empty, not as a crash; C++ extracts like C
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("x.txt"), S("int x;\n"));
		CHECK(p.names.len == 0 && p.recs.len == 0);
		Parsed q = parse_source(langs, &s, S("x.cc"), S("int x;\n"));
		CHECK(parsed_has(q, S("x"), PK_VAR, PA_DEF));
	}

	// every C++ spelling in the extension table extracts like .cc
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("x.cxx"), S("int x;\n"));
		CHECK(parsed_count(p, S("x"), PK_VAR, PA_DEF) == 1);
		Parsed q = parse_source(langs, &s, S("x.hh"), S("int x;\n"));
		CHECK(parsed_count(q, S("x"), PK_VAR, PA_DEF) == 1);
		Parsed r = parse_source(langs, &s, S("x.hxx"), S("int x;\n"));
		CHECK(parsed_count(r, S("x"), PK_VAR, PA_DEF) == 1);
	}

	// a name past the u16 column bound clamps to it instead of wrapping
	s = *a;
	{
		u8 *buf = arena_array(&s, u8, 70000 + 16);
		for (Size i = 0; i < 70000; ++i) {
			buf[i] = ' ';
		}
		buf_put_cstr((char *)buf + 70000, 16, S("int clamped;\n"));
		Parsed p = parse_source(langs, &s, S("clamp.c"), (Str){ buf, 70013 });
		i32 line = 0;
		u16 col = 0;
		CHECK(parsed_find(p, S("clamped"), PK_VAR, PA_DEF, &line, &col));
		CHECK(line == 1 && col == MAXOF(u16));
	}

	// a qualified definition records the tail and the full name at one site,
	// both on the tail's column; a qualified call records both too
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("w.cpp"), S(
			"class Widget { public: void draw(int s); };\n"
			"void Widget::draw(int s) { }\n"
			"namespace outer { namespace inner { int free_fn(int x) { return x; } } }\n"
			"int caller(void) { outer::inner::free_fn(1); Widget w; w.draw(2); return 0; }\n"));
		CHECK(parsed_names_ok(p));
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
	s = *a;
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
	s = *a;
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
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("bad.cpp"), S(
			"bool Widget::operator bool() const { return true; }\n"));
		CHECK(!parsed_has(p, S("bool"), PK_FUNC, PA_DEF));
		CHECK(p.recs.len == 0);
	}

	// the valid out-of-line conversion spelling parses cleanly: both trimmed
	// records, and no phantom use under the untrimmed span
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("conv.cpp"), S(
			"Widget::operator bool() const { return true; }\n"));
		CHECK(parsed_has(p, S("operator bool"), PK_FUNC, PA_DEF));
		CHECK(parsed_has(p, S("Widget::operator bool"), PK_FUNC, PA_DEF));
		CHECK(!parsed_has(p, S("operator bool() const"), PK_NAME, PA_USE));
		CHECK(!parsed_has(p, S("operator bool"), PK_NAME, PA_USE));
	}

	// a templated qualified definition is one definition pair, not a use too;
	// names inside template arguments of a qualified spelling are still uses
	s = *a;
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
	s = *a;
	{
		Parsed p = parse_source(langs, &s, S("fp.hpp"), S(
			"class W { public: void (*make())(int); void (*fp)(int); };\n"));
		CHECK(parsed_has(p, S("make"), PK_FUNC, PA_DECL));
		CHECK(parsed_has(p, S("fp"), PK_FIELD, PA_DEF));
	}

	// an explicit specialization takes its template's name; template
	// parameters themselves are not recorded, their uses still are
	s = *a;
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

	// init resolves each present language's grammar through os_symbol; a
	// failure leaves that language unloaded and reported, never fatal
	{
		Arena ia = *a;
		GrammarFn *init_langs[LANG_COUNT] = {0};
		StrVec c_files = {0};
		*vec_push(&c_files, &ia) = S("x.c");
		InitLangsRes ires = parse_init_langs(&os, &ia, c_files, init_langs);
		CHECK((ires.loaded & ((i32)1 << LANG_C)) != 0);
		CHECK(init_langs[LANG_C] == tree_sitter_c && init_langs[LANG_CPP] == NULL);
		check_str(str_from_cstr(os.symbol_lib), S("libtree-sitter-c"));
		check_str(str_from_cstr(os.symbol_name), S("tree_sitter_c"));

		GrammarFn *cc_langs[LANG_COUNT] = {0};
		StrVec cc_files = {0};
		*vec_push(&cc_files, &ia) = S("x.cc");
		ires = parse_init_langs(&os, &ia, cc_files, cc_langs);
		CHECK((ires.loaded & ((i32)1 << LANG_CPP)) != 0);
		CHECK(cc_langs[LANG_C] == NULL && cc_langs[LANG_CPP] == tree_sitter_cpp);
		check_str(str_from_cstr(os.symbol_lib), S("libtree-sitter-cpp"));
		check_str(str_from_cstr(os.symbol_name), S("tree_sitter_cpp"));

		// one language missing: the other still loads
		StrVec both_files = {0};
		*vec_push(&both_files, &ia) = S("x.c");
		*vec_push(&both_files, &ia) = S("x.cc");
		os.fail_cpp_grammar = true;
		GrammarFn *mix_langs[LANG_COUNT] = {0};
		ires = parse_init_langs(&os, &ia, both_files, mix_langs);
		CHECK((ires.loaded & ((i32)1 << LANG_C)) != 0);
		CHECK((ires.loaded & ((i32)1 << LANG_CPP)) == 0);
		CHECK(mix_langs[LANG_C] == tree_sitter_c && mix_langs[LANG_CPP] == NULL);
		CHECK(ires.err[LANG_CPP].code == OS_ERR_FAIL);
		check_str(ires.err[LANG_CPP].text, S("fake: grammar missing"));
		ires = parse_init_langs(&os, &ia, cc_files, mix_langs);
		CHECK(ires.loaded == 0);
		os.fail_cpp_grammar = false;

		os.fail_grammar = true;
		GrammarFn *fail_langs[LANG_COUNT] = {0};
		ires = parse_init_langs(&os, &ia, c_files, fail_langs);
		CHECK(ires.loaded == 0);
		CHECK(fail_langs[LANG_C] == NULL && ires.err[LANG_C].code == OS_ERR_FAIL);
		check_str(ires.err[LANG_C].text, S("fake: grammar missing"));
		os.fail_grammar = false;

		// a grammar entry point returning NULL fails the probe: set_language
		// accepts a NULL language, so init must reject it outright
		os.null_grammar = true;
		GrammarFn *null_langs[LANG_COUNT] = {0};
		ires = parse_init_langs(&os, &ia, c_files, null_langs);
		CHECK(ires.loaded == 0);
		CHECK(null_langs[LANG_C] == NULL);
		os.null_grammar = false;
	}
}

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
	// a read error propagates unchanged: the sync worker branches on it
	f = read_source_file(&os, &scratch, S("/p/missing.c"));
	CHECK(f.err.code == OS_ERR_MISSING);
	// a directory is rejected by the read's kind check
	fake_add(&os, S("/p/dir.c"), S(""), OS_DIR);
	f = read_source_file(&os, &scratch, S("/p/dir.c"));
	CHECK(!err_ok(f.err));
	CHECK(str_eq(f.err.text, S("not a regular file")));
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
	fake_add(&os, S("/p/b.c"), S("int bsym;\n"), OS_FILE);
	fake_add(&os, S("/p/sub"), S(""), OS_DIR);
	fake_add(&os, S("/p/sub/deep"), S(""), OS_DIR);
	fake_add(&os, S("/p/sub/deep/c.c"), S("int csym;\n"), OS_FILE);
	fake_add(&os, S("/p/sp ace.c"), S("int gamma;\n"), OS_FILE);

	session_fixture_init(&os, *a, S("indexed a.c\nindexed b.c\nindexed sp ace.c\nindexed sub/deep/c.c\nfiles=4 indexed=4 skipped=0 removed=0 errors=0\n"));

	// protocol basics over one scripted stdin: hits are TSV with no text
	// field, framing ends each reply, a bad request errors and the loop
	// continues, and quit ends the session (the last def is never read)
	fake_feed(&os, S("def\talpha\t\t\nrefs\talpha\t\t\nbogus\ndef\t%zz\t\t\ndef\t\nquit\textra\nrefresh\textra\nhighlight\textra\nquit\ndef\talpha\t\t\n"));
	CHECK(session_run_feed(&os, *a) == 0);
	check_str(captured1(&os), S(
		".\thello\t1\t%2Fp\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
		"%2Fp%2Fa.c\t1\t5\n.\tok\n"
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

// two identical absent-name queries in one session: startup reads each
// segment twice (the layout check, then the full refresh's sync_current
// gate), the first query probes each once and caches its front, the second
// is served from the pool with no read — the same delta as one query alone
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
	CHECK(sa->reads == a0 + 3); // startup 2 + first probe 1 + second probe 0
	CHECK(sb->reads == b0 + 3);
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
		CHECK(s1a->reads == a1 + 3); // baseline: one query, same delta
		CHECK(s1b->reads == b1 + 3);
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
	// a-seg: startup 2 + query1 probe 1 (a miss carries its records, so
	// no reload read) + highlight 1 + query2 probe 1 (invalidated);
	// b-seg: startup 2 + query1 probe 1 + highlight 1 + query2 hit 0
	CHECK(sa->reads == a0 + 5);
	CHECK(sb->reads == b0 + 4);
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
	// b-seg: startup 2 + query1 probe 1 + the dirty refresh's highlight
	// (over the surviving segments) 1 + query2 cache-hit probe 0. re-found:
	// unlinking a's segment shifted the fake ents array under `sb`
	sb = fake_seg_ent(&os, *a, S("b.c"));
	CHECK(sb != NULL && sb->reads == b0 + 4);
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
	// startup 2 + query1 probe 1 + refresh sync_current gate 1 + query2
	// probe 1 (the refresh cleared the pool; without it query2 hits at 0)
	CHECK(sa->reads == a0 + 5);
	CHECK(sb->reads == b0 + 5);
}

// a session over a 64 KiB arena: after the output buffers the remaining
// arena is ~44 KiB, so the pool carve is ~5.5 KiB and two ~3.3 KiB fronts
// cannot both fit — the second insert flushes the first, every query
// re-probes, and answers stay correct with no oom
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
	// startup 2 + one probe per query (the flush evicted the other front)
	CHECK(sa->reads == a0 + 4);
	CHECK(sb->reads == b0 + 4);
}

// segment_load over a carved pool, called directly: a cache-hit probe
// reads nothing and reports recs.s == NULL; a records reload reads whole
// and never inserts; a full pool flushes on insert; a damaged reload
// evicts and every later probe re-reads (a failed reload evicts too);
// a front larger than the pool is never cached and never flushes
static void
test_segment_load(Arena scratch)
{
	Arena gen = scratch;
	Arena *a = &gen;
	Os os = {0};
	Str seg_dir = S("/p/.dexter/seg");
	Str path_a = segment_path(a, seg_dir, S("a.c"));
	Str path_b = segment_path(a, seg_dir, S("b.c"));
	Parsed pa = {0};
	*bag_push(&pa.names, a) = S("bar");
	*bag_push(&pa.names, a) = S("foo");
	*bag_push(&pa.recs, a) = (Rec){ 1, 0, 30, 2, 2, 0 };
	*bag_push(&pa.recs, a) = (Rec){ 0, -1, 10, 1, 1, 0 };
	*bag_push(&pa.recs, a) = (Rec){ 1, 1, 5, 3, 2, 0 };
	SegMeta ma = {0};
	ma.path = S("src/main.c");
	ma.src_size = 123;
	ma.mtime_ns = 456;
	ma.src_hash = str_hash(S("src"));
	ma.path_hash = str_hash(ma.path);
	Parsed pb = {0};
	*bag_push(&pb.names, a) = S("zap");
	*bag_push(&pb.recs, a) = (Rec){ 0, -1, 1, 1, 1, 0 };
	SegMeta mb = {0};
	mb.path = S("src/other.c");
	mb.src_size = 9;
	mb.mtime_ns = 8;
	mb.src_hash = str_hash(S("x"));
	mb.path_hash = str_hash(mb.path);
	Arena wr = *a;
	CHECK(err_ok(segment_write(&os, FAKE_SEG_FD, pa, ma, wr)));
	Str bytes_a = str_dup(a, (Str){ os.seg, os.seg_len });
	fake_add(&os, path_a, bytes_a, OS_FILE);
	wr = *a;
	os.seg_len = 0; // fresh staged bytes (segment_write does not truncate)
	CHECK(err_ok(segment_write(&os, FAKE_SEG_FD, pb, mb, wr)));
	Str bytes_b = str_dup(a, (Str){ os.seg, os.seg_len });
	fake_add(&os, path_b, bytes_b, OS_FILE);
	// c: a front larger than the 512-byte pool below (60 long unique names)
	Str path_c = segment_path(a, seg_dir, S("c.c"));
	Parsed pc = {0};
	u8 *nb = arena_array(a, u8, 60 * 20);
	for (Size i = 0; i < 60; ++i) {
		u8 *nm = nb + i * 20;
		nm[0] = 'n';
		nm[1] = 'a';
		nm[2] = 'm';
		nm[3] = 'e';
		Size v = i;
		for (Size d = 12; d > 0; --d) {
			nm[4 + d - 1] = (u8)('0' + (v % 10));
			v /= 10;
		}
		*bag_push(&pc.names, a) = (Str){ nm, 16 };
	}
	*bag_push(&pc.recs, a) = (Rec){ 0, -1, 1, 1, 1, 0 };
	SegMeta mc = {0};
	mc.path = S("src/big.c");
	mc.src_size = 9;
	mc.mtime_ns = 8;
	mc.src_hash = str_hash(S("x"));
	mc.path_hash = str_hash(mc.path);
	wr = *a;
	os.seg_len = 0;
	CHECK(err_ok(segment_write(&os, FAKE_SEG_FD, pc, mc, wr)));
	Str bytes_c = str_dup(a, (Str){ os.seg, os.seg_len });
	fake_add(&os, path_c, bytes_c, OS_FILE);
	FakeEnt *ea = fake_find(&os, path_a);
	FakeEnt *eb = fake_find(&os, path_b);
	FakeEnt *ec = fake_find(&os, path_c);
	CHECK(ea != NULL && eb != NULL && ec != NULL);
	SegHead ha = segment_head(bytes_a);
	CHECK(ha.ok);
	Str front_a = str_grab(bytes_a, ha.front_len, STR_HEAD);

	// a 512-byte pool holds one ~290-byte entry (front + name + entry)
	u8 *pm = arena_array(a, u8, 512);
	SegsStore store = {0};
	store.pool = arena_create(pm, 512);
	store.rewind = store.pool;
	Arena rd = *a;
	SegLoad l = segment_load(&store, &os, &rd, path_a, 0x0);
	CHECK(l.ok && l.recs.s != NULL && ea->reads == 1); // miss: read + cached
	CHECK(str_eq(l.front, front_a) && str_eq(l.head.path, S("src/main.c")));
	u8 *pool_after_a = store.pool.beg;
	l = segment_load(&store, &os, &rd, path_a, 0x0);
	CHECK(l.ok && l.recs.s == NULL && ea->reads == 1); // hit: no read
	CHECK(str_eq(l.front, front_a) && str_eq(l.head.path, S("src/main.c")));
	l = segment_load(&store, &os, &rd, path_a, SEGS_WANT_RECS);
	CHECK(l.ok && l.recs.s != NULL && l.recs.len == 48 && ea->reads == 2);
	CHECK(store.pool.beg == pool_after_a); // a reload never inserts
	l = segment_load(&store, &os, &rd, path_b, 0x0);
	CHECK(l.ok && eb->reads == 1); // inserting b flushed a
	CHECK(str_eq(l.head.path, S("src/other.c")));
	l = segment_load(&store, &os, &rd, path_a, 0x0);
	CHECK(l.ok && ea->reads == 3); // a is a miss again (and flushes b)
	l = segment_load(&store, &os, &rd, path_c, 0x0);
	CHECK(l.ok && l.recs.s != NULL && ec->reads == 1); // oversized: read, not cached
	CHECK(str_eq(l.head.path, S("src/big.c")));
	CHECK(l.head.front_len > 512); // the premise: c's front alone busts the pool
	l = segment_load(&store, &os, &rd, path_a, 0x0);
	CHECK(l.ok && l.recs.s == NULL && ea->reads == 3); // ...and it never flushed a
	{ u8 bad = 'X'; buf_put(ea->text.s, &bad, 1); } // damage the segment under the cached front
	l = segment_load(&store, &os, &rd, path_a, 0x0);
	CHECK(l.ok && l.recs.s == NULL && ea->reads == 3); // cached fronts are not revalidated per query
	l = segment_load(&store, &os, &rd, path_a, SEGS_WANT_RECS);
	CHECK(!l.ok && ea->reads == 4); // the damaged reload evicts
	l = segment_load(&store, &os, &rd, path_a, 0x0);
	CHECK(!l.ok && ea->reads == 5); // re-read, never re-cached
	l = segment_load(&store, &os, &rd, path_a, 0x0);
	CHECK(!l.ok && ea->reads == 6);

	// a front larger than the pool is never cached and never flushes
	u8 *pm64 = arena_array(a, u8, 64);
	SegsStore tiny = {0};
	tiny.pool = arena_create(pm64, 64);
	tiny.rewind = tiny.pool;
	l = segment_load(&tiny, &os, &rd, path_b, 0x0);
	CHECK(l.ok && l.recs.s != NULL && eb->reads == 2);
	CHECK(str_eq(l.head.path, S("src/other.c")));
	l = segment_load(&tiny, &os, &rd, path_b, 0x0);
	CHECK(l.ok && l.recs.s != NULL && eb->reads == 3);
	CHECK(tiny.ents == NULL);
	// a front over three-quarters of the pool is likewise never cached:
	// b's 99-byte front busts a 128-byte pool's limit, leaving the
	// reserved quarter for the entry and name it would need
	u8 *pm128 = arena_array(a, u8, 128);
	SegsStore small = {0};
	small.pool = arena_create(pm128, 128);
	small.rewind = small.pool;
	l = segment_load(&small, &os, &rd, path_b, 0x0);
	CHECK(l.ok && eb->reads == 4);
	l = segment_load(&small, &os, &rd, path_b, 0x0);
	CHECK(l.ok && eb->reads == 5);
	CHECK(small.ents == NULL);
	// a failed reload evicts like a damaged one: the next probe re-reads
	// instead of serving the stale front, and caches again once it reads
	l = segment_load(&store, &os, &rd, path_b, 0x0);
	CHECK(l.ok && eb->reads == 6); // miss: read + cached (flushes a)
	CHECK(str_eq(l.head.path, S("src/other.c")));
	eb->fail_read = true;
	l = segment_load(&store, &os, &rd, path_b, SEGS_WANT_RECS);
	CHECK(!l.ok && eb->reads == 7); // the failed reload evicts
	l = segment_load(&store, &os, &rd, path_b, 0x0);
	CHECK(!l.ok && eb->reads == 8); // re-read, not the stale front
	eb->fail_read = false;
	l = segment_load(&store, &os, &rd, path_b, 0x0);
	CHECK(l.ok && l.recs.s != NULL && eb->reads == 9); // miss again: read + cached
	CHECK(str_eq(l.head.path, S("src/other.c")));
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
	RUN_TEST("str", test_str(&a));
	a = fresh_arena();
	RUN_TEST("vec", test_vec(&a));
	a = fresh_arena();
	RUN_TEST("out", test_out(&a));
	a = fresh_arena();
	RUN_TEST("pct", test_pct(&a));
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
	RUN_TEST("segment_load", test_segment_load(a));
	a = fresh_arena();
	RUN_TEST("usage", test_usage(&a));
	a = fresh_arena();
	RUN_TEST("help-version", test_help_version(a));
	a = fresh_arena();
	RUN_TEST("cli_errors", test_cli_errors(a));
	a = fresh_arena();
	RUN_TEST("hash_hex", test_hash_hex());
	a = fresh_arena();
	RUN_TEST("str_more", test_str_more(&a));
	a = fresh_arena();
	RUN_TEST("path", test_path(&a));
	a = fresh_arena();
	RUN_TEST("sort", test_sort(&a));
	a = fresh_arena();
	RUN_TEST("segment", test_segment(&a));
	a = fresh_arena();
	RUN_TEST("parse_c", test_parse_c(&a));
	a = fresh_arena();
	RUN_TEST("read_source_file", test_read_source_file(a));
	a = fresh_arena();
	RUN_TEST("parallel", test_parallel());
	return test_result("test");
}
