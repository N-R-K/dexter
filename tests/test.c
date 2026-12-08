// core over the fake platform: no syscalls, just what the core asks for

#include "../src/dexter.c"

// The fake platform: os_write captures what the core prints (fd 2 is the only
// stream the core has), and every other primitive is a stub until a core path
// calls it.
enum { FAKE_CAP = 1 << 13 };

struct Os {
	u8   capture[FAKE_CAP];
	Size captured;
	bool fail_write;
};

_Noreturn static void
oom(void)
{
	ASSERT(false); // a case that runs out of its arena has a bug, not a failure
}

static OsErr
os_write(Os *os, iptr fd, u8 *buf, Size len)
{
	if (fd != 2 || os->fail_write) {
		return (OsErr){ .err = S("fake: write failed") };
	}
	if (len > FAKE_CAP - os->captured) {
		return (OsErr){ .err = S("fake: capture full") };
	}
	for (Size i = 0; i < len; ++i) {
		os->capture[os->captured + i] = buf[i];
	}
	os->captured += len;
	return (OsErr){ .ok = true };
}

static OsFile
os_read_file(Os *os, Arena *a, Str path)
{
	(void)os; (void)a; (void)path;
	return (OsFile){ .err = S("fake: not implemented") };
}

static OsListing
os_listing(Os *os, Arena *a, Str path)
{
	(void)os; (void)a; (void)path;
	return (OsListing){ .err = S("fake: not implemented") };
}

static OsStat
os_stat(Os *os, Arena scratch, Str path)
{
	(void)os; (void)scratch; (void)path;
	return (OsStat){ .err = S("fake: not implemented") };
}

static OsFd
os_create(Os *os, Arena scratch, Str path)
{
	(void)os; (void)scratch; (void)path;
	return (OsFd){ .err = S("fake: not implemented") };
}

static OsErr
os_close(Os *os, iptr fd)
{
	(void)os; (void)fd;
	return (OsErr){ .err = S("fake: not implemented") };
}

static OsErr
os_rename(Os *os, Arena scratch, Str from, Str to)
{
	(void)os; (void)scratch; (void)from; (void)to;
	return (OsErr){ .err = S("fake: not implemented") };
}

static OsErr
os_unlink(Os *os, Arena scratch, Str path)
{
	(void)os; (void)scratch; (void)path;
	return (OsErr){ .err = S("fake: not implemented") };
}

static OsErr
os_mkdir(Os *os, Arena scratch, Str path)
{
	(void)os; (void)scratch; (void)path;
	return (OsErr){ .err = S("fake: not implemented") };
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
	(void)arena_array(&cp, u8, 8);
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
	CHECK(v.cap >= 100);
	for (Size i = 0; i < v.len; ++i) {
		CHECK_ROW("vec", i, v.data[i] == CAST(i32, i));
	}

	// an interleaved allocation keeps the backing block off the front, so
	// growth has to copy the elements
	Arena c = *a;
	I32Vec w = {0};
	for (Size i = 0; i < 20; ++i) {
		*vec_push(&w, &c) = CAST(i32, i);
		(void)arena_array(&c, u8, 1);
	}
	CHECK(w.len == 20);
	CHECK(w.cap > 20);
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
	CHECK(os.capture[4] == 'e');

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
test_usage(Arena *a)
{
	Os os = {0};
	AppCtx ctx = {0};
	ctx.mem = *a;
	ctx.ncpu = 1;
	CHECK(dexter_run(&os, &ctx) == 2);
	check_str(str_from_span(os.capture, os.capture + os.captured), S(
		"usage: dexter <command> [options]\n"
		"\n"
		"commands:\n"
		"  sync    [--root DIR]   reindex the sources under DIR\n"
		"  def     NAME           jump to the definition of NAME\n"
		"  refs    NAME           list every occurrence of NAME\n"
		"  callers NAME           list every caller of NAME\n"
		"\n"
		"no command is implemented yet\n"));
}

int
main(void)
{
	Arena a = fresh_arena();
	test_str(&a);
	a = fresh_arena();
	test_vec(&a);
	a = fresh_arena();
	test_out(&a);
	a = fresh_arena();
	test_usage(&a);
	return test_result("test");
}
