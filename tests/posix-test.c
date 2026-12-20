// the real POSIX seam, everything inside one temporary directory

#define main dexter_main
#include "../src/main_posix.c"
#undef main

#include "harness.c"
#include <poll.h>
#include <sched.h>
#include <time.h>

enum { ROOT_MAX = 256 };
static char root[ROOT_MAX];

// a small arena of its own, so a file bigger than it can be offered without
// the process running out of memory first
static u8 small_mem[4096];

// a path under root, arena-owned so a case can hold several at once
static Str
under(Arena *a, const char *name)
{
	Str base = str_cat(a, str_from_cstr(root), S("/"));
	return str_cat(a, base, str_from_cstr(name));
}

// the one NUL terminated copy for the libc calls that have no seam primitive
static char *
cstr(Str p)
{
	static char buf[ROOT_MAX + 32];
	buf_put_cstr(buf, SIZEOF(buf), p);
	return buf;
}

// send stdout and stderr to two files while a command runs, so a case can check
// each one; silence on success means expected messages have to be captured too
static int saved_out, saved_err;

static void
capture2(Str out_path, Str err_path)
{
	int fd1 = open(cstr(out_path), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	ASSERT(fd1 >= 0);
	int fd2 = open(cstr(err_path), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	ASSERT(fd2 >= 0);
	saved_out = dup(1);
	saved_err = dup(2);
	ASSERT(saved_out >= 0 && saved_err >= 0);
	ASSERT(dup2(fd1, 1) >= 0);
	ASSERT(dup2(fd2, 2) >= 0);
	close(fd1);
	close(fd2);
}

static void
capture_end(void)
{
	fflush(stdout);
	fflush(stderr);
	ASSERT(dup2(saved_out, 1) >= 0);
	ASSERT(dup2(saved_err, 2) >= 0);
	close(saved_out);
	close(saved_err);
}

static char cap_out[ROOT_MAX + 32];
static char cap_err[ROOT_MAX + 32];
static u8 cmd_mem[TEST_ARENA_SIZE];

static int
run_cmd_mem(Os *os, Str cwd, Str *args, Size nargs, u8 *mem, Size memlen, i32 ncpu, Str nthreads)
{
	Arena s = arena_create(mem, memlen);
	AppCtx ctx = {0};
	ctx.mem = s;
	ctx.cwd = str_dup(&ctx.mem, cwd);
	ctx.ncpu = ncpu;
	ctx.env.DEXTER_NTHREADS = nthreads; // (Str){0} reads as unset (sync.c checks .s)
	ctx.args = args;
	ctx.nargs = nargs;
	capture2(str_from_cstr(cap_out), str_from_cstr(cap_err));
	int status = dexter_run(os, &ctx);
	capture_end();
	return status;
}

// run a command from `cwd`, capturing both streams into the shared capture files
static int
run_cmd(Os *os, Str cwd, Str *args, Size nargs)
{
	return run_cmd_mem(os, cwd, args, nargs, cmd_mem, SIZEOF(cmd_mem), 1, (Str){0});
}

static Size
line_count(Str s)
{
	Size n = 0;
	for (Size i = 0; i < s.len; ++i) {
		n += s.s[i] == '\n';
	}
	return n;
}

static u8 cap_buf[1 << 16];

static Str
capture(char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	CHECK(fd >= 0); // a missing capture file is a harness failure, not empty output
	if (fd < 0) {
		return (Str){0};
	}
	Size len = 0;
	for (;;) {
		ssize_t n = read(fd, cap_buf + len, CAST(size_t, SIZEOF(cap_buf) - len));
		CHECK(n >= 0);
		if (n <= 0) {
			break;
		}
		len += CAST(Size, n);
	}
	close(fd);
	return (Str){ cap_buf, len };
}

// how often `text` occurs in the captured stream, so a hit set can be pinned
// tuple by tuple: each expected tuple exactly once, and the line count
// already checked, leaves no room for a duplicated or substituted hit
static Size
capture_count(char *path, Str text)
{
	Str cap = capture(path);
	Size n = 0, at = 0;
	while (at < cap.len) {
		Str rest = { cap.s + at, cap.len - at };
		Size i = str_index_str(rest, text, 0x0);
		if (i < 0) {
			break;
		}
		++n;
		at += i + text.len;
	}
	return n;
}

static bool
capture_once(char *path, Str text)
{
	return capture_count(path, text) == 1;
}

// stamp a file with a fixed ancient mtime, so "not rewritten" asserts compare
// against a sentinel no rewrite landing in the same tick could fake
#define SENTINEL_NS 1000000000000000000LL

static void
stamp_sentinel(Str path)
{
	struct timespec ts[2] = { { 1000000000, 0 }, { 1000000000, 0 } };
	CHECK(utimensat(AT_FDCWD, cstr(path), ts, 0) == 0); // else the sentinel compare fails located
}

static void
watch_deadline(struct timespec *dl)
{
	CHECK(clock_gettime(CLOCK_MONOTONIC, dl) == 0);
	dl->tv_sec += 10;
}

static bool
past_deadline(struct timespec *dl)
{
	struct timespec now;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
	return now.tv_sec > dl->tv_sec
		|| (now.tv_sec == dl->tv_sec && now.tv_nsec > dl->tv_nsec);
}

static bool
capture_empty(char *path)
{
	return capture(path).len == 0;
}

static bool
capture_has(char *path, Str text)
{
	return str_index_str(capture(path), text, 0x0) >= 0;
}

static bool
capture_is(char *path, Str text)
{
	return str_eq(capture(path), text);
}

static Size
capture_lines(char *path)
{
	return line_count(capture(path));
}

static void
put(Str path, Str text)
{
	int fd = open(cstr(path), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	ASSERT(fd >= 0);
	ASSERT(write(fd, text.s, CAST(size_t, text.len)) == text.len);
	close(fd);
}

static void
make_dir(Str path)
{
	ASSERT(mkdir(cstr(path), 0700) == 0);
}

static void
make_symlink(Str target, Str path)
{
	char target_buf[ROOT_MAX + 32];
	buf_put_cstr(target_buf, SIZEOF(target_buf), target); // distinct from cstr's buffer
	ASSERT(symlink(target_buf, cstr(path)) == 0);
}

static int
run_init(Os *os, Str cwd, Str init_root)
{
	if (init_root.s == NULL) {
		Str args[] = { S("init") };
		return run_cmd(os, cwd, args, ARRLEN(args));
	}
	Str args[] = { S("init"), init_root };
	return run_cmd(os, cwd, args, ARRLEN(args));
}

// a large untouched BSS arena: enough for the 128 MiB worker-slice floor to
// admit two workers whatever ncpu asks for
static u8 big_mem[384 << 20];

static int
run_cmd_big(Os *os, Str cwd, Str *args, Size nargs, i32 ncpu, Str nthreads)
{
	return run_cmd_mem(os, cwd, args, nargs, big_mem, SIZEOF(big_mem), ncpu, nthreads);
}

static int
run_init_big(Os *os, Str cwd, i32 ncpu, Str nthreads)
{
	Str args[] = { S("init") };
	return run_cmd_big(os, cwd, args, ARRLEN(args), ncpu, nthreads);
}

static Size
test_segment_count(Os *os, Str index, Arena scratch)
{
	Str seg_dir = path_join(&scratch, index, S("seg"));
	OsListing ls = os_listing(os, &scratch, seg_dir);
	CHECK(err_ok(ls.err)); // an unlistable seg dir is a failure, never a zero count
	if (!err_ok(ls.err)) {
		return (Size)-1;
	}
	Size n = 0;
	for (Size i = 0; i < ls.len; ++i) {
		n += str_match(ls.data[i].name, S(".seg"), STR_TAIL);
	}
	return n;
}

static Str
test_segment_for(Os *os, Arena *a, Str index, Str rel)
{
	Arena scratch = *a;
	Str seg_dir = path_join(&scratch, index, S("seg"));
	OsListing ls = os_listing(os, &scratch, seg_dir);
	if (!err_ok(ls.err)) {
		return (Str){0};
	}
	for (Size i = 0; i < ls.len; ++i) {
		Arena tmp = scratch;
		if (!str_match(ls.data[i].name, S(".seg"), STR_TAIL)) {
			continue;
		}
		Str path = path_join(&tmp, seg_dir, ls.data[i].name);
		OsFile seg = os_read_file(os, &tmp, path);
		SegHead h = segment_head(seg.text);
		if (err_ok(seg.err) && h.ok && str_eq(h.path, rel)) {
			return str_dup(a, path);
		}
	}
	return (Str){0};
}

static u8 git_mem[TEST_ARENA_SIZE];

static bool
git(Os *os, Str dir, Str *rest, Size nrest)
{
	Arena a = arena_create(git_mem, SIZEOF(git_mem));
	Str argv[8] = { S("git"), S("-C"), dir };
	ASSERT(nrest + 3 <= ARRLEN(argv));
	for (Size i = 0; i < nrest; ++i) {
		argv[i + 3] = rest[i];
	}
	OsSpawn sp = os_spawn(os, &a, argv, nrest + 3);
	return err_ok(sp.err) && sp.status == 0;
}

// --at resolves a cursor on a use to that name's definition in the enclosing
// scope: a local shadows the global only inside its function, a global's refs
// stay name-wide, and a cursor that is not on the name falls back to today
static void
test_scope(Os *os)
{
	Arena perm = fresh_arena();
	Str proj = under(&perm, "scope/proj");
	Str file = under(&perm, "scope/proj/scope.c");
	make_dir(under(&perm, "scope"));
	make_dir(proj);
	put(file, S("int shared;\n"                    // 1
		"int f(void)\n"                            // 2
		"{\n"                                      // 3
		"\tint shared = 1;\n"                      // 4, shared at col 6
		"\treturn shared;\n"                       // 5, shared at col 9
		"}\n"                                      // 6
		"int g(void)\n"                            // 7
		"{\n"                                      // 8
		"\tint shared = 2;\n"                      // 9
		"\treturn shared;\n"                       // 10
		"}\n"                                      // 11
		"int use_global(void)\n"                   // 12, name at col 5
		"{\n"                                      // 13
		"\treturn shared;\n"                       // 14, shared at col 9
		"}\n"                                      // 15
		"int target(void) { return 0; }\n"         // 16
		"int caller(void)\n"                       // 17
		"{\n"                                      // 18
		"\treturn target();\n"                     // 19, target at col 9
		"}\n"                                      // 20
		"struct S { int x; };\n"                   // 21, field x at col 16
		"int f2(struct S *p) { int x = 1; return p->x; }\n"));// 22, ->x at col 44
	CHECK(run_init(os, proj, (Str){0}) == 0);

	// on the local use in f: only f's definition, and only f's occurrences
	Str def_local[] = { S("def"), S("--path"), file, S("--at"), S("5:9"), S("shared") };
	CHECK(run_cmd(os, proj, def_local, ARRLEN(def_local)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	CHECK(!capture_has(cap_out, S("scope.c:1:")));
	CHECK(!capture_has(cap_out, S("scope.c:9:")));
	CHECK(capture_empty(cap_err));
	Str refs_local[] = { S("refs"), S("--path"), file, S("--at"), S("5:9"), S("shared") };
	CHECK(run_cmd(os, proj, refs_local, ARRLEN(refs_local)) == 0);
	CHECK(capture_lines(cap_out) == 2);
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	CHECK(capture_once(cap_out, S("scope.c:5:9:")));
	CHECK(!capture_has(cap_out, S("scope.c:10:")));

	// on the global's use: only the global definition, but every occurrence
	Str def_global[] = { S("def"), S("--path"), file, S("--at"), S("14:9"), S("shared") };
	CHECK(run_cmd(os, proj, def_global, ARRLEN(def_global)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("scope.c:1:5:")));
	Str refs_global[] = { S("refs"), S("--path"), file, S("--at"), S("14:9"), S("shared") };
	CHECK(run_cmd(os, proj, refs_global, ARRLEN(refs_global)) == 0);
	CHECK(capture_lines(cap_out) == 6);
	// every occurrence of shared, hand-listed from the fixture above
	CHECK(capture_once(cap_out, S("scope.c:1:5:")));
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	CHECK(capture_once(cap_out, S("scope.c:5:9:")));
	CHECK(capture_once(cap_out, S("scope.c:9:6:")));
	CHECK(capture_once(cap_out, S("scope.c:10:9:")));
	CHECK(capture_once(cap_out, S("scope.c:14:9:")));

	// on a call inside another function: the file-scope definition
	Str def_target[] = { S("def"), S("--path"), file, S("--at"), S("19:9"), S("target") };
	CHECK(run_cmd(os, proj, def_target, ARRLEN(def_target)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("scope.c:16:5:")));

	// no --at, a cursor off the name, and a cursor on a different name all
	// keep today's name-wide answer: the three definitions of shared
	Str def_plain[] = { S("def"), S("--path"), file, S("shared") };
	CHECK(run_cmd(os, proj, def_plain, ARRLEN(def_plain)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("scope.c:1:5:")));
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	CHECK(capture_once(cap_out, S("scope.c:9:6:")));
	Str def_off[] = { S("def"), S("--path"), file, S("--at"), S("5:2"), S("shared") };
	CHECK(run_cmd(os, proj, def_off, ARRLEN(def_off)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("scope.c:1:5:")));
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	CHECK(capture_once(cap_out, S("scope.c:9:6:")));
	Str def_mismatch[] = { S("def"), S("--path"), file, S("--at"), S("12:5"), S("shared") };
	CHECK(run_cmd(os, proj, def_mismatch, ARRLEN(def_mismatch)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("scope.c:1:5:")));
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	CHECK(capture_once(cap_out, S("scope.c:9:6:")));

	// a field use beside a same-named local stays name-wide: both the field
	// definition and the local are answers, never the local alone
	Str def_field[] = { S("def"), S("--path"), file, S("--at"), S("22:44"), S("x") };
	CHECK(run_cmd(os, proj, def_field, ARRLEN(def_field)) == 0);
	CHECK(capture_lines(cap_out) == 2);
	CHECK(capture_once(cap_out, S("scope.c:21:16:"))); // the field definition
	CHECK(capture_once(cap_out, S("scope.c:22:27:"))); // the same-named local
	Str refs_field[] = { S("refs"), S("--path"), file, S("--at"), S("22:44"), S("x") };
	CHECK(run_cmd(os, proj, refs_field, ARRLEN(refs_field)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("scope.c:21:16:")));
	CHECK(capture_once(cap_out, S("scope.c:22:27:")));
	CHECK(capture_once(cap_out, S("scope.c:22:44:"))); // the field use itself

	// the = form parses, and --at with no --path has no buffer to resolve
	// against, so it is the plain name-wide answer
	Str def_eq[] = { S("def"), S("--path"), file, S("--at=5:9"), S("shared") };
	CHECK(run_cmd(os, proj, def_eq, ARRLEN(def_eq)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	Str def_nopath[] = { S("def"), S("--at"), S("5:9"), S("shared") };
	CHECK(run_cmd(os, proj, def_nopath, ARRLEN(def_nopath)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("scope.c:1:5:")));
	CHECK(capture_once(cap_out, S("scope.c:4:6:")));
	CHECK(capture_once(cap_out, S("scope.c:9:6:")));

	// --at is a def/refs/assign option only, and only well-formed
	Str callers_at[] = { S("callers"), S("--path"), file, S("--at"), S("5:9"), S("shared") };
	CHECK(run_cmd(os, proj, callers_at, ARRLEN(callers_at)) == 2);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("dexter: option `--at`: unknown flag\n")));
	Str bad_at[] = { S("def"), S("--path"), file, S("--at"), S("0:1"), S("shared") };
	CHECK(run_cmd(os, proj, bad_at, ARRLEN(bad_at)) == 2);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("dexter: option `--at`: invalid LINE:COL\n")));
	Str bad_at2[] = { S("refs"), S("--path"), file, S("--at"), S("1:2:3"), S("shared") };
	CHECK(run_cmd(os, proj, bad_at2, ARRLEN(bad_at2)) == 2);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("dexter: option `--at`: invalid LINE:COL\n")));

	// --help and --version go to stdout with exit 0, on their own and after a
	// subcommand; a bare invocation is a usage error on stderr
	Str help_args[] = { S("--help") };
	CHECK(run_cmd(os, proj, help_args, ARRLEN(help_args)) == 0);
	CHECK(capture_has(cap_out, S("usage: dexter")));
	CHECK(capture_empty(cap_err));
	Str ver_args[] = { S("-v") };
	CHECK(run_cmd(os, proj, ver_args, ARRLEN(ver_args)) == 0);
	CHECK(capture_has(cap_out, S("dexter v")));
	CHECK(capture_empty(cap_err));
	Str help_after[] = { S("def"), S("--help") };
	CHECK(run_cmd(os, proj, help_after, ARRLEN(help_after)) == 0);
	CHECK(capture_has(cap_out, S("usage: dexter")));
	CHECK(capture_empty(cap_err));
	Str no_args[] = { S("unused") }; // nargs 0: the array is never read
	CHECK(run_cmd(os, proj, no_args, 0) == 2);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("usage: dexter")));
	Str bogus[] = { S("--bogus") };
	CHECK(run_cmd(os, proj, bogus, ARRLEN(bogus)) == 2);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("dexter: option `--bogus`: unknown flag\n")));

	// two files with a same-named function holding a same-named local: the
	// cursor's own file wins, the other file's local is not an answer
	Str proj2 = under(&perm, "scope2/proj");
	Str a2 = under(&perm, "scope2/proj/a.c");
	Str b2 = under(&perm, "scope2/proj/b.c");
	make_dir(under(&perm, "scope2"));
	make_dir(proj2);
	put(a2, S("int shared;\nint f(void) { int shared = 1; return shared; }\n"));
	put(b2, S("int f(void) { int shared = 2; return shared; }\n"));
	CHECK(run_init(os, proj2, (Str){0}) == 0);
	Str def_a[] = { S("def"), S("--path"), a2, S("--at"), S("2:38"), S("shared") };
	CHECK(run_cmd(os, proj2, def_a, ARRLEN(def_a)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("a.c:2:19:")) && !capture_has(cap_out, S("b.c:")));
	CHECK(!capture_has(cap_out, S("a.c:1:")));
	Str refs_a[] = { S("refs"), S("--path"), a2, S("--at"), S("2:38"), S("shared") };
	CHECK(run_cmd(os, proj2, refs_a, ARRLEN(refs_a)) == 0);
	CHECK(capture_lines(cap_out) == 2);
	CHECK(capture_once(cap_out, S("a.c:2:19:")));
	CHECK(capture_once(cap_out, S("a.c:2:38:")));
	CHECK(!capture_has(cap_out, S("b.c:")));
}

// assign lists only the writes to the named object or field: plain,
// compound and ++/-- writes count, initializers do not, and a dereference
// or subscript write is a use of its base, never an assignment to it
static void
test_assign(Os *os)
{
	Arena perm = fresh_arena();
	Str proj = under(&perm, "assign/proj");
	Str file = under(&perm, "assign/proj/assign.c");
	make_dir(under(&perm, "assign"));
	make_dir(proj);
	put(file, S("int gx;\n"                          // 1
		"struct S { int x; };\n"                     // 2, field x at col 16
		"int f(void)\n"                              // 3
		"{\n"                                        // 4
		"\tint x = 5;\n"                             // 5, x at col 6 (initializer)
		"\tx = 1;\n"                                 // 6, x at col 2
		"\tx += 2;\n"                                // 7, x at col 2
		"\tx++;\n"                                   // 8, x at col 2
		"\tint a[2] = {0};\n"                        // 9
		"\ta[0] = 3;\n"                              // 10, a at col 2 (a use)
		"\tint *p = &x;\n"                           // 11, p at col 7
		"\t*p = 9;\n"                                // 12, p at col 3 (a use)
		"\tstruct S s;\n"                            // 13
		"\ts.x = 3;\n"                               // 14, field x at col 4
		"\ts.x += 4;\n"                              // 15, field x at col 4
		"\ts.x++;\n"                                 // 16, field x at col 4
		"\tgx = 7;\n"                                // 17, gx at col 2
		"\tgx++;\n"                                  // 18, gx at col 2
		"\t*p = gx;\n"                               // 19, p at col 3 (a use), gx at col 7 (a use)
		"\treturn x + gx;\n"                         // 20
		"}\n"                                        // 21
		"int g(void)\n"                              // 22
		"{\n"                                        // 23
		"\tint x = 0;\n"                             // 24, x at col 6 (initializer)
		"\tx = 2;\n"                                 // 25, x at col 2
		"\t++x;\n"                                   // 26, x at col 4
		"\tgx = 3;\n"                                // 27, gx at col 2
		"\treturn x;\n"                              // 28
		"}\n"));// 29
	CHECK(run_init(os, proj, (Str){0}) == 0);

	// every write named x, hand-listed: f's local, f's field writes, g's local
	Str assign_x[] = { S("assign"), S("x") };
	CHECK(run_cmd(os, proj, assign_x, ARRLEN(assign_x)) == 0);
	CHECK(capture_lines(cap_out) == 8);
	CHECK(capture_once(cap_out, S("assign.c:6:2:")));
	CHECK(capture_once(cap_out, S("assign.c:7:2:")));
	CHECK(capture_once(cap_out, S("assign.c:8:2:")));
	CHECK(capture_once(cap_out, S("assign.c:14:4:")));
	CHECK(capture_once(cap_out, S("assign.c:15:4:")));
	CHECK(capture_once(cap_out, S("assign.c:16:4:")));
	CHECK(capture_once(cap_out, S("assign.c:25:2:")));
	CHECK(capture_once(cap_out, S("assign.c:26:4:")));
	CHECK(capture_empty(cap_err));

	Str assign_gx[] = { S("assign"), S("gx") };
	CHECK(run_cmd(os, proj, assign_gx, ARRLEN(assign_gx)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("assign.c:17:2:")));
	CHECK(capture_once(cap_out, S("assign.c:18:2:")));
	CHECK(capture_once(cap_out, S("assign.c:27:2:")));

	// the dereference writes are uses of p, so p has no assignments while
	// refs still lists every occurrence, the writes included
	Str assign_p[] = { S("assign"), S("p") };
	CHECK(run_cmd(os, proj, assign_p, ARRLEN(assign_p)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(capture_empty(cap_err));
	Str refs_p[] = { S("refs"), S("p") };
	CHECK(run_cmd(os, proj, refs_p, ARRLEN(refs_p)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("assign.c:11:7:")));
	CHECK(capture_once(cap_out, S("assign.c:12:3:")));
	CHECK(capture_once(cap_out, S("assign.c:19:3:")));

	// a subscript write and a field's base are uses, never assignments
	Str assign_a[] = { S("assign"), S("a") };
	CHECK(run_cmd(os, proj, assign_a, ARRLEN(assign_a)) == 0);
	CHECK(capture_empty(cap_out));
	Str assign_s[] = { S("assign"), S("s") };
	CHECK(run_cmd(os, proj, assign_s, ARRLEN(assign_s)) == 0);
	CHECK(capture_empty(cap_out));

	// an empty answer exits 0 with no output anywhere
	Str assign_none[] = { S("assign"), S("nosuch") };
	CHECK(run_cmd(os, proj, assign_none, ARRLEN(assign_none)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(capture_empty(cap_err));

	// --at on a local's write narrows to that local's function, like refs:
	// f's writes only, g's same-named local excluded
	Str assign_local[] = { S("assign"), S("--path"), file, S("--at"), S("6:2"), S("x") };
	CHECK(run_cmd(os, proj, assign_local, ARRLEN(assign_local)) == 0);
	CHECK(capture_lines(cap_out) == 6);
	CHECK(capture_once(cap_out, S("assign.c:6:2:")));
	CHECK(capture_once(cap_out, S("assign.c:7:2:")));
	CHECK(capture_once(cap_out, S("assign.c:8:2:")));
	CHECK(capture_once(cap_out, S("assign.c:14:4:")));
	CHECK(capture_once(cap_out, S("assign.c:15:4:")));
	CHECK(capture_once(cap_out, S("assign.c:16:4:")));
	CHECK(!capture_has(cap_out, S("assign.c:25:")));
	CHECK(!capture_has(cap_out, S("assign.c:26:")));

	// --at on the other local narrows to its function alone
	Str assign_g[] = { S("assign"), S("--path"), file, S("--at"), S("25:2"), S("x") };
	CHECK(run_cmd(os, proj, assign_g, ARRLEN(assign_g)) == 0);
	CHECK(capture_lines(cap_out) == 2);
	CHECK(capture_once(cap_out, S("assign.c:25:2:")));
	CHECK(capture_once(cap_out, S("assign.c:26:4:")));
	CHECK(!capture_has(cap_out, S("assign.c:6:")));

	// --at on a global's write stays name-wide: every write to the global,
	// the one in g included, never narrowed to the cursor's function
	Str assign_global[] = { S("assign"), S("--path"), file, S("--at"), S("17:2"), S("gx") };
	CHECK(run_cmd(os, proj, assign_global, ARRLEN(assign_global)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("assign.c:17:2:")));
	CHECK(capture_once(cap_out, S("assign.c:18:2:")));
	CHECK(capture_once(cap_out, S("assign.c:27:2:")));

	// --at on a field write never resolves, so it stays name-wide too
	Str assign_field[] = { S("assign"), S("--path"), file, S("--at"), S("14:4"), S("x") };
	CHECK(run_cmd(os, proj, assign_field, ARRLEN(assign_field)) == 0);
	CHECK(capture_lines(cap_out) == 8);
	CHECK(capture_once(cap_out, S("assign.c:6:2:")));
	CHECK(capture_once(cap_out, S("assign.c:25:2:")));
	CHECK(capture_once(cap_out, S("assign.c:26:4:")));
}

// `def` with --path under the root orders hits by the path components they
// share with the buffer file, same tree first; the hit set is unchanged
static void
test_def_order(Os *os)
{
	Arena perm = fresh_arena();
	Str proj = under(&perm, "deforder/proj");
	Str a_c = under(&perm, "deforder/proj/src/a.c");
	Str impl = under(&perm, "deforder/proj/src/impl.c");
	Str sub_impl = under(&perm, "deforder/proj/src/sub/impl.c");
	Str sub_use = under(&perm, "deforder/proj/src/sub/use.c");
	Str fake = under(&perm, "deforder/proj/tests/fake.c");
	Str fakeuse = under(&perm, "deforder/proj/tests/fakeuse.c");
	make_dir(under(&perm, "deforder"));
	make_dir(proj);
	make_dir(under(&perm, "deforder/proj/src"));
	make_dir(under(&perm, "deforder/proj/src/sub"));
	make_dir(under(&perm, "deforder/proj/tests"));
	put(a_c, S("int f(void);\nint use_f(void)\n{\n\treturn f();\n}\n"));
	put(impl, S("int f(void) { return 1; }\n"));
	put(sub_impl, S("int f(void) { return 2; }\n"));
	put(sub_use, S("int use_f(void)\n{\n\treturn f();\n}\n"));
	put(fake, S("int f(void) { return 0; }\n"));
	put(fakeuse, S("int use_f(void)\n{\n\treturn f();\n}\n"));
	CHECK(run_init(os, proj, (Str){0}) == 0);

	{
		Str def_a[] = { S("def"), S("--path"), a_c, S("f") };
		CHECK(run_cmd(os, proj, def_a, ARRLEN(def_a)) == 0);
		CHECK(capture_lines(cap_out) == 3);
		Size p_impl = str_index_str(capture(cap_out), S("src/impl.c:1:5:"), 0x0);
		Size p_sub = str_index_str(capture(cap_out), S("src/sub/impl.c:1:5:"), 0x0);
		Size p_fake = str_index_str(capture(cap_out), S("tests/fake.c:1:5:"), 0x0);
		CHECK(p_impl >= 0 && p_fake >= 0 && p_impl < p_fake);
		CHECK(p_sub >= 0 && p_sub < p_fake);
	}
	{
		Str def_at[] = { S("def"), S("--path"), a_c, S("--at"), S("4:9"), S("f") };
		CHECK(run_cmd(os, proj, def_at, ARRLEN(def_at)) == 0);
		CHECK(capture_lines(cap_out) == 3);
		Size p_impl = str_index_str(capture(cap_out), S("src/impl.c:1:5:"), 0x0);
		Size p_fake = str_index_str(capture(cap_out), S("tests/fake.c:1:5:"), 0x0);
		CHECK(p_impl >= 0 && p_fake >= 0 && p_impl < p_fake);
	}
	{
		Str def_sub[] = { S("def"), S("--path"), sub_use, S("f") };
		CHECK(run_cmd(os, proj, def_sub, ARRLEN(def_sub)) == 0);
		CHECK(capture_lines(cap_out) == 3);
		Size p_impl = str_index_str(capture(cap_out), S("src/impl.c:1:5:"), 0x0);
		Size p_sub = str_index_str(capture(cap_out), S("src/sub/impl.c:1:5:"), 0x0);
		Size p_fake = str_index_str(capture(cap_out), S("tests/fake.c:1:5:"), 0x0);
		CHECK(p_sub >= 0 && p_impl >= 0 && p_sub < p_impl);
		CHECK(p_impl < p_fake);
	}
	{
		Str def_fake[] = { S("def"), S("--path"), fakeuse, S("f") };
		CHECK(run_cmd(os, proj, def_fake, ARRLEN(def_fake)) == 0);
		CHECK(capture_lines(cap_out) == 3);
		Size p_impl = str_index_str(capture(cap_out), S("src/impl.c:1:5:"), 0x0);
		Size p_fake = str_index_str(capture(cap_out), S("tests/fake.c:1:5:"), 0x0);
		CHECK(p_fake >= 0 && p_impl >= 0 && p_fake < p_impl);
	}
	{
		Str def_nopath[] = { S("def"), S("f") };
		CHECK(run_cmd(os, proj, def_nopath, ARRLEN(def_nopath)) == 0);
		CHECK(capture_lines(cap_out) == 3);
		CHECK(capture_once(cap_out, S("src/impl.c:1:5:")));
		CHECK(capture_once(cap_out, S("src/sub/impl.c:1:5:")));
		CHECK(capture_once(cap_out, S("tests/fake.c:1:5:")));
	}
	{
		Str refs_a[] = { S("refs"), S("--path"), a_c, S("f") };
		CHECK(run_cmd(os, proj, refs_a, ARRLEN(refs_a)) == 0);
		CHECK(capture_lines(cap_out) == 7);
		// hand-listed from the fixtures: decl, 3 defs, 3 calls
		CHECK(capture_once(cap_out, S("src/a.c:1:5:")));
		CHECK(capture_once(cap_out, S("src/impl.c:1:5:")));
		CHECK(capture_once(cap_out, S("src/sub/impl.c:1:5:")));
		CHECK(capture_once(cap_out, S("tests/fake.c:1:5:")));
		CHECK(capture_once(cap_out, S("src/a.c:4:9:")));
		CHECK(capture_once(cap_out, S("src/sub/use.c:3:9:")));
		CHECK(capture_once(cap_out, S("tests/fakeuse.c:3:9:")));
		Str refs_copy = str_dup(&perm, capture(cap_out));
		Str refs_plain[] = { S("refs"), S("f") };
		CHECK(run_cmd(os, proj, refs_plain, ARRLEN(refs_plain)) == 0);
		CHECK(capture_is(cap_out, refs_copy)); // --path never reorders refs
	}
	{
		// --path at the root directory itself names no buffer file: no
		// ordering, but the full hit set still answers
		Str def_dir[] = { S("def"), S("--path"), proj, S("f") };
		CHECK(run_cmd(os, proj, def_dir, ARRLEN(def_dir)) == 0);
		CHECK(capture_lines(cap_out) == 3);
		CHECK(capture_once(cap_out, S("src/impl.c:1:5:")));
		CHECK(capture_once(cap_out, S("src/sub/impl.c:1:5:")));
		CHECK(capture_once(cap_out, S("tests/fake.c:1:5:")));
	}
}

static void
test_init(Os *os)
{
	Arena a = fresh_arena();
	Str local = under(&a, "local");
	Str proj = under(&a, "local/proj");
	Str sub = under(&a, "local/proj/sub");
	Str elsewhere = under(&a, "local/elsewhere");
	Str relative = under(&a, "local/relative");
	Str other_file = under(&a, "local/notdir");
	Str missing_root = under(&a, "local/missing");
	Str badroot = under(&a, "badroot");
	Str vcs = under(&a, "vcs");
	Str a_c = under(&a, "local/proj/a.c");
	Str alias_c = under(&a, "local/proj/alias.c");
	Str nested_c = under(&a, "local/proj/sub/nested.c");
	Str r_c = under(&a, "local/relative/r.c");
	make_dir(local);
	make_dir(proj);
	make_dir(sub);
	make_dir(elsewhere);
	make_dir(relative);
	make_dir(badroot);
	make_dir(vcs);
	make_dir(under(&a, "vcs/.git"));
	put(a_c, S("static int add(int x, int y) { return x + y; }\n"
		"int main(void) { return add(1, 2); }\n"));
	put(r_c, S("int relative_name(void) { return 0; }\n"));
	put(nested_c, S("int inner(void) { return 0; }\n"));
	put(other_file, S("not a directory\n"));
	put(under(&a, "badroot/.dexter"), S("not a directory\n"));

	// uninitialized: fail, direct at init, and create nothing
	Str q[] = { S("def"), S("add") };
	CHECK(run_cmd(os, proj, q, ARRLEN(q)) == 1);
	CHECK(capture_empty(cap_out));
	CHECK(capture_is(cap_err, S("dexter: no .dexter index found (run dexter init)\n")));
	CHECK(os_stat(os, path_join(&a, proj, S(".dexter")), 0, a).err.code == OS_ERR_MISSING);
	// a VCS directory is not an index marker and gets no fallback index
	CHECK(run_cmd(os, vcs, q, ARRLEN(q)) == 1);
	CHECK(capture_empty(cap_out));
	CHECK(os_stat(os, path_join(&a, vcs, S(".dexter")), 0, a).err.code == OS_ERR_MISSING);

	// init defaults to cwd and is immediately usable from a nested directory
	CHECK(run_init(os, proj, (Str){0}) == 0);
	CHECK(capture_has(cap_out, S("indexed a.c")));
	CHECK(capture_empty(cap_err));
	Str index = path_join(&a, proj, S(".dexter"));
	CHECK(os_stat(os, path_join(&a, index, S("format")), 0, a).kind == OS_FILE);
	CHECK(os_stat(os, path_join(&a, index, S("lock")), 0, a).kind == OS_FILE);
	CHECK(os_stat(os, path_join(&a, index, S("highlight")), 0, a).kind == OS_FILE);
	CHECK(os_stat(os, path_join(&a, index, S("seg")), 0, a).kind == OS_DIR);
	CHECK(os_stat(os, path_join(&a, index, S("root")), 0, a).err.code == OS_ERR_MISSING);
	CHECK(test_segment_count(os, index, a) == 2);
	CHECK(run_cmd(os, sub, q, ARRLEN(q)) == 0);
	CHECK(capture_once(cap_out, S("proj/a.c:1:12:")));
	CHECK(capture_lines(cap_out) == 1);

	// an existing valid local index is a no-op, even when sources changed
	Str seg_a = test_segment_for(os, &a, index, S("a.c"));
	CHECK(seg_a.s != NULL);
	if (seg_a.s == NULL) {
		return; // already red; do not cascade into a null path
	}
	stamp_sentinel(seg_a);
	put(a_c, S("int add(void) { return 0; }\nint after_noop;\n"));
	CHECK(run_init(os, elsewhere, proj) == 0);
	CHECK(capture_is(cap_out, S("already initialized\n")));
	CHECK(capture_empty(cap_err));
	CHECK(os_stat(os, seg_a, 0, a).mtime_ns == SENTINEL_NS); // untouched, sentinel and all
	Str after_name[] = { S("def"), S("after_noop") };
	CHECK(run_cmd(os, proj, after_name, ARRLEN(after_name)) == 0);
	CHECK(capture_has(cap_out, S("a.c:2:5:")));

	// relative ROOT is canonicalized lexically
	CHECK(run_init(os, local, S("relative/./sub/..")) == 0);
	Str rel_name[] = { S("def"), S("relative_name") };
	CHECK(run_cmd(os, relative, rel_name, ARRLEN(rel_name)) == 0);
	CHECK(capture_once(cap_out, S("relative/r.c:1:5:")));

	// nested roots are independent and nearest-marker selection wins
	CHECK(run_init(os, sub, (Str){0}) == 0);
	Str inner[] = { S("def"), S("inner") };
	CHECK(run_cmd(os, sub, inner, ARRLEN(inner)) == 0);
	CHECK(capture_once(cap_out, S("sub/nested.c:1:5:")));
	CHECK(run_cmd(os, sub, q, ARRLEN(q)) == 0);
	CHECK(capture_empty(cap_out)); // outer-only name is not in the nested index

	// --path starts at itself for a directory, and at the parent otherwise
	Str path_dir[] = { S("def"), S("--path"), proj, S("add") };
	CHECK(run_cmd(os, elsewhere, path_dir, ARRLEN(path_dir)) == 0);
	CHECK(capture_once(cap_out, S("proj/a.c:1:5:")));
	Str path_file[] = { S("def"), S("--path"), a_c, S("add") };
	CHECK(run_cmd(os, elsewhere, path_file, ARRLEN(path_file)) == 0);
	CHECK(capture_once(cap_out, S("proj/a.c:1:5:")));
	CHECK(symlink("a.c", cstr(alias_c)) == 0);
	Str path_link[] = { S("def"), S("--path"), alias_c, S("add") };
	CHECK(run_cmd(os, elsewhere, path_link, ARRLEN(path_link)) == 0);
	CHECK(capture_once(cap_out, S("proj/a.c:1:5:")));
	Str path_missing[] = { S("def"), S("--path"),
		under(&a, "local/proj/missing.c"), S("add") };
	CHECK(run_cmd(os, elsewhere, path_missing, ARRLEN(path_missing)) == 0);
	CHECK(capture_once(cap_out, S("proj/a.c:1:5:")));
	Str path_relative[] = { S("def"), S("--path"), S("a.c"), S("add") };
	CHECK(run_cmd(os, proj, path_relative, ARRLEN(path_relative)) == 0);
	CHECK(capture_once(cap_out, S("proj/a.c:1:5:")));

	// ROOT validation: existing directory only; no marker is created on failure
	CHECK(run_init(os, elsewhere, other_file) == 1);
	CHECK(!err_ok(os_stat(os, path_join(&a, other_file, S(".dexter")), 0, a).err));
	CHECK(run_init(os, elsewhere, missing_root) == 1);
	CHECK(os_stat(os, missing_root, 0, a).err.code == OS_ERR_MISSING);

	// a ROOT that is a symlink to a real directory is accepted and indexes the
	// target; ROOT validation follows the link and requires a directory
	Str realroot = under(&a, "local/realroot");
	Str rootlink = under(&a, "local/rootlink");
	Str filelink = under(&a, "local/filelink");
	make_dir(realroot);
	put(under(&a, "local/realroot/linked_root.c"),
		S("int symlinked_root(void) { return 0; }\n"));
	make_symlink(realroot, rootlink);
	CHECK(run_init(os, elsewhere, rootlink) == 0);
	CHECK(capture_has(cap_out, S("indexed linked_root.c")) && capture_empty(cap_err));
	Str real_index = path_join(&a, realroot, S(".dexter"));
	CHECK(os_stat(os, path_join(&a, real_index, S("format")), 0, a).kind == OS_FILE);
	CHECK(test_segment_count(os, real_index, a) == 1);
	Str sym_root[] = { S("def"), S("symlinked_root") };
	CHECK(run_cmd(os, rootlink, sym_root, ARRLEN(sym_root)) == 0);
	CHECK(capture_has(cap_out, S("linked_root.c:1:5:")) && capture_empty(cap_err));

	// a symlink to a regular file is not a ROOT: it fails and leaves no cache
	make_symlink(other_file, filelink);
	CHECK(run_init(os, elsewhere, filelink) == 1);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("ROOT is not a directory")));
	CHECK(!err_ok(os_stat(os, path_join(&a, filelink, S(".dexter")), 0, a).err));

	// a non-directory .dexter fails and stays untouched
	CHECK(run_init(os, badroot, (Str){0}) == 1);
	CHECK(os_stat(os, path_join(&a, badroot, S(".dexter")), 0, a).kind == OS_FILE);
	CHECK(run_cmd(os, badroot, q, ARRLEN(q)) == 1);
	CHECK(capture_empty(cap_out));

	// no-op validation repairs missing highlights, damaged segments and old formats
	CHECK(err_ok(os_unlink(os, path_join(&a, index, S("highlight")), a)));
	CHECK(run_init(os, proj, (Str){0}) == 0);
	CHECK(!capture_is(cap_out, S("already initialized\n")));
	CHECK(os_stat(os, path_join(&a, index, S("highlight")), 0, a).kind == OS_FILE);
	put(seg_a, S("junk"));
	CHECK(run_init(os, proj, (Str){0}) == 0);
	CHECK(!capture_is(cap_out, S("already initialized\n")));
	CHECK(run_cmd(os, proj, after_name, ARRLEN(after_name)) == 0);
	CHECK(capture_has(cap_out, S("a.c:2:5:")));
	put(path_join(&a, index, S("format")), S("OLD"));
	CHECK(run_init(os, proj, (Str){0}) == 0);
	CHECK(!capture_is(cap_out, S("already initialized\n")));
	CHECK(run_cmd(os, proj, after_name, ARRLEN(after_name)) == 0);
	CHECK(capture_has(cap_out, S("a.c:2:5:")));
}

static void
test_cpp(Os *os)
{
	Arena mem = fresh_arena();
	Str proj = under(&mem, "cpp/proj");
	Str index = path_join(&mem, proj, S(".dexter"));
	make_dir(under(&mem, "cpp"));
	make_dir(proj);
	put(under(&mem, "cpp/proj/widget.hpp"), S(
		"#pragma once\n"                                              // 1
		"class Widget {\n"                                            // 2
		"public:\n"                                                   // 3
		"    void draw(int scale);\n"                                 // 4
		"    bool operator==(const Widget &other) const;\n"           // 5
		"    int count_;\n"                                           // 6
		"};\n"                                                        // 7
		"namespace outer { namespace inner { int free_fn(int x); } }\n"));// 8
	put(under(&mem, "cpp/proj/widget.cpp"), S(
		"#include \"widget.hpp\"\n"                                   // 1
		"void Widget::draw(int scale) { }\n"                          // 2, draw at col 14
		"bool Widget::operator==(const Widget &o) const { return true; }\n" // 3
		"int use_it(void) { outer::inner::free_fn(1); return 0; }\n"));// 4
	CHECK(run_init(os, proj, (Str){0}) == 0);
	CHECK(capture_empty(cap_err));
	CHECK(capture_has(cap_out, S("files=2 indexed=2 skipped=0 removed=0 errors=0\n")));
	CHECK(test_segment_count(os, index, mem) == 2);

	Str def_draw[] = { S("def"), S("draw") };
	CHECK(run_cmd(os, proj, def_draw, ARRLEN(def_draw)) == 0);
	CHECK(capture_has(cap_out, S("widget.cpp:2:14:")) && capture_empty(cap_err));
	Str def_qual[] = { S("def"), S("Widget::draw") };
	CHECK(run_cmd(os, proj, def_qual, ARRLEN(def_qual)) == 0);
	// the full name lands on the tail's column, exactly like the tail query
	CHECK(capture_has(cap_out, S("widget.cpp:2:14:")) && capture_empty(cap_err));
	CHECK(capture_lines(cap_out) == 1);
	Str def_op[] = { S("def"), S("operator==") };
	CHECK(run_cmd(os, proj, def_op, ARRLEN(def_op)) == 0);
	CHECK(capture_has(cap_out, S("widget.cpp:3:14:")) && capture_empty(cap_err));
	Str callers_fn[] = { S("callers"), S("free_fn") };
	CHECK(run_cmd(os, proj, callers_fn, ARRLEN(callers_fn)) == 0);
	// the caller is use_it, on the free_fn call at line 4 col 34
	CHECK(capture_once(cap_out, S("widget.cpp:4:34: int use_it")) && capture_empty(cap_err));
}

static void
test_parse_seam(Os *os)
{
	Arena perm = fresh_arena();
	// CRLF source: hit text strips \r (exact bytes; a kept \r fails)
	Str proj = under(&perm, "parseseam/proj");
	make_dir(under(&perm, "parseseam"));
	make_dir(proj);
	put(under(&perm, "parseseam/proj/crlf.c"), S("int alpha;\r\nint use_it(void) { return alpha(); }\r\n"));
	CHECK(run_init(os, proj, (Str){0}) == 0);
	Str refs[] = { S("refs"), S("alpha") };
	CHECK(run_cmd(os, proj, refs, ARRLEN(refs)) == 0);
	Str want1 = str_cat(&perm, proj, S("/crlf.c:1:5: int alpha;\n"));
	Str want2 = str_cat(&perm, proj, S("/crlf.c:2:27: int use_it(void) { return alpha(); }\n"));
	Str want = str_cat(&perm, want1, want2);
	CHECK(capture_is(cap_out, want));
	CHECK(capture_empty(cap_err));

	// column clamp: a name past the u16 bound reports 65535, never wraps
	Str cproj = under(&perm, "parseseam/clamp");
	make_dir(cproj);
	u8 *buf = arena_array(&perm, u8, 70000 + 16);
	for (Size i = 0; i < 70000; ++i) {
		buf[i] = ' ';
	}
	buf_put_cstr((char *)buf + 70000, 16, S("int clamped;\n"));
	put(under(&perm, "parseseam/clamp/c.c"), (Str){ buf, 70013 });
	CHECK(run_init(os, cproj, (Str){0}) == 0);
	Str cdef[] = { S("def"), S("clamped") };
	CHECK(run_cmd(os, cproj, cdef, ARRLEN(cdef)) == 0);
	CHECK(capture_once(cap_out, S("c.c:1:65535:")));
	CHECK(capture_empty(cap_err));

	// extension table: .cxx/.hh/.hxx index like .cc; .txt never discovers
	Str eproj = under(&perm, "parseseam/ext");
	make_dir(eproj);
	put(under(&perm, "parseseam/ext/e.cxx"), S("int cxxname;\n"));
	put(under(&perm, "parseseam/ext/e.hh"), S("int hhname;\n"));
	put(under(&perm, "parseseam/ext/e.hxx"), S("int hxxname;\n"));
	put(under(&perm, "parseseam/ext/e.txt"), S("int txtname;\n"));
	CHECK(run_init(os, eproj, (Str){0}) == 0);
	Str d1[] = { S("def"), S("cxxname") };
	CHECK(run_cmd(os, eproj, d1, ARRLEN(d1)) == 0);
	CHECK(capture_once(cap_out, S("e.cxx:1:5:")));
	Str d2[] = { S("def"), S("hhname") };
	CHECK(run_cmd(os, eproj, d2, ARRLEN(d2)) == 0);
	CHECK(capture_once(cap_out, S("e.hh:1:5:")));
	Str d3[] = { S("def"), S("hxxname") };
	CHECK(run_cmd(os, eproj, d3, ARRLEN(d3)) == 0);
	CHECK(capture_once(cap_out, S("e.hxx:1:5:")));
	Str d4[] = { S("def"), S("txtname") };
	CHECK(run_cmd(os, eproj, d4, ARRLEN(d4)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(capture_empty(cap_err));
}

static void
test_refresh(Os *os)
{
	Arena a = fresh_arena();
	Str proj = under(&a, "refresh");
	Str a_c = under(&a, "refresh/a.c");
	Str b_c = under(&a, "refresh/b.c");
	Str index = path_join(&a, proj, S(".dexter"));
	Str seg_dir = path_join(&a, index, S("seg"));
	Str hl = path_join(&a, index, S("highlight"));
	make_dir(proj);
	put(a_c, S("#define OLD_MACRO 1\n"
		"typedef struct OldType { int x; } OldType;\n"
		"enum OldEnum { OLD_ENUM };\n"
		"static int old_name(void) { return 0; }\n"
		"int call_old(void) { return old_name(); }\n"));
	Str init_args[] = { S("init"), proj };
	CHECK(run_cmd(os, proj, init_args, ARRLEN(init_args)) == 0);
	CHECK(capture_empty(cap_err));

	// all four commands refresh and stay silent on an unchanged tree
	Str def_old[] = { S("def"), S("old_name") };
	Str refs_old[] = { S("refs"), S("old_name") };
	Str callers_old[] = { S("callers"), S("old_name") };
	Str vim[] = { S("vim-highlight") };
	CHECK(run_cmd(os, proj, def_old, ARRLEN(def_old)) == 0);
	CHECK(capture_once(cap_out, S("a.c:4:12:")) && capture_empty(cap_err));
	CHECK(run_cmd(os, proj, refs_old, ARRLEN(refs_old)) == 0);
	CHECK(capture_lines(cap_out) == 2 && capture_empty(cap_err));
	CHECK(capture_once(cap_out, S("a.c:4:12:")));
	CHECK(capture_once(cap_out, S("a.c:5:29:")));
	CHECK(run_cmd(os, proj, callers_old, ARRLEN(callers_old)) == 0);
	CHECK(capture_lines(cap_out) == 1 && capture_empty(cap_err));
	CHECK(capture_once(cap_out, S("a.c:5:29: int call_old")) && capture_empty(cap_err));
	CHECK(run_cmd(os, proj, vim, ARRLEN(vim)) == 0);
	Str want_hl = str_cat(&a, hl, S("\n"));
	CHECK(capture_is(cap_out, want_hl) && capture_empty(cap_err));
	OsFile hl_file = os_read_file(os, &a, hl);
	CHECK(str_index_str(hl_file.text, S("OLD_MACRO"), 0x0) >= 0);
	CHECK(str_index_str(hl_file.text, S("OldType"), 0x0) >= 0);
	CHECK(str_index_str(hl_file.text, S("OLD_ENUM"), 0x0) >= 0);
	// the data format the plugin parses: group first, no `syn keyword` prefix
	CHECK(str_index_str(hl_file.text, S("dexterDefine OLD_MACRO"), 0x0) >= 0);
	CHECK(str_index_str(hl_file.text, S("syn keyword "), 0x0) < 0);

	Str seg_a = test_segment_for(os, &a, index, S("a.c"));
	CHECK(seg_a.s != NULL);
	if (seg_a.s == NULL) {
		return; // already red; do not cascade into a null path
	}
	stamp_sentinel(seg_a);
	CHECK(run_cmd(os, proj, def_old, ARRLEN(def_old)) == 0);
	CHECK(os_stat(os, seg_a, 0, a).mtime_ns == SENTINEL_NS); // unchanged tree, no rewrite

	// def refreshes an edit
	put(a_c, S("static int new_name(void) { return 0; }\n"
		"int call_new(void) { return new_name(); }\n"));
	Str def_new[] = { S("def"), S("new_name") };
	Str refs_new[] = { S("refs"), S("new_name") };
	Str callers_new[] = { S("callers"), S("new_name") };
	CHECK(run_cmd(os, proj, def_new, ARRLEN(def_new)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("a.c:1:12:")) && capture_empty(cap_err));
	CHECK(run_cmd(os, proj, def_old, ARRLEN(def_old)) == 0);
	CHECK(capture_empty(cap_out));

	// refs refreshes an addition
	put(a_c, S("static int new_name(void) { return 0; }\n"
		"int call_new(void) { return new_name(); }\n"
		"int refs_added;\n"));
	Str refs_added[] = { S("refs"), S("refs_added") };
	CHECK(run_cmd(os, proj, refs_added, ARRLEN(refs_added)) == 0);
	CHECK(capture_lines(cap_out) == 1 && capture_empty(cap_err));
	CHECK(capture_once(cap_out, S("a.c:3:5:")));

	// callers refreshes a new call site
	put(a_c, S("static int new_name(void) { return 0; }\n"
		"int call_new(void) { return new_name(); }\n"
		"int refs_added;\n"
		"int call_added(void) { return new_name(); }\n"));
	CHECK(run_cmd(os, proj, callers_new, ARRLEN(callers_new)) == 0);
	CHECK(capture_lines(cap_out) == 2 && capture_empty(cap_err));
	CHECK(capture_once(cap_out, S("a.c:2:29: int call_new")));
	CHECK(capture_once(cap_out, S("a.c:4:31: int call_added")));
	CHECK(run_cmd(os, proj, refs_new, ARRLEN(refs_new)) == 0);
	CHECK(capture_lines(cap_out) == 3);
	CHECK(capture_once(cap_out, S("a.c:1:12:")));
	CHECK(capture_once(cap_out, S("a.c:2:29:")));
	CHECK(capture_once(cap_out, S("a.c:4:31:")));

	// vim-highlight refreshes source changes too
	put(a_c, S("static int new_name(void) { return 0; }\n"
		"int call_new(void) { return new_name(); }\n"
		"int refs_added;\n"
		"int call_added(void) { return new_name(); }\n"
		"#define FRESH_MACRO 1\n"));
	CHECK(run_cmd(os, proj, vim, ARRLEN(vim)) == 0);
	hl_file = os_read_file(os, &a, hl);
	CHECK(str_index_str(hl_file.text, S("FRESH_MACRO"), 0x0) >= 0);
	CHECK(capture_empty(cap_err));

	// added file appears, then deletion removes its orphan segment
	put(b_c, S("int added_name(void) { return 0; }\n"));
	Str def_added[] = { S("def"), S("added_name") };
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")) && capture_empty(cap_err));
	CHECK(test_segment_count(os, index, a) == 2);
	CHECK(unlink(cstr(a_c)) == 0);
	CHECK(run_cmd(os, proj, def_new, ARRLEN(def_new)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")));
	CHECK(test_segment_count(os, index, a) == 1);

	// malformed data, a stale per-segment format and an old global format rebuild
	Str seg_b = test_segment_for(os, &a, index, S("b.c"));
	CHECK(seg_b.s != NULL);
	if (seg_b.s == NULL) {
		return; // already red; do not cascade into a null path
	}
	put(seg_b, S("junk"));
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")));
	Arena bad = a;
	OsFile damaged = os_read_file(os, &bad, seg_b);
	SegHead h = segment_head(damaged.text);
	CHECK(h.ok);
	Size offs = SEG_HEADER_LEN + h.path.len + h.names_bytes;
	for (Size i = 0; i < CAST(Size, h.name_count) * SIZEOF(i32); ++i) {
		damaged.text.s[offs + i] = 0xff;
	}
	put(seg_b, damaged.text);
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")));
	damaged = os_read_file(os, &bad, seg_b); // fresh valid segment: only the format is stale
	for (Size i = 8; i < 12; ++i) {
		damaged.text.s[i] = i == 8 ? 4 : 0; // old format 4, not SEG_FORMAT (0)
	}
	put(seg_b, damaged.text);
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")));
	OsFile now = os_read_file(os, &bad, seg_b);
	SegHead rebuilt = segment_head(now.text);
	CHECK(rebuilt.ok && rebuilt.format == SEG_FORMAT); // stale format rebuilt under the current one
	put(path_join(&a, index, S("format")), S("OLD"));
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")));

	// missing highlight and missing segment are repaired by a query
	CHECK(err_ok(os_unlink(os, hl, a)));
	stamp_sentinel(seg_b);
	CHECK(run_cmd(os, proj, vim, ARRLEN(vim)) == 0);
	CHECK(os_stat(os, seg_b, 0, a).mtime_ns == SENTINEL_NS); // segment not rewritten
	CHECK(err_ok(os_unlink(os, seg_b, a)));
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")));

	// an orphan temp file is swept
	Str tmp = path_join(&a, seg_dir, S("orphan.seg.tmp"));
	put(tmp, S("junk"));
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(os_stat(os, tmp, 0, a).err.code == OS_ERR_MISSING);

	// a regular non-segment file in seg is not the sweep's to remove
	Str keep = path_join(&a, seg_dir, S("keepme.txt"));
	put(keep, S("mine"));
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(os_stat(os, keep, 0, a).kind == OS_FILE);

	// a planted regular *.seg with a non-canonical name does not poison the
	// answer, and the sweep still removes it
	Str evil = path_join(&a, seg_dir, S("evil.seg"));
	put(evil, S("junk"));
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_once(cap_out, S("b.c:1:5:")) && capture_empty(cap_err));
	CHECK(os_stat(os, evil, 0, a).err.code == OS_ERR_MISSING);

	// a stale directory in seg is skipped: unlink on it fails, so reading it as a
	// cache entry or removing it would brick every later refresh
	Str stale_seg = path_join(&a, seg_dir, S("x.seg"));
	Str stale_tmp = path_join(&a, seg_dir, S("y.seg.tmp"));
	make_dir(stale_seg);
	make_dir(stale_tmp);
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")) && capture_empty(cap_err));
	// a query that has to index something, and one that resets an old format
	put(b_c, S("int added_name(void) { return 0; }\nint after_dir;\n"));
	Str def_after_dir[] = { S("def"), S("after_dir") };
	CHECK(run_cmd(os, proj, def_after_dir, ARRLEN(def_after_dir)) == 0);
	CHECK(capture_has(cap_out, S("b.c:2:5:")) && capture_empty(cap_err));
	put(path_join(&a, index, S("format")), S("OLD"));
	CHECK(run_cmd(os, proj, def_after_dir, ARRLEN(def_after_dir)) == 0);
	CHECK(capture_has(cap_out, S("b.c:2:5:")) && capture_empty(cap_err));
	CHECK(os_stat(os, stale_seg, 0, a).kind == OS_DIR);
	CHECK(rmdir(cstr(stale_seg)) == 0);
	CHECK(rmdir(cstr(stale_tmp)) == 0);

	// a failed refresh reports and emits no stale answer
	Str lock_path = path_join(&a, index, S("lock"));
	CHECK(err_ok(os_unlink(os, lock_path, a)));
	make_dir(lock_path);
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 1);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("cannot lock index")));
	CHECK(rmdir(cstr(lock_path)) == 0);
	CHECK(run_cmd(os, proj, def_added, ARRLEN(def_added)) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("b.c:1:5:")));
}

static void
test_unreadable_source(Os *os)
{
	Arena scratch = fresh_arena();
	Str proj = under(&scratch, "unreadable");
	Str u_c = under(&scratch, "unreadable/u.c");
	Str v_c = under(&scratch, "unreadable/v.c");
	if (geteuid() == 0) {
		++skips; // root reads through the mode bits, so nothing here is unreadable
		return;
	}
	make_dir(proj);
	put(u_c, S("int kept_name(void) { return 0; }\n"));
	put(v_c, S("int hidden_name(void) { return 0; }\n"));
	Str init[] = { S("init"), proj };
	CHECK(run_cmd(os, proj, init, ARRLEN(init)) == 0);
	Str kept[] = { S("def"), S("kept_name") };
	CHECK(run_cmd(os, proj, kept, ARRLEN(kept)) == 0);
	CHECK(capture_has(cap_out, S("u.c:1:5:")) && capture_empty(cap_err));

	// a source the refresh cannot read is a reported failure, never a silent
	// stale answer: exit 1, no hit, and one diagnostic on stderr
	Str hidden[] = { S("def"), S("hidden_name") };
	put(v_c, S("int hidden_name(void) { return 0; }\nint later;\n"));
	CHECK(chmod(cstr(v_c), 0000) == 0);
	CHECK(run_cmd(os, proj, hidden, ARRLEN(hidden)) == 1);
	CHECK(capture_empty(cap_out));
	CHECK(capture_has(cap_err, S("v.c: permission denied")));
	CHECK(chmod(cstr(v_c), 0600) == 0); // restored whatever the checks above found
	CHECK(run_cmd(os, proj, hidden, ARRLEN(hidden)) == 0);
	CHECK(capture_has(cap_out, S("v.c:1:5:")) && capture_empty(cap_err));
}

static void
test_symlink_and_git(Os *os)
{
	Arena a = fresh_arena();
	Str sproj = under(&a, "sproj");
	Str starget = under(&a, "starget");
	Str dproj = under(&a, "dproj");
	Str dtarget = under(&a, "dmissing");
	Str walk = under(&a, "walk");
	Str outside = under(&a, "outside.c");
	Str gproj = under(&a, "gproj");
	make_dir(sproj);
	make_dir(starget);
	make_dir(dproj);
	make_dir(walk);
	put(under(&a, "sproj/linked.c"), S("int linked_name(void) { return 0; }\n"));
	put(under(&a, "dproj/dangling.c"), S("int dangling_name(void) { return 0; }\n"));
	put(under(&a, "walk/real.c"), S("int real_sym(void) { return 0; }\n"));
	put(outside, S("int external(void) { return 0; }\n"));
	make_symlink(starget, under(&a, "sproj/.dexter"));
	make_symlink(dtarget, under(&a, "dproj/.dexter"));

	Str init_s[] = { S("init"), sproj };
	CHECK(run_cmd(os, sproj, init_s, ARRLEN(init_s)) == 0);
	Str linked[] = { S("def"), S("linked_name") };
	CHECK(run_cmd(os, sproj, linked, ARRLEN(linked)) == 0);
	CHECK(capture_once(cap_out, S("sproj/linked.c:1:5:")));
	CHECK(os_stat(os, path_join(&a, starget, S("format")), 0, a).kind == OS_FILE);
	CHECK(os_stat(os, path_join(&a, sproj, S(".dexter/root")), 0, a).err.code == OS_ERR_MISSING);

	Str init_d[] = { S("init"), dproj };
	CHECK(run_cmd(os, dproj, init_d, ARRLEN(init_d)) == 1);
	CHECK(os_stat(os, dtarget, 0, a).err.code == OS_ERR_MISSING);
	Str dangling[] = { S("def"), S("dangling_name") };
	CHECK(run_cmd(os, dproj, dangling, ARRLEN(dangling)) == 1);
	CHECK(capture_empty(cap_out));
	CHECK(os_stat(os, dtarget, 0, a).err.code == OS_ERR_MISSING);

	// the no-git walk sees regular files only, never a symlink to a source
	make_symlink(outside, under(&a, "walk/link.c"));
	Str init_w[] = { S("init"), walk };
	CHECK(run_cmd(os, walk, init_w, ARRLEN(init_w)) == 0);
	Str external[] = { S("def"), S("external") };
	Str real_sym[] = { S("def"), S("real_sym") };
	CHECK(run_cmd(os, walk, external, ARRLEN(external)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(run_cmd(os, walk, real_sym, ARRLEN(real_sym)) == 0);
	CHECK(capture_once(cap_out, S("walk/real.c:1:5:")));
	CHECK(test_segment_count(os, path_join(&a, walk, S(".dexter")), a) == 1);

	// git's ignore rules are part of its discovery fast path
	make_dir(gproj);
	put(under(&a, "gproj/.gitignore"), S("ignored.c\n"));
	put(under(&a, "gproj/ignored.c"), S("int ignored_name(void) { return 0; }\n"));
	Str tracked = under(&a, "gproj/tracked.c");
	put(tracked, S("int tracked_name(void) { return 0; }\n"));
	Str gi[] = { S("init"), S("-q") };
	Str ga[] = { S("add"), S("tracked.c") };
	CHECK(git(os, gproj, gi, ARRLEN(gi)));
	CHECK(git(os, gproj, ga, ARRLEN(ga)));
	Str init_g[] = { S("init"), gproj };
	CHECK(run_cmd(os, gproj, init_g, ARRLEN(init_g)) == 0);
	Str ignored[] = { S("def"), S("ignored_name") };
	CHECK(run_cmd(os, gproj, ignored, ARRLEN(ignored)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(unlink(cstr(tracked)) == 0);
	Str tracked_name[] = { S("def"), S("tracked_name") };
	CHECK(run_cmd(os, gproj, tracked_name, ARRLEN(tracked_name)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(test_segment_count(os, path_join(&a, gproj, S(".dexter")), a) == 0);

	// git lists a tracked symlink by name (the walk never reaches it):
	// the stat pass skips it instead of failing every query
	Str lproj = under(&a, "lproj");
	make_dir(lproj);
	Str api = under(&a, "lproj/api.c");
	put(api, S("int api_name(void) { return 0; }\n"));
	make_symlink(api, under(&a, "lproj/link.c"));
	Str lgi[] = { S("init"), S("-q") };
	Str lga[] = { S("add"), S("api.c"), S("link.c") };
	CHECK(git(os, lproj, lgi, ARRLEN(lgi)));
	CHECK(git(os, lproj, lga, ARRLEN(lga)));
	Str init_l[] = { S("init"), lproj };
	CHECK(run_cmd(os, lproj, init_l, ARRLEN(init_l)) == 0);
	CHECK(capture_has(cap_out, S("files=2 indexed=1 skipped=1 removed=0 errors=0\n")));
	CHECK(capture_empty(cap_err));
	Str api_name[] = { S("def"), S("api_name") };
	CHECK(run_cmd(os, lproj, api_name, ARRLEN(api_name)) == 0);
	CHECK(capture_has(cap_out, S("api.c:1:5:")));
	CHECK(!capture_has(cap_out, S("link.c")));
	CHECK(test_segment_count(os, path_join(&a, lproj, S(".dexter")), a) == 1);

	// a broken tracked symlink is skipped the same way: lstat sees the
	// link itself, so no follow-stat ever reports it missing
	Str bproj = under(&a, "bproj");
	make_dir(bproj);
	put(under(&a, "bproj/real.c"), S("int broken_real(void) { return 0; }\n"));
	make_symlink(under(&a, "bproj/missing.c"), under(&a, "bproj/broken.c"));
	Str bgi[] = { S("init"), S("-q") };
	Str bga[] = { S("add"), S("real.c"), S("broken.c") };
	CHECK(git(os, bproj, bgi, ARRLEN(bgi)));
	CHECK(git(os, bproj, bga, ARRLEN(bga)));
	Str init_b[] = { S("init"), bproj };
	CHECK(run_cmd(os, bproj, init_b, ARRLEN(init_b)) == 0);
	CHECK(capture_has(cap_out, S("files=2 indexed=1 skipped=1 removed=0 errors=0\n")));
	CHECK(capture_empty(cap_err));
	Str broken_name[] = { S("def"), S("broken_real") };
	CHECK(run_cmd(os, bproj, broken_name, ARRLEN(broken_name)) == 0);
	CHECK(capture_has(cap_out, S("real.c:1:5:")));
	CHECK(!capture_has(cap_out, S("broken.c")));
	CHECK(test_segment_count(os, path_join(&a, bproj, S(".dexter")), a) == 1);

	// replacing an indexed file with a symlink drops its segment on the
	// next refresh instead of erroring, and the name stops answering
	Str rproj = under(&a, "rproj");
	make_dir(rproj);
	Str victim = under(&a, "rproj/victim.c");
	Str other = under(&a, "rproj/other.c");
	put(victim, S("int victim_name(void) { return 0; }\n"));
	put(other, S("int other_name(void) { return 0; }\n"));
	Str rgi[] = { S("init"), S("-q") };
	Str rga[] = { S("add"), S("victim.c"), S("other.c") };
	CHECK(git(os, rproj, rgi, ARRLEN(rgi)));
	CHECK(git(os, rproj, rga, ARRLEN(rga)));
	Str init_r[] = { S("init"), rproj };
	CHECK(run_cmd(os, rproj, init_r, ARRLEN(init_r)) == 0);
	Str rindex = path_join(&a, rproj, S(".dexter"));
	CHECK(test_segment_count(os, rindex, a) == 2);
	CHECK(unlink(cstr(victim)) == 0);
	make_symlink(other, victim);
	// a plain second init takes the already-initialized shortcut; drop
	// the highlight file to force the refresh, as test_parallel does
	CHECK(err_ok(os_unlink(os, path_join(&a, rindex, S("highlight")), a)));
	CHECK(run_cmd(os, rproj, init_r, ARRLEN(init_r)) == 0);
	CHECK(capture_has(cap_out, S("files=2 indexed=0 skipped=2 removed=1 errors=0\n")));
	CHECK(capture_empty(cap_err));
	CHECK(test_segment_count(os, rindex, a) == 1);
	Str victim_name[] = { S("def"), S("victim_name") };
	CHECK(run_cmd(os, rproj, victim_name, ARRLEN(victim_name)) == 0);
	CHECK(capture_empty(cap_out));
	CHECK(capture_empty(cap_err));
	Str other_name[] = { S("def"), S("other_name") };
	CHECK(run_cmd(os, rproj, other_name, ARRLEN(other_name)) == 0);
	CHECK(capture_has(cap_out, S("other.c:1:5:")));
	CHECK(!capture_has(cap_out, S("victim.c")));
}

static void
test_blocking_wait(Os *os)
{
	Arena a = fresh_arena();
	Str proj = under(&a, "waiter");
	Str src = under(&a, "waiter/w.c");
	Str index = path_join(&a, proj, S(".dexter"));
	make_dir(proj);
	put(src, S("int before_wait(void) { return 0; }\n"));
	Str init[] = { S("init"), proj };
	CHECK(run_cmd(os, proj, init, ARRLEN(init)) == 0);

	Str lock_path = path_join(&a, index, S("lock"));
	OsLock lock = os_lock(os, lock_path, a);
	CHECK(err_ok(lock.err));
	put(src, S("int waited(void) { return 1; }\n"));

	// the child signals on a pipe just before it contends for the lock.
	// synchronization, not a fixed window: poll /proc/<pid>/wchan until the
	// child is asleep in the lock wait (locks_lock_inode_wait), so a starved
	// child cannot false-green the wait (kernels hiding wchan fall back to
	// never-exited over the window)
	int ready[2];
	CHECK(pipe(ready) == 0);
	int capfd = open(cap_out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	CHECK(capfd >= 0);
	close(capfd);
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		close(CAST(int, lock.fd)); // the child must not inherit the parent's lock
		close(ready[0]);
		char byte = 'x';
		ssize_t ignored = write(ready[1], &byte, 1);
		UNUSED(ignored);
		close(ready[1]);
		Str args[] = { S("def"), S("waited") };
		_exit(run_cmd(os, proj, args, ARRLEN(args)));
	}
	close(ready[1]);
	char byte = 0;
	CHECK(read(ready[0], &byte, 1) == 1); // the child is at the lock attempt
	close(ready[0]);
	int state = 0;
	bool saw_flock = false, wchan_seen = false, exited_early = false;
	struct timespec dl;
	watch_deadline(&dl);
	while (!saw_flock && !exited_early && !past_deadline(&dl)) {
		char wpath[64];
		snprintf(wpath, SIZEOF(wpath), "/proc/%d/wchan", CAST(int, pid));
		int wfd = open(wpath, O_RDONLY | O_CLOEXEC);
		if (wfd >= 0) {
			char wbuf[128];
			ssize_t wn = read(wfd, wbuf, SIZEOF(wbuf) - 1);
			close(wfd);
			if (wn > 0) {
				wbuf[wn] = '\0';
				if (!(wn == 1 && wbuf[0] == '0')) {
					wchan_seen = true; // usable symbol text; a bare "0" is a hiding kernel
				}
				if (strstr(wbuf, "lock") != NULL) {
					saw_flock = true;
				}
			}
		}
		pid_t w = waitpid(pid, &state, WNOHANG);
		CHECK(w == 0 || w == pid);
		if (w == pid) {
			exited_early = true;
		}
		if (!saw_flock && !exited_early) {
			struct timespec pause = { .tv_sec = 0, .tv_nsec = 10000000 };
			int _ = nanosleep(&pause, NULL);
			UNUSED(_);
		}
	}
	CHECK(!exited_early); // still blocked in flock while the lock was held
	CHECK(saw_flock || !wchan_seen);
	CHECK(capture_empty(cap_out));
	CHECK(err_ok(os_close(os, lock.fd)));
	if (!exited_early) {
		for (;;) {
			pid_t w = waitpid(pid, &state, 0);
			if (w < 0 && errno == EINTR) {
				continue;
			}
			CHECK(w == pid);
			break;
		}
	}
	CHECK(WIFEXITED(state) && WEXITSTATUS(state) == 0);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_once(cap_out, S("w.c:1:5:")));
	CHECK(capture_empty(cap_err));
}

static void
test_parallel(Os *os)
{
	Arena perm = fresh_arena();
	Str proj = under(&perm, "parallel/proj");
	make_dir(under(&perm, "parallel"));
	make_dir(proj);
	char namebuf[32];
	char textbuf[64];
	for (Size i = 0; i < 64; ++i) {
		snprintf(namebuf, SIZEOF(namebuf), "f%02d.c", (int)i);
		snprintf(textbuf, SIZEOF(textbuf),
			"int v%d;\nint fn%d(void) { return %d; }\n",
			(int)i, (int)i, (int)i);
		put(path_join(&perm, proj, str_from_cstr(namebuf)),
			str_from_cstr(textbuf));
	}
	Str bad = path_join(&perm, proj, S("bad.c"));
	// root-proof worker failure: past the i32 size bound, so mode bits
	// (which root ignores) cannot mask it; errors=1 below
	put(bad, S("int bad;\n"));
	{
		int bfd = open(cstr(bad), O_WRONLY | O_CLOEXEC);
		ASSERT(bfd >= 0);
		ASSERT(ftruncate(bfd, CAST(off_t, MAXOF(i32)) + 1) == 0);
		close(bfd);
	}
	Str index = path_join(&perm, proj, S(".dexter"));
	Str hl = path_join(&perm, index, S("highlight"));

	// ncpu 8 over 384 MiB admits two workers at the slice floor; output must
	// stay in name order whatever order the workers finish in
	CHECK(run_init_big(os, proj, 8, (Str){0}) == 1); // bad.c errors
	CHECK(capture_has(cap_err, S("dexter: bad.c: file too large\n")));
	CHECK(capture_lines(cap_out) == 65);
	CHECK(capture_has(cap_out, S("files=65 indexed=64 skipped=0 removed=0 errors=1\n")));
	{
		// every indexed line, in name order: any permutation must fail
		Str cap = capture(cap_out);
		Size prev = 0;
		for (Size i = 0; i < 64; ++i) {
			char line[32];
			snprintf(line, SIZEOF(line), "indexed f%02d.c\n", (int)i);
			Size at = str_index_str(cap, str_from_cstr(line), 0x0);
			CHECK_ROW("parallel-order", i, at >= 0 && (i == 0 || at > prev));
			if (at >= 0) {
				prev = at;
			}
		}
	}
	CHECK(test_segment_count(os, index, perm) == 64);

	// a plain second init takes the already-initialized shortcut; drop the
	// highlight file to force a refresh, which must skip everything
	CHECK(err_ok(os_unlink(os, hl, perm)));
	CHECK(run_init_big(os, proj, 8, S("4")) == 1);
	CHECK(capture_lines(cap_out) == 1);
	CHECK(capture_has(cap_out, S("files=65 indexed=0 skipped=64 removed=0 errors=1\n")));

	// one changed file: exactly that one re-indexes, in parallel
	Str f07 = path_join(&perm, proj, S("f07.c"));
	put(f07, S("int v7;\nint fn7(void) { return 7; }\n/* changed */\n"));
	CHECK(err_ok(os_unlink(os, hl, perm)));
	CHECK(run_init_big(os, proj, 8, S("4")) == 1);
	CHECK(capture_lines(cap_out) == 2);
	CHECK(capture_has(cap_out, S("indexed f07.c\n")));
	CHECK(capture_has(cap_out, S("files=65 indexed=1 skipped=63 removed=0 errors=1\n")));
	put(bad, S("int bad;\n")); // readable again: the query below refreshes clean

	// the query path refreshes the same way and then answers from the index
	Str def7[] = { S("def"), S("--path"), f07, S("fn7") };
	CHECK(run_cmd_big(os, proj, def7, ARRLEN(def7), 8, S("4")) == 0);
	CHECK(capture_has(cap_out, S("f07.c:2:5:")));
	CHECK(capture_empty(cap_err));

	// DEXTER_NTHREADS=1 and a parallel run print identical output
	Str proj2 = under(&perm, "parallel/proj2");
	make_dir(proj2);
	for (Size i = 0; i < 8; ++i) {
		snprintf(namebuf, SIZEOF(namebuf), "g%d.c", (int)i);
		snprintf(textbuf, SIZEOF(textbuf), "int g%d;\n", (int)i);
		put(path_join(&perm, proj2, str_from_cstr(namebuf)),
			str_from_cstr(textbuf));
	}
	Str index2 = path_join(&perm, proj2, S(".dexter"));
	CHECK(run_init_big(os, proj2, 8, S("1")) == 0);
	CHECK(capture_lines(cap_out) == 9);
	CHECK(capture_has(cap_out, S("files=8 indexed=8 skipped=0 removed=0 errors=0\n")));
	Str serial = str_dup(&perm, capture(cap_out));
	{
		Str argv[] = { S("rm"), S("-rf"), index2 };
		Arena rm_a = perm;
		OsSpawn sp = os_spawn(os, &rm_a, argv, ARRLEN(argv));
		CHECK(err_ok(sp.err) && sp.status == 0);
	}
	CHECK(run_init_big(os, proj2, 8, S("4")) == 0);
	CHECK(capture_lines(cap_out) == 9);
	// byte-identical to the serial run, reordered indexed lines included
	CHECK(capture_is(cap_out, serial));
	CHECK(test_segment_count(os, index2, perm) == 8);
}

// below-seam catastrophic: the wd=-1 overflow poke inside; a real queue overflow cannot be triggered
// on demand and losing WATCH_OVERFLOW means stale answers instead of the full-refresh fallback
static void
test_watch_os(Os *os)
{
	Arena perm = fresh_arena();
	Str dir = under(&perm, "watchdir");
	make_dir(dir);
	OsWatcher w = os_watch_open(os, &perm);
	ASSERT(err_ok(w.err));
	ASSERT(err_ok(os_watch_add(os, w.watch, dir, &perm)));

	WatchEvent evs[16];
	OsWatchEvents ev = os_watch_drain(os, w.watch, evs, 16, &perm);
	CHECK(err_ok(ev.err) && ev.len == 0);

	Str f = path_join(&perm, dir, S("x.c"));
	put(f, S("int x;\n"));
	Str sub = path_join(&perm, dir, S("sub"));
	make_dir(sub);

	// events are queued by the syscalls above; the bounded retry only
	// covers perm kernel that hands them out on perm later schedule
	bool saw_file = false, saw_dir = false;
	struct timespec dl;
	watch_deadline(&dl);
	while (!(saw_file && saw_dir) && !past_deadline(&dl)) {
		ev = os_watch_drain(os, w.watch, evs, 16, &perm);
		CHECK(err_ok(ev.err));
		for (Size i = 0; i < ev.len; ++i) {
			if (str_eq(evs[i].path, f) && (evs[i].flags & WATCH_CREATED)) {
				saw_file = true;
			}
			if (str_eq(evs[i].path, sub) && (evs[i].flags & WATCH_CREATED)
				&& (evs[i].flags & WATCH_ISDIR)) {
				saw_dir = true;
			}
		}
		if (!(saw_file && saw_dir)) {
			int _ = sched_yield();
			UNUSED(_);
		}
	}
	CHECK(saw_file);
	CHECK(saw_dir);

	// perm rewrite reports CHANGED at the file's path
	put(f, S("int yy;\n"));
	bool saw_change = false;
	watch_deadline(&dl);
	while (!saw_change && !past_deadline(&dl)) {
		ev = os_watch_drain(os, w.watch, evs, 16, &perm);
		CHECK(err_ok(ev.err));
		for (Size i = 0; i < ev.len; ++i) {
			if (str_eq(evs[i].path, f) && (evs[i].flags & WATCH_CHANGED)) {
				saw_change = true;
			}
		}
		if (!saw_change) {
			int _ = sched_yield();
			UNUSED(_);
		}
	}
	CHECK(saw_change);

	// perm deletion reports DELETED, and removing the watch still works
	CHECK(err_ok(os_unlink(os, f, perm)));
	bool saw_delete = false;
	watch_deadline(&dl);
	while (!saw_delete && !past_deadline(&dl)) {
		ev = os_watch_drain(os, w.watch, evs, 16, &perm);
		CHECK(err_ok(ev.err));
		for (Size i = 0; i < ev.len; ++i) {
			if (str_eq(evs[i].path, f) && (evs[i].flags & WATCH_DELETED)) {
				saw_delete = true;
			}
		}
		if (!saw_delete) {
			int _ = sched_yield();
			UNUSED(_);
		}
	}
	CHECK(saw_delete);

	// the kernel keys watches by inode, so renaming the directory and
	// re-adding it under its new name returns the same wd: the path refresh
	// in os_watch_add must make later events carry the new name, not the old
	Str dir2 = under(&perm, "watchdir2");
	Str sub2 = path_join(&perm, dir2, S("sub"));
	ASSERT(err_ok(os_rename(os, dir, dir2, perm))); // not rename(cstr, cstr): one static buffer
	ASSERT(err_ok(os_watch_add(os, w.watch, dir2, &perm)));
	Str f2 = path_join(&perm, dir2, S("y.c"));
	put(f2, S("int y;\n"));
	bool saw_refresh = false;
	watch_deadline(&dl);
	while (!saw_refresh && !past_deadline(&dl)) {
		ev = os_watch_drain(os, w.watch, evs, 16, &perm);
		CHECK(err_ok(ev.err));
		for (Size i = 0; i < ev.len; ++i) {
			if (str_eq(evs[i].path, f2) && (evs[i].flags & WATCH_CREATED)) {
				saw_refresh = true;
			}
		}
		if (!saw_refresh) {
			int _ = sched_yield();
			UNUSED(_);
		}
	}
	CHECK(saw_refresh);
	CHECK(err_ok(os_watch_remove(os, w.watch, dir2, perm)));
	CHECK(err_ok(os_watch_close(os, w.watch)));

	// an overflow event arrives with wd -1, which no CAST to i32 may
	// touch: feed the raw bytes a full queue would produce and expect
	// one WATCH_OVERFLOW event, not a trap
	OsWatcher w2 = os_watch_open(os, &perm);
	CHECK(err_ok(w2.err));
	WatchState *st2 = (WatchState *)w2.watch;
	for (Size i = 0; i < 16; ++i) {
		st2->pend[i] = 0;
	}
	for (Size i = 0; i < 4; ++i) {
		st2->pend[i] = 0xFF; // wd -1 in little-endian
	}
	i32 omask = IN_Q_OVERFLOW;
	for (Size i = 0; i < 4; ++i) {
		st2->pend[4 + i] = CAST(u8, (omask >> (8 * i)) & 0xFF);
	}
	st2->pend_len = 16;
	ev = os_watch_drain(os, w2.watch, evs, 16, &perm);
	CHECK(err_ok(ev.err) && ev.len == 1 && (evs[0].flags & WATCH_OVERFLOW));
	CHECK(err_ok(os_watch_close(os, w2.watch)));

	// os_read's one translation a caller depends on: EAGAIN by code, so the
	// session never mistakes would-block for EOF. chunking and EOF are the
	// pipe's own behavior, not dexter code
	int pfd[2];
	u8 buf[4];
	ASSERT(pipe(pfd) == 0);
	int fl = fcntl(pfd[0], F_GETFL);
	ASSERT(fl >= 0 && fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK) >= 0);
	OsRead r = os_read(os, pfd[0], buf, 4);
	CHECK(!err_ok(r.err) && r.err.code == OS_ERR_WOULDBLOCK);
	close(pfd[0]);
	close(pfd[1]);

	ASSERT(unlink(cstr(f2)) == 0);
	ASSERT(rmdir(cstr(sub2)) == 0);
	ASSERT(rmdir(cstr(dir2)) == 0);
}

// read one session reply — hit lines up to and including the line that
// starts with '.' — from `fd`, giving up after 5 s so a hung session
// fails the suite instead of blocking it; -1 on timeout, else the length
static int
session_reply(int fd, u8 *buf, Size cap)
{
	struct timespec deadline;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
	deadline.tv_sec += 5;
	Size len = 0;
	for (;;) {
		bool done = false;
		for (Size i = 0; i + 1 < len && !done; ++i) {
			if ((i == 0 || buf[i - 1] == '\n') && buf[i] == '.' && buf[i + 1] == '\t') {
				Size e = i + 2;
				while (e < len && buf[e] != '\n') {
					++e;
				}
				done = e < len;
			}
		}
		if (done || len == cap) {
			return CAST(int, len);
		}
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 100);
		if (pr < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (pr == 0) {
			struct timespec now;
			CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
			if (now.tv_sec > deadline.tv_sec
				|| (now.tv_sec == deadline.tv_sec && now.tv_nsec > deadline.tv_nsec)) {
				return -1;
			}
			continue;
		}
		if (pfd.revents & POLLIN) {
			ssize_t n = read(fd, buf + len, CAST(size_t, cap - len));
			if (n <= 0) {
				return CAST(int, len); // EOF: a dead session fails the content checks
			}
			len += CAST(Size, n);
		}
	}
}

// a real session in a child process over pipes: answer, edit the source
// under its feet, answer again from the watch event alone, EOF exit 0
// percent-encode a path the way session replies do (unreserved pass through,
// everything else %HH uppercase) into caller storage, built independently of
// the prod encoder
static Str
pct_encode_into(u8 *dst, Str s)
{
	Size n = 0;
	u8 *p = s.s;
	u8 *end = s.s + s.len;
	while (p < end) {
		u8 c = *p++;
		bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
			|| c == '-' || c == '_' || c == '.' || c == '~';
		if (plain) {
			dst[n++] = c;
		} else {
			static const char HEX[] = "0123456789ABCDEF";
			dst[n++] = '%';
			dst[n++] = CAST(u8, HEX[c >> 4]);
			dst[n++] = CAST(u8, HEX[c & 15]);
		}
	}
	return (Str){ dst, n };
}

static void
test_session_e2e(Os *os)
{
	Arena perm = fresh_arena();
	Str proj = under(&perm, "sessproj");
	make_dir(proj);
	Str src = path_join(&perm, proj, S("a.c"));
	put(src, S("int alpha;\n"));
	Str iargs[] = { S("init") };
	CHECK(run_cmd(os, proj, iargs, ARRLEN(iargs)) == 0);
	u8 *encbuf = arena_array(&perm, u8, proj.len * 3 + 1);
	Str enc = pct_encode_into(encbuf, proj);

	int inpipe[2], outpipe[2];
	CHECK(pipe(inpipe) == 0);
	CHECK(pipe(outpipe) == 0);
	fflush(NULL); // nothing buffered may be duplicated into the child
	pid_t pid = fork();
	ASSERT(pid >= 0);
	if (pid == 0) {
		close(inpipe[1]);
		close(outpipe[0]);
		if (dup2(inpipe[0], 0) < 0 || dup2(outpipe[1], 1) < 0) {
			_exit(9);
		}
		close(inpipe[0]);
		close(outpipe[1]);
		Os cos = {0};
		AppCtx ctx = {0};
		ctx.mem = arena_create(big_mem, SIZEOF(big_mem));
		ctx.cwd = str_dup(&ctx.mem, proj);
		ctx.ncpu = 1;
		Str args[] = { S("session"), proj };
		ctx.args = args;
		ctx.nargs = 2;
		_exit(dexter_run(&cos, &ctx));
	}
	close(inpipe[0]);
	close(outpipe[1]);

	u8 buf[8192];
	int n = session_reply(outpipe[0], buf, SIZEOF(buf));
	CHECK(n > 0);
	{
		Str greet = { buf, n > 0 ? CAST(Size, n) : 0 };
		Str want = str_cat(&perm, S(".\thello\t1\t"), enc);
		want = str_cat(&perm, want, S("\n"));
		check_str(greet, want);
	}
	Str req1 = S("def\talpha\t\t\n");
	ASSERT(write(inpipe[1], req1.s, CAST(size_t, req1.len)) == CAST(ssize_t, req1.len));
	n = session_reply(outpipe[0], buf, SIZEOF(buf));
	CHECK(n > 0);
	{
		Str r1 = { buf, n > 0 ? CAST(Size, n) : 0 };
		Str want = str_cat(&perm, enc, S("%2Fa.c\t1\t5\n.\tok\n"));
		check_str(r1, want);
	}

	// edit the source while the session lives: the watch event alone,
	// with no restart and no refresh verb, must surface the new name.
	// kernel delivery races the child's drain, so re-ask under a deadline
	// until the event has landed: one reply per request, consumed in order
	put(src, S("int alpha;\nint beta;\n"));
	Str req2 = S("def\tbeta\t\t\n");
	bool saw_beta = false;
	struct timespec dl;
	watch_deadline(&dl);
	while (!saw_beta && !past_deadline(&dl)) {
		ASSERT(write(inpipe[1], req2.s, CAST(size_t, req2.len)) == CAST(ssize_t, req2.len));
		n = session_reply(outpipe[0], buf, SIZEOF(buf));
		Str r2 = { buf, n > 0 ? CAST(Size, n) : 0 };
		Str want_hit = str_cat(&perm, enc, S("%2Fa.c\t2\t5\n.\tok\n"));
		CHECK(str_eq(r2, want_hit) || str_eq(r2, S(".\tok\n"))); // exact frames only; a miss is the bare no-hit reply
		saw_beta = str_eq(r2, want_hit);
	}
	CHECK(saw_beta);

	// damage the segment under the child's cached front, mid-session. a
	// `def` is accepted-stale here: it answers from the plucked PA_DEF
	// records without re-reading the segment (the known limit in
	// session.md). every other path still detects the damage: `refs`
	// reloads the records whole-file, fails head validation and evicts
	// the front, so the next `def` probes a damaged segment and errors;
	// an explicit refresh then rebuilds it and alpha answers again
	{
		Arena ia = perm; // a copy, never fresh_arena(): that would memset perm's live strings
		Str index = path_join(&ia, proj, S(".dexter"));
		Str seg = test_segment_for(os, &ia, index, S("a.c"));
		CHECK(seg.s != NULL);
		OsFile sg = os_read_file(os, &ia, seg);
		CHECK(err_ok(sg.err) && sg.text.len > 0);
		u8 *segbytes = sg.text.s;
		segbytes[0] = 'X'; // break the segment magic under the cached front
		put(seg, sg.text);
	}
	Str reqd = S("def\talpha\t\t\n");
	ASSERT(write(inpipe[1], reqd.s, CAST(size_t, reqd.len)) == CAST(ssize_t, reqd.len));
	n = session_reply(outpipe[0], buf, SIZEOF(buf));
	{
		Str rd = { buf, n > 0 ? CAST(Size, n) : 0 };
		Str want = str_cat(&perm, enc, S("%2Fa.c\t1\t5\n.\tok\n"));
		check_str(rd, want); // stale plucked defs served under external damage: accepted limit (session.md)
	}
	Str reqrefs = S("refs\talpha\t\t\n");
	ASSERT(write(inpipe[1], reqrefs.s, CAST(size_t, reqrefs.len)) == CAST(ssize_t, reqrefs.len));
	n = session_reply(outpipe[0], buf, SIZEOF(buf));
	{
		Str rd = { buf, n > 0 ? CAST(Size, n) : 0 };
		check_str(rd, S(".\terror\n")); // records reload fails head validation and evicts the front
	}
	ASSERT(write(inpipe[1], reqd.s, CAST(size_t, reqd.len)) == CAST(ssize_t, reqd.len));
	n = session_reply(outpipe[0], buf, SIZEOF(buf));
	{
		Str rd = { buf, n > 0 ? CAST(Size, n) : 0 };
		check_str(rd, S(".\terror\n")); // front evicted; the probe reload fails too
	}
	Str reqr = S("refresh\n");
	ASSERT(write(inpipe[1], reqr.s, CAST(size_t, reqr.len)) == CAST(ssize_t, reqr.len));
	n = session_reply(outpipe[0], buf, SIZEOF(buf));
	{
		Str rr = { buf, n > 0 ? CAST(Size, n) : 0 };
		check_str(rr, S(".\tok\n"));
	}
	ASSERT(write(inpipe[1], reqd.s, CAST(size_t, reqd.len)) == CAST(ssize_t, reqd.len));
	n = session_reply(outpipe[0], buf, SIZEOF(buf));
	{
		Str r5 = { buf, n > 0 ? CAST(Size, n) : 0 };
		Str want = str_cat(&perm, enc, S("%2Fa.c\t1\t5\n.\tok\n"));
		check_str(r5, want); // refresh rebuilt the segment: alpha answers again
	}

	// EOF on stdin ends the session, with exit 0 and no hang
	close(inpipe[1]);
	close(outpipe[0]);
	int status = 0;
	bool exited = false;
	struct timespec deadline;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
	deadline.tv_sec += 5;
	while (!exited) {
		pid_t w = waitpid(pid, &status, WNOHANG);
		CHECK(w >= 0);
		exited = w == pid;
		if (exited) {
			break;
		}
		struct timespec now;
		CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
		if (now.tv_sec > deadline.tv_sec
			|| (now.tv_sec == deadline.tv_sec && now.tv_nsec > deadline.tv_nsec)) {
			break;
		}
		struct timespec nap = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
		int _ = nanosleep(&nap, NULL);
		UNUSED(_);
	}
	if (!exited) {
		kill(pid, SIGKILL);
		UNUSED(waitpid(pid, &status, 0));
	}
	CHECK(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// below-seam catastrophic: real-syscall behaviors the fake platform cannot carry — primitive kind/error
// translations, a FIFO open that blocks,
// an oversized read that aborts instead of erroring, and a spawn pipe that deadlocks past 64 KiB hang or
// crash the suite rather than fail a check
static void
test_os_seam(Os *os)
{
	Arena a = fresh_arena();
	// paths first: every primitive takes the arena by value, so it must see the
	// arena's current state and never a snapshot taken before an allocation
	Str dir = under(&a, "dir");
	Str subdir = under(&a, "dir/sub");
	Str file = under(&a, "dir/file");
	Str empty = under(&a, "dir/empty");
	Str link = under(&a, "dir/link");
	Str fifo = under(&a, "dir/fifo");
	Str big = under(&a, "dir/big");

	// mkdir on an existing directory is success (EEXIST checked against the
	// kind): every dexter init re-mkdirs its index dir, and a file in the way
	// is the failure half of the same branch. the stat kind is file_kind's.
	OsError r = os_mkdir(os, dir, a);
	CHECK(err_ok(r));
	r = os_mkdir(os, dir, a);
	CHECK(err_ok(r));
	OsStat st = os_stat(os, dir, 0, a);
	CHECK(err_ok(st.err));
	CHECK(st.kind == OS_DIR);

	// the stat mtime conversion, exact: sec * 1e9 + nsec, nothing rounded
	put(file, S("hello\n"));
	stamp_sentinel(file);
	st = os_stat(os, file, 0, a);
	CHECK(st.mtime_ns == SENTINEL_NS);

	// a non-directory already at the path is an error
	r = os_mkdir(os, file, a);
	CHECK(!err_ok(r));
	CHECK(r.code == OS_ERR_FAIL);

	// an empty file is a present empty slice, not an error: callers tell
	// "absent" from "empty" by .s, and only err separates failure
	put(empty, S(""));
	OsFile none = os_read_file(os, &a, empty);
	CHECK(err_ok(none.err));
	CHECK(none.text.s != NULL && none.text.len == 0);

	r = os_mkdir(os, subdir, a);
	CHECK(err_ok(r));

	// one level, "." and ".." gone, kinds right
	OsListing ls = os_listing(os, &a, dir);
	CHECK(err_ok(ls.err));
	CHECK(ls.len == 3);
	int got_file = 0, got_empty = 0, got_dir = 0;
	for (Size i = 0; i < ls.len; ++i) {
		OsEnt *ent = &ls.data[i];
		CHECK(!str_eq(ent->name, S(".")) && !str_eq(ent->name, S("..")));
		got_file += str_eq(ent->name, S("file")) && ent->kind == OS_FILE;
		got_empty += str_eq(ent->name, S("empty")) && ent->kind == OS_FILE;
		got_dir += str_eq(ent->name, S("sub")) && ent->kind == OS_DIR;
	}
	CHECK(got_file == 1);
	CHECK(got_empty == 1);
	CHECK(got_dir == 1);
	// a FIFO must not block the open, and is not a file
	CHECK(mkfifo(cstr(fifo), 0600) == 0);
	OsFile blocked = os_read_file(os, &a, fifo);
	CHECK(!err_ok(blocked.err));
	CHECK(blocked.err.code == OS_ERR_FAIL);

	// a file bigger than the arena's free space is an error, never os_oom()
	OsFd b = os_create(os, big, a);
	ASSERT(err_ok(b.err));
	ASSERT(ftruncate(CAST(int, b.fd), 8192) == 0);
	ASSERT(err_ok(os_close(os, b.fd)));
	Arena small = arena_create(small_mem, SIZEOF(small_mem));
	OsFile huge = os_read_file(os, &small, big);
	CHECK(!err_ok(huge.err));
	CHECK(huge.err.code == OS_ERR_FAIL);


	// no-follow sees the link itself; FOLLOW sees its regular-file target
	CHECK(symlink("empty", cstr(link)) == 0);
	st = os_stat(os, link, 0, a);
	CHECK(err_ok(st.err));
	CHECK(st.kind == OS_OTHER);
	st = os_stat(os, link, OS_STAT_FOLLOW, a);
	CHECK(err_ok(st.err));
	CHECK(st.kind == OS_FILE);
	// creation never follows the link, so its empty target is untouched
	CHECK(!err_ok(os_create(os, link, a).err));
	CHECK(os_read_file(os, &a, empty).text.len == 0);

	// os_spawn captures stdout and reports exit status
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("printf 'a\\nb\\n'") };
		OsSpawn sp = os_spawn(os, &s, argv, ARRLEN(argv));
		CHECK(err_ok(sp.err));
		CHECK(sp.status == 0);
		check_str(sp.out, S("a\nb\n"));
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("seq 1 20000") };
		OsSpawn sp = os_spawn(os, &s, argv, ARRLEN(argv));
		CHECK(err_ok(sp.err));
		CHECK(sp.status == 0);
		// 108894 bytes (88894 digits + 20000 newlines): past a default
		// 64 KiB pipe buffer (16 pages of 4 KiB; on a 16 KiB-page kernel
		// this degrades to a plain capture check but stays green), so the
		// child cannot finish writing before the parent drains and the read
		// loop must accumulate across reads. the whole interior is built
		// independently: first/last bytes alone would pass a reordered or
		// corrupted middle
		u8 *want_buf = arena_array(&s, u8, 108894 + 1); // +1 for snprintf's NUL
		Size wp = 0;
		for (Size i = 1; i <= 20000; ++i) {
			int n = snprintf((char *)want_buf + wp, CAST(size_t, 108894 + 1 - wp), "%d\n", (int)i);
			ASSERT(n >= 0);
			wp += CAST(Size, n);
		}
		CHECK(wp == 108894);
		Str want = { want_buf, wp };
		check_str(sp.out, want);
	}
	{
		// a listing the arena cannot hold is an error, not an os_oom()
		Arena tiny = arena_create(small_mem, SIZEOF(small_mem));
		Str argv[] = { S("sh"), S("-c"), S("seq 1 2000") };
		OsSpawn sp = os_spawn(os, &tiny, argv, ARRLEN(argv));
		CHECK(!err_ok(sp.err));
		CHECK(sp.err.code == OS_ERR_FAIL);
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("exit 3") };
		OsSpawn sp = os_spawn(os, &s, argv, ARRLEN(argv));
		CHECK(err_ok(sp.err));
		CHECK(sp.status == 3);
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("/no/such/command-definitely") };
		OsSpawn sp = os_spawn(os, &s, argv, ARRLEN(argv));
		CHECK(!err_ok(sp.err));
	}

}

int
main(int argc, char **root_argv)
{
	if (argc != 2 || root_argv[1][0] == '\0' || strlen(root_argv[1]) >= SIZEOF(root)) {
		fprintf(stderr, "FAIL usage: posix-test DIR (created by the Makefile)\n");
		return 1;
	}
	snprintf(root, sizeof(root), "%s", root_argv[1]);

	Os os = {0};
	snprintf(cap_out, sizeof(cap_out), "%s/capture.out", root);
	snprintf(cap_err, sizeof(cap_err), "%s/capture.err", root);

	RUN_TEST("os_seam", test_os_seam(&os));
	RUN_TEST("init", test_init(&os));
	RUN_TEST("scope", test_scope(&os));
	RUN_TEST("assign", test_assign(&os));
	RUN_TEST("def_order", test_def_order(&os));
	RUN_TEST("cpp", test_cpp(&os));
	RUN_TEST("parse_seam", test_parse_seam(&os));
	RUN_TEST("refresh", test_refresh(&os));
	RUN_TEST("unreadable_source", test_unreadable_source(&os));
	RUN_TEST("symlink_and_git", test_symlink_and_git(&os));
	RUN_TEST("blocking_wait", test_blocking_wait(&os));
	RUN_TEST("parallel", test_parallel(&os));
	RUN_TEST("watch_os", test_watch_os(&os));
	RUN_TEST("session_e2e", test_session_e2e(&os));

	// root is the Makefile's: it removes the directory whatever the exit
	return test_result("posix-test");
}
