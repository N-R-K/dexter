// the real POSIX seam, everything inside one temporary directory

#define main dexter_main
#include "../src/main_posix.c"
#undef main

#include "harness.c"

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
	ASSERT(p.len < SIZEOF(buf));
	for (Size i = 0; i < p.len; ++i) {
		buf[i] = (char)p.s[i];
	}
	buf[p.len] = '\0';
	return buf;
}

// send stdout and stderr to two files while a command runs, so a case can check
// each one; silence on success means expected messages have to be captured too
static int cap_out, cap_err;

static void
capture2(Str out_path, Str err_path)
{
	int fd1 = open(cstr(out_path), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	ASSERT(fd1 >= 0);
	int fd2 = open(cstr(err_path), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	ASSERT(fd2 >= 0);
	cap_out = dup(1);
	cap_err = dup(2);
	ASSERT(cap_out >= 0 && cap_err >= 0);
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
	ASSERT(dup2(cap_out, 1) >= 0);
	ASSERT(dup2(cap_err, 2) >= 0);
	close(cap_out);
	close(cap_err);
}

// run a command from `cwd`, capturing both streams into two files
static int
run_cmd(Os *os, Str cwd, Str cache, Str out_path, Str err_path, Str *args, Size nargs)
{
	Arena s = fresh_arena();
	AppCtx ctx = {0};
	Str cwd1 = str_dup(&s, cwd);
	Str cache1 = str_dup(&s, cache);
	Str out1 = str_dup(&s, out_path);
	Str err1 = str_dup(&s, err_path);
	ctx.mem = s; // after every input: the front dexter may start writing at
	ctx.cwd = cwd1;
	ctx.env.XDG_CACHE_HOME = cache1;
	ctx.ncpu = 1;
	ctx.args = args;
	ctx.nargs = nargs;
	capture2(out1, err1);
	int status = dexter_run(os, &ctx);
	capture_end();
	return status;
}

// how many lines a captured answer has
static Size
line_count(Str s)
{
	Size n = 0;
	for (Size i = 0; i < s.len; ++i) {
		n += s.s[i] == '\n';
	}
	return n;
}

int
main(void)
{
	char tmpl[] = "/tmp/dexter-posix-XXXXXX";
	if (!mkdtemp(tmpl)) {
		fprintf(stderr, "FAIL cannot create a temporary directory\n");
		return 1;
	}
	snprintf(root, sizeof(root), "%s", tmpl);

	Arena a = fresh_arena();
	Os os = {0};
	// paths first: every primitive takes the arena by value, so it must see the
	// arena's current state and never a snapshot taken before an allocation
	Str dir = under(&a, "dir");
	Str subdir = under(&a, "dir/sub");
	Str file = under(&a, "dir/file");
	Str other = under(&a, "dir/other");
	Str empty = under(&a, "dir/empty");
	Str link = under(&a, "dir/link");
	Str missing = under(&a, "missing/child");
	Str fifo = under(&a, "dir/fifo");
	Str big = under(&a, "dir/big");

	// mkdir creates, is idempotent, and stat sees a directory
	OsError r = os_mkdir(&os, a, dir);
	CHECK(err_ok(r));
	CHECK(r.text.s == NULL);
	r = os_mkdir(&os, a, dir);
	CHECK(err_ok(r));
	OsStat st = os_stat(&os, a, dir);
	CHECK(err_ok(st.err));
	CHECK(st.kind == OS_DIR);

	// a missing parent is an error with a clause and the code for "gone"
	r = os_mkdir(&os, a, missing);
	CHECK(!err_ok(r));
	CHECK(r.code == OS_ERR_MISSING);
	CHECK(r.text.s != NULL);
	CHECK(r.text.len > 0);
	CHECK(os_stat(&os, a, missing).err.code == OS_ERR_MISSING);
	CHECK(os_read_file(&os, &a, missing).err.code == OS_ERR_MISSING);
	CHECK(os_create(&os, a, dir).err.code == OS_ERR_FAIL); // a directory

	// write, read back, stat
	OsFd f = os_create(&os, a, file);
	CHECK(err_ok(f.err));
	Str hello = S("hello\n");
	CHECK(err_ok(os_write(&os, f.fd, hello.s, hello.len)));
	CHECK(err_ok(os_close(&os, f.fd)));
	OsFile back = os_read_file(&os, &a, file);
	CHECK(err_ok(back.err));
	check_str(back.text, hello);
	st = os_stat(&os, a, file);
	CHECK(err_ok(st.err));
	CHECK(st.kind == OS_FILE);
	CHECK(st.size == 6);
	CHECK(st.mtime_ns > 0);

	// a non-directory already at the path is an error
	r = os_mkdir(&os, a, file);
	CHECK(!err_ok(r));
	CHECK(r.text.s != NULL);

	// an empty file is not an error, a directory is not a file
	OsFd e = os_create(&os, a, empty);
	CHECK(err_ok(e.err));
	CHECK(err_ok(os_close(&os, e.fd)));
	OsFile none = os_read_file(&os, &a, empty);
	CHECK(err_ok(none.err));
	CHECK(none.text.len == 0);
	OsFile unreadable = os_read_file(&os, &a, dir);
	CHECK(!err_ok(unreadable.err));
	CHECK(unreadable.err.text.s != NULL);

	r = os_mkdir(&os, a, subdir);
	CHECK(err_ok(r));

	// one level, "." and ".." gone, kinds right
	OsListing ls = os_listing(&os, &a, dir);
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
	OsListing no_dir = os_listing(&os, &a, missing);
	CHECK(!err_ok(no_dir.err));
	CHECK(no_dir.err.text.len > 0);

	// a FIFO must not block the open, and is not a file
	CHECK(mkfifo(cstr(fifo), 0600) == 0);
	OsFile blocked = os_read_file(&os, &a, fifo);
	CHECK(!err_ok(blocked.err));
	CHECK(blocked.err.text.len > 0);

	// a file bigger than the arena's free space is an error, never oom()
	OsFd b = os_create(&os, a, big);
	CHECK(err_ok(b.err));
	CHECK(ftruncate(CAST(int, b.fd), 8192) == 0);
	CHECK(err_ok(os_close(&os, b.fd)));
	Arena small = arena_create(small_mem, SIZEOF(small_mem));
	OsFile huge = os_read_file(&os, &small, big);
	CHECK(!err_ok(huge.err));
	CHECK(huge.err.text.len > 0);

	// lstat: a symlink is an other, not what it points at
	CHECK(symlink("empty", cstr(link)) == 0);
	st = os_stat(&os, a, link);
	CHECK(err_ok(st.err));
	CHECK(st.kind == OS_OTHER);

	// rename replaces the target and the source is gone
	OsFd o = os_create(&os, a, other);
	CHECK(err_ok(o.err));
	CHECK(err_ok(os_write(&os, o.fd, S("old\n").s, 4)));
	CHECK(err_ok(os_close(&os, o.fd)));
	r = os_rename(&os, a, file, other);
	CHECK(err_ok(r));
	OsFile moved = os_read_file(&os, &a, other);
	CHECK(err_ok(moved.err));
	check_str(moved.text, hello);
	CHECK(!err_ok(os_read_file(&os, &a, file).err));

	// unlink removes, and a read afterwards fails with a clause
	r = os_unlink(&os, a, other);
	CHECK(err_ok(r));
	OsFile gone = os_read_file(&os, &a, other);
	CHECK(!err_ok(gone.err));
	CHECK(gone.err.text.len > 0);

	// writing to a closed fd fails: this is what Out's sticky err rides on
	OsError w = os_write(&os, f.fd, hello.s, hello.len);
	CHECK(!err_ok(w));
	CHECK(w.text.len > 0);

	// os_spawn captures stdout and reports exit status
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("printf 'a\\nb\\n'") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(err_ok(sp.err));
		CHECK(sp.status == 0);
		check_str(sp.out, S("a\nb\n"));
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("seq 1 2000") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(err_ok(sp.err));
		CHECK(sp.status == 0);
		// 8893 bytes: the arena buffer has to grow past its first 4 KiB
		CHECK(sp.out.len == 8893);
		CHECK(sp.out.s[0] == '1');
		CHECK(sp.out.s[sp.out.len - 1] == '\n');
	}
	{
		// a listing the arena cannot hold is an error, not an oom()
		Arena tiny = arena_create(small_mem, SIZEOF(small_mem));
		Str argv[] = { S("sh"), S("-c"), S("seq 1 2000") };
		OsSpawn sp = os_spawn(&os, &tiny, argv, ARRLEN(argv));
		CHECK(!err_ok(sp.err));
		CHECK(sp.err.text.len > 0);
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("exit 3") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(err_ok(sp.err));
		CHECK(sp.status == 3);
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("/no/such/command-definitely") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(!err_ok(sp.err));
	}

	// os_lock: busy then relock after close
	{
		Arena s = fresh_arena();
		Str lock_path = under(&s, "dir/lock");
		OsLock l1 = os_lock(&os, s, lock_path);
		CHECK(l1.code == OS_LOCK_OK);
		OsLock l2 = os_lock(&os, s, lock_path);
		CHECK(l2.code == OS_LOCK_BUSY);
		CHECK(err_ok(os_close(&os, l1.fd)));
		OsLock l3 = os_lock(&os, s, lock_path);
		CHECK(l3.code == OS_LOCK_OK);
		CHECK(err_ok(os_close(&os, l3.fd)));
		os_unlink(&os, s, lock_path);
	}

	// end-to-end sync
	{
		char proj_c[ROOT_MAX + 32];
		char proj_src_c[ROOT_MAX + 32];
		char cache_c[ROOT_MAX + 32];
		char a_c_path[ROOT_MAX + 64];
		char b_h_path[ROOT_MAX + 64];
		char note_path[ROOT_MAX + 64];
		char outpath_c[ROOT_MAX + 64];
		char hlerr_c[ROOT_MAX + 64];
		snprintf(proj_c, sizeof(proj_c), "%s/proj", root);
		snprintf(proj_src_c, sizeof(proj_src_c), "%s/proj/src", root);
		snprintf(cache_c, sizeof(cache_c), "%s/cache", root);
		snprintf(a_c_path, sizeof(a_c_path), "%s/proj/src/a.c", root);
		snprintf(b_h_path, sizeof(b_h_path), "%s/proj/src/b.h", root);
		snprintf(note_path, sizeof(note_path), "%s/proj/note.txt", root);

		CHECK(mkdir(proj_c, 0700) == 0);
		CHECK(mkdir(proj_src_c, 0700) == 0);
		CHECK(mkdir(cache_c, 0700) == 0);
		{
			int fd = open(a_c_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, "int a;\n", 7) == 7);
			close(fd);
		}
		{
			const char bsrc[] =
				"#define B 1\n"
				"typedef struct Point { int x; } Point;\n"
				"enum Color { RED, GREEN };\n";
			int fd = open(b_h_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, bsrc, SIZEOF(bsrc) - 1) == SIZEOF(bsrc) - 1);
			close(fd);
		}
		{
			int fd = open(note_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, "ignore\n", 7) == 7);
			close(fd);
		}

		Str proj = str_from_cstr(proj_c);
		Str cache = str_from_cstr(cache_c);

		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/out.txt", root);
		{
			Arena s1 = fresh_arena();
			Str proj1 = str_dup(&s1, proj);
			Str cache1 = str_dup(&s1, cache);
			AppCtx ctx = {0};
			ctx.mem = s1;
			ctx.cwd = proj1;
			ctx.env.XDG_CACHE_HOME = cache1;
			ctx.ncpu = 1;
			Str args1[] = { S("sync"), S("--root"), proj1 };
			ctx.args = args1;
			ctx.nargs = ARRLEN(args1);

			int saved = dup(1);
			CHECK(saved >= 0);
			int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s1 = fresh_arena();
			OsFile out1 = os_read_file(&os, &s1, str_from_cstr(outpath_c));
			CHECK(err_ok(out1.err));
			CHECK(str_index_str(out1.text, S("indexed src/a.c"), 0x0) >= 0);
			CHECK(str_index_str(out1.text, S("indexed src/b.h"), 0x0) >= 0);
			CHECK(str_index_str(out1.text, S("files=2 indexed=2"), 0x0) >= 0);
		}
		{
			Arena s1 = fresh_arena();
			Str proj1 = str_dup(&s1, proj);
			Str cache1 = str_dup(&s1, cache);
			Str index_dir = sync_index_dir(&s1, cache1, proj1);
			Str seg_dir = path_join(&s1, index_dir, S("seg"));
			OsListing segs = os_listing(&os, &s1, seg_dir);
			CHECK(err_ok(segs.err));
			Size seg_count = 0;
			for (Size i = 0; i < segs.len; ++i) {
				if (str_match(segs.data[i].name, S(".seg"), STR_TAIL)) {
					seg_count++;
				}
			}
			CHECK(seg_count == 2);
		}
		/* sync writes the cached highlight keywords too */
		{
			Arena s1 = fresh_arena();
			Str proj1 = str_dup(&s1, proj);
			Str cache1 = str_dup(&s1, cache);
			Str index_dir = sync_index_dir(&s1, cache1, proj1);
			Str hl_path = path_join(&s1, index_dir, S("highlight.vim"));
			OsFile hl = os_read_file(&os, &s1, hl_path);
			CHECK(err_ok(hl.err));
			CHECK(str_index_str(hl.text, S("syn keyword dexterDefine B\n"), 0x0) >= 0);
			CHECK(str_index_str(hl.text, S("syn keyword dexterType "), 0x0) >= 0);
			CHECK(str_index_str(hl.text, S(" Point"), 0x0) >= 0);
			CHECK(str_index_str(hl.text, S("syn keyword dexterConstant "), 0x0) >= 0);
			CHECK(str_index_str(hl.text, S(" RED"), 0x0) >= 0);
			CHECK(str_index_str(hl.text, S(" a\n"), 0x0) < 0);
		}
		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/hl.txt", root);
		snprintf(hlerr_c, sizeof(hlerr_c), "%s/proj/hl.err", root);
		{
			Str args[] = { S("vim-highlight"), S("--root"), proj };
			CHECK(run_cmd(&os, proj, cache, str_from_cstr(outpath_c),
				str_from_cstr(hlerr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s1 = fresh_arena();
			OsFile out = os_read_file(&os, &s1, str_from_cstr(outpath_c));
			CHECK(err_ok(out.err));
			Str proj1 = str_dup(&s1, proj);
			Str cache1 = str_dup(&s1, cache);
			Str index_dir = sync_index_dir(&s1, cache1, proj1);
			Str hl_path = path_join(&s1, index_dir, S("highlight.vim"));
			Str want = str_cat(&s1, hl_path, S("\n"));
			check_str(out.text, want);
		}

		/* rerun -> skipped */
		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/out2.txt", root);
		{
			Arena s2 = fresh_arena();
			Str proj2 = str_dup(&s2, proj);
			Str cache2 = str_dup(&s2, cache);
			AppCtx ctx2 = {0};
			ctx2.mem = s2;
			ctx2.cwd = proj2;
			ctx2.env.XDG_CACHE_HOME = cache2;
			ctx2.ncpu = 1;
			Str args2[] = { S("sync"), S("--root"), proj2 };
			ctx2.args = args2;
			ctx2.nargs = ARRLEN(args2);
			int saved = dup(1);
			int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx2);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s2 = fresh_arena();
			OsFile out2 = os_read_file(&os, &s2, str_from_cstr(outpath_c));
			CHECK(err_ok(out2.err));
			CHECK(str_index_str(out2.text, S("skipped=2"), 0x0) >= 0);
			CHECK(str_index_str(out2.text, S("indexed=0"), 0x0) >= 0);
		}

		/* a removed highlight cache is regenerated even when nothing changed */
		{
			Arena s2 = fresh_arena();
			Str proj2 = str_dup(&s2, proj);
			Str cache2 = str_dup(&s2, cache);
			Str index_dir = sync_index_dir(&s2, cache2, proj2);
			Str hl_path = path_join(&s2, index_dir, S("highlight.vim"));
			CHECK(err_ok(os_unlink(&os, s2, hl_path)));
		}
		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/out2b.txt", root);
		{
			Str args[] = { S("sync"), S("--root"), proj };
			CHECK(run_cmd(&os, proj, cache, str_from_cstr(outpath_c),
				str_from_cstr(hlerr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s2 = fresh_arena();
			Str proj2 = str_dup(&s2, proj);
			Str cache2 = str_dup(&s2, cache);
			Str index_dir = sync_index_dir(&s2, cache2, proj2);
			Str hl_path = path_join(&s2, index_dir, S("highlight.vim"));
			OsStat hl = os_stat(&os, s2, hl_path);
			CHECK(err_ok(hl.err));
			CHECK(hl.kind == OS_FILE);
			OsFile out = os_read_file(&os, &s2, str_from_cstr(outpath_c));
			CHECK(err_ok(out.err));
			CHECK(str_index_str(out.text, S("indexed=0"), 0x0) >= 0);
		}

		/* change a.c */
		{
			int fd = open(a_c_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, "int a = 1;\n", 11) == 11);
			close(fd);
		}
		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/out3.txt", root);
		{
			Arena s3 = fresh_arena();
			Str proj3 = str_dup(&s3, proj);
			Str cache3 = str_dup(&s3, cache);
			AppCtx ctx3 = {0};
			ctx3.mem = s3;
			ctx3.cwd = proj3;
			ctx3.env.XDG_CACHE_HOME = cache3;
			ctx3.ncpu = 1;
			Str args3[] = { S("sync"), S("--root"), proj3 };
			ctx3.args = args3;
			ctx3.nargs = ARRLEN(args3);
			int saved = dup(1);
			int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx3);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s3 = fresh_arena();
			OsFile out3 = os_read_file(&os, &s3, str_from_cstr(outpath_c));
			CHECK(err_ok(out3.err));
			CHECK(str_index_str(out3.text, S("indexed=1"), 0x0) >= 0);
		}

		/* remove b.h */
		CHECK(unlink(b_h_path) == 0);
		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/out4.txt", root);
		{
			Arena s4 = fresh_arena();
			Str proj4 = str_dup(&s4, proj);
			Str cache4 = str_dup(&s4, cache);
			AppCtx ctx4 = {0};
			ctx4.mem = s4;
			ctx4.cwd = proj4;
			ctx4.env.XDG_CACHE_HOME = cache4;
			ctx4.ncpu = 1;
			Str args4[] = { S("sync"), S("--root"), proj4 };
			ctx4.args = args4;
			ctx4.nargs = ARRLEN(args4);
			int saved = dup(1);
			int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx4);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s4 = fresh_arena();
			OsFile out4 = os_read_file(&os, &s4, str_from_cstr(outpath_c));
			CHECK(err_ok(out4.err));
			CHECK(str_index_str(out4.text, S("removed=1"), 0x0) >= 0);
		}
		{
			Arena s4 = fresh_arena();
			Str proj4 = str_dup(&s4, proj);
			Str cache4 = str_dup(&s4, cache);
			Str index_dir = sync_index_dir(&s4, cache4, proj4);
			Str seg_dir = path_join(&s4, index_dir, S("seg"));
			OsListing segs2 = os_listing(&os, &s4, seg_dir);
			CHECK(err_ok(segs2.err));
			Size seg_count = 0;
			for (Size i = 0; i < segs2.len; ++i) {
				if (str_match(segs2.data[i].name, S(".seg"), STR_TAIL)) {
					seg_count++;
				}
			}
			CHECK(seg_count == 1);
		}
		/* a stale format marker wipes seg and rebuilds */
		{
			Arena s5 = fresh_arena();
			Str proj5 = str_dup(&s5, proj);
			Str cache5 = str_dup(&s5, cache);
			Str index_dir = sync_index_dir(&s5, cache5, proj5);
			Str fmt_path = path_join(&s5, index_dir, S("format"));
			Str seg_dir5 = path_join(&s5, index_dir, S("seg"));
			Str bogus = path_join(&s5, seg_dir5, S("BOGUSBOGUSBOGUS.seg"));
			OsFd mf = os_create(&os, s5, fmt_path);
			CHECK(err_ok(mf.err));
			CHECK(err_ok(os_write(&os, mf.fd, S("0\n").s, 2)));
			CHECK(err_ok(os_close(&os, mf.fd)));
			OsFd bf = os_create(&os, s5, bogus);
			CHECK(err_ok(bf.err));
			CHECK(err_ok(os_write(&os, bf.fd, S("junk").s, 4)));
			CHECK(err_ok(os_close(&os, bf.fd)));
		}
		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/out5.txt", root);
		{
			Arena s5 = fresh_arena();
			Str proj5 = str_dup(&s5, proj);
			Str cache5 = str_dup(&s5, cache);
			AppCtx ctx5 = {0};
			ctx5.mem = s5;
			ctx5.cwd = proj5;
			ctx5.env.XDG_CACHE_HOME = cache5;
			ctx5.ncpu = 1;
			Str args5[] = { S("sync"), S("--root"), proj5 };
			ctx5.args = args5;
			ctx5.nargs = ARRLEN(args5);
			int saved = dup(1);
			CHECK(saved >= 0);
			int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx5);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s5 = fresh_arena();
			OsFile out5 = os_read_file(&os, &s5, str_from_cstr(outpath_c));
			CHECK(err_ok(out5.err));
			CHECK(str_index_str(out5.text, S("files=1 indexed=1"), 0x0) >= 0);
			Str proj5 = str_dup(&s5, proj);
			Str cache5 = str_dup(&s5, cache);
			Str index_dir = sync_index_dir(&s5, cache5, proj5);
			Str seg_dir5 = path_join(&s5, index_dir, S("seg"));
			Str bogus = path_join(&s5, seg_dir5, S("BOGUSBOGUSBOGUS.seg"));
			CHECK(!err_ok(os_stat(&os, s5, bogus).err));
			Str fmt_path = path_join(&s5, index_dir, S("format"));
			OsFile fmt = os_read_file(&os, &s5, fmt_path);
			CHECK(err_ok(fmt.err));
			u8 hex[16];
			CHECK(str_eq(fmt.text, hex_u64(hex, SEG_FORMAT)));
		}

		/* quiet */
		snprintf(outpath_c, sizeof(outpath_c), "%s/proj/out6.txt", root);
		{
			Arena s6 = fresh_arena();
			Str proj6 = str_dup(&s6, proj);
			Str cache6 = str_dup(&s6, cache);
			AppCtx ctx6 = {0};
			ctx6.mem = s6;
			ctx6.cwd = proj6;
			ctx6.env.XDG_CACHE_HOME = cache6;
			ctx6.ncpu = 1;
			Str args6[] = { S("sync"), S("-q"), S("--root"), proj6 };
			ctx6.args = args6;
			ctx6.nargs = ARRLEN(args6);
			int saved = dup(1);
			int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx6);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s6 = fresh_arena();
			OsFile out6 = os_read_file(&os, &s6, str_from_cstr(outpath_c));
			CHECK(err_ok(out6.err));
			CHECK(out6.text.len == 0);
		}

		/* deleted-but-tracked source: git ls-files still lists it */
		{
			char gproj_c[ROOT_MAX + 64];
			char gcache_c[ROOT_MAX + 64];
			char gsrc_c[ROOT_MAX + 64];
			char ga_c[ROOT_MAX + 96];
			snprintf(gproj_c, sizeof(gproj_c), "%s/gproj", root);
			snprintf(gcache_c, sizeof(gcache_c), "%s/gcache", root);
			snprintf(gsrc_c, sizeof(gsrc_c), "%s/gproj/src", root);
			snprintf(ga_c, sizeof(ga_c), "%s/gproj/src/a.c", root);
			CHECK(mkdir(gproj_c, 0700) == 0);
			CHECK(mkdir(gsrc_c, 0700) == 0);
			CHECK(mkdir(gcache_c, 0700) == 0);
			{
				int fd = open(ga_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
				CHECK(fd >= 0);
				CHECK(write(fd, "int a;\n", 7) == 7);
				close(fd);
			}
			{
				Arena sg = fresh_arena();
				Str argv0[] = { S("git"), S("-C"), str_from_cstr(gproj_c), S("init"), S("-q") };
				OsSpawn sp = os_spawn(&os, &sg, argv0, ARRLEN(argv0));
				CHECK(err_ok(sp.err) && sp.status == 0);
				Str argv1[] = { S("git"), S("-C"), str_from_cstr(gproj_c), S("add"), S("src/a.c") };
				sp = os_spawn(&os, &sg, argv1, ARRLEN(argv1));
				CHECK(err_ok(sp.err) && sp.status == 0);
			}

			snprintf(outpath_c, sizeof(outpath_c), "%s/gproj/out1.txt", root);
			{
				Arena sg = fresh_arena();
				Str gproj = str_dup(&sg, str_from_cstr(gproj_c));
				Str gcache = str_dup(&sg, str_from_cstr(gcache_c));
				AppCtx ctx = {0};
				ctx.mem = sg; ctx.cwd = gproj; ctx.env.XDG_CACHE_HOME = gcache; ctx.ncpu = 1;
				Str args[] = { S("sync"), S("--root"), gproj };
				ctx.args = args; ctx.nargs = ARRLEN(args);
				int saved = dup(1);
				int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
				CHECK(outfd >= 0);
				CHECK(dup2(outfd, 1) >= 0);
				close(outfd);
				int status = dexter_run(&os, &ctx);
				fflush(stdout);
				CHECK(dup2(saved, 1) >= 0);
				close(saved);
				CHECK(status == 0);
			}

			CHECK(unlink(ga_c) == 0);

			snprintf(outpath_c, sizeof(outpath_c), "%s/gproj/out2.txt", root);
			{
				Arena sg = fresh_arena();
				Str gproj = str_dup(&sg, str_from_cstr(gproj_c));
				Str gcache = str_dup(&sg, str_from_cstr(gcache_c));
				AppCtx ctx = {0};
				ctx.mem = sg; ctx.cwd = gproj; ctx.env.XDG_CACHE_HOME = gcache; ctx.ncpu = 1;
				Str args[] = { S("sync"), S("--root"), gproj };
				ctx.args = args; ctx.nargs = ARRLEN(args);
				int saved = dup(1);
				int outfd = open(outpath_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
				CHECK(outfd >= 0);
				CHECK(dup2(outfd, 1) >= 0);
				close(outfd);
				int status = dexter_run(&os, &ctx);
				fflush(stdout);
				CHECK(dup2(saved, 1) >= 0);
				close(saved);
				CHECK(status == 0);
			}
			{
				Arena sg = fresh_arena();
				OsFile out = os_read_file(&os, &sg, str_from_cstr(outpath_c));
				CHECK(err_ok(out.err));
				CHECK(str_index_str(out.text, S("errors=0"), 0x0) >= 0);
				CHECK(str_index_str(out.text, S("removed=1"), 0x0) >= 0);

				Str gproj = str_dup(&sg, str_from_cstr(gproj_c));
				Str gcache = str_dup(&sg, str_from_cstr(gcache_c));
				Str index_dir = sync_index_dir(&sg, gcache, gproj);
				Str seg_dir = path_join(&sg, index_dir, S("seg"));
				OsListing segs = os_listing(&os, &sg, seg_dir);
				CHECK(err_ok(segs.err));
				Size seg_count = 0;
				for (Size i = 0; i < segs.len; ++i) {
					if (str_match(segs.data[i].name, S(".seg"), STR_TAIL)) {
						seg_count++;
					}
				}
				CHECK(seg_count == 0);
			}
		}
	}

	// end-to-end refs: a query reads the segments, answers and writes nothing
	{
		char rproj_c[ROOT_MAX + 32];
		char rcache_c[ROOT_MAX + 32];
		char rcache2_c[ROOT_MAX + 32];
		char rmain_c[ROOT_MAX + 64];
		char rextra_c[ROOT_MAX + 64];
		char rout_c[ROOT_MAX + 64];
		char rerr_c[ROOT_MAX + 64];
		char rooteq_c[ROOT_MAX + 64];
		snprintf(rproj_c, sizeof(rproj_c), "%s/rproj", root);
		snprintf(rcache_c, sizeof(rcache_c), "%s/rcache", root);
		snprintf(rcache2_c, sizeof(rcache2_c), "%s/rcache2", root);
		snprintf(rmain_c, sizeof(rmain_c), "%s/rproj/main.c", root);
		snprintf(rextra_c, sizeof(rextra_c), "%s/rproj/extra.c", root);
		snprintf(rooteq_c, sizeof(rooteq_c), "--root=%s", rproj_c);
		CHECK(mkdir(rproj_c, 0700) == 0);
		CHECK(mkdir(rcache_c, 0700) == 0);
		CHECK(mkdir(rcache2_c, 0700) == 0);
		{
			const char src[] =
				"static int add(int x, int y) { return x + y; }\n"
				"int main(void) { return add(1, 2); }\n";
			int fd = open(rmain_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, src, SIZEOF(src) - 1) == SIZEOF(src) - 1);
			close(fd);
		}
		{
			const char src[] =
				"int add(int x, int y);\n"
				"int twice(int x) { return add(x, x); }\n"
				"int proto_only(int y);\n"
				"int never_called(void) { return 0; }\n"
				"#define ADD(a, b) ((a) + (b))\n"
				"int use_it(int x, int y) { return ADD(x, y); }\n";
			int fd = open(rextra_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, src, SIZEOF(src) - 1) == SIZEOF(src) - 1);
			close(fd);
		}
		Str rproj = str_from_cstr(rproj_c);
		Str rcache = str_from_cstr(rcache_c);
		Str rcache2 = str_from_cstr(rcache2_c); // empty: no index under any root

		/* sync it, then drop the lock: refs must not recreate it */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/out.txt", root);
		{
			Arena s1 = fresh_arena();
			Str proj1 = str_dup(&s1, rproj);
			Str cache1 = str_dup(&s1, rcache);
			AppCtx ctx = {0};
			ctx.mem = s1;
			ctx.cwd = proj1;
			ctx.env.XDG_CACHE_HOME = cache1;
			ctx.ncpu = 1;
			Str args1[] = { S("sync"), S("--root"), proj1 };
			ctx.args = args1;
			ctx.nargs = ARRLEN(args1);
			int saved = dup(1);
			CHECK(saved >= 0);
			int outfd = open(rout_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s1 = fresh_arena();
			Str cache1 = str_dup(&s1, rcache);
			Str proj1 = str_dup(&s1, rproj);
			Str index_dir = sync_index_dir(&s1, cache1, proj1);
			Str lock_path = path_join(&s1, index_dir, S("lock"));
			CHECK(err_ok(os_unlink(&os, s1, lock_path)));
		}

		/* both the definition and the call, absolute and in listing order */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/refs.txt", root);
		{
			Arena s2 = fresh_arena();
			Str cwd2 = str_dup(&s2, rproj);
			Str cache2 = str_dup(&s2, rcache);
			AppCtx ctx = {0};
			ctx.mem = s2;
			ctx.cwd = cwd2; // no .git above the temp dir: the root falls back to the cwd
			ctx.env.XDG_CACHE_HOME = cache2;
			ctx.ncpu = 1;
			Str args2[] = { S("refs"), S("add") };
			ctx.args = args2;
			ctx.nargs = ARRLEN(args2);
			int saved = dup(1);
			CHECK(saved >= 0);
			int outfd = open(rout_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s2 = fresh_arena();
			OsFile hits = os_read_file(&os, &s2, str_from_cstr(rout_c));
			CHECK(err_ok(hits.err));
			char want_c[ROOT_MAX + 64];
			snprintf(want_c, sizeof(want_c), "%s/rproj/main.c:1:", root);
			CHECK(str_index_str(hits.text, str_from_cstr(want_c), 0x0) >= 0);
			CHECK(str_index_str(hits.text,
				S("static int add(int x, int y) { return x + y; }"), 0x0) >= 0);
			snprintf(want_c, sizeof(want_c), "%s/rproj/main.c:2:", root);
			CHECK(str_index_str(hits.text, str_from_cstr(want_c), 0x0) >= 0);
			CHECK(str_index_str(hits.text,
				S("int main(void) { return add(1, 2); }"), 0x0) >= 0);
			Str cache2 = str_dup(&s2, rcache);
			Str proj2 = str_dup(&s2, rproj);
			Str index_dir = sync_index_dir(&s2, cache2, proj2);
			Str lock_path = path_join(&s2, index_dir, S("lock"));
			CHECK(!err_ok(os_stat(&os, s2, lock_path).err));
		}

		/* no such name: an empty result is not an error */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/none.txt", root);
		{
			Arena s3 = fresh_arena();
			Str cwd3 = str_dup(&s3, rproj);
			Str cache3 = str_dup(&s3, rcache);
			AppCtx ctx = {0};
			ctx.mem = s3;
			ctx.cwd = cwd3;
			ctx.env.XDG_CACHE_HOME = cache3;
			ctx.ncpu = 1;
			Str args3[] = { S("refs"), S("nosuchname") };
			ctx.args = args3;
			ctx.nargs = ARRLEN(args3);
			int saved = dup(1);
			CHECK(saved >= 0);
			int outfd = open(rout_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx);
			fflush(stdout);
			CHECK(dup2(saved, 1) >= 0);
			close(saved);
			CHECK(status == 0);
		}
		{
			Arena s3 = fresh_arena();
			OsFile no_hits = os_read_file(&os, &s3, str_from_cstr(rout_c));
			CHECK(err_ok(no_hits.err));
			CHECK(no_hits.text.len == 0);
		}

		/* def is definitions only, callers call sites only: the same read path as
		   refs, over the record's attribute byte */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/def.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/def.err", root);
		{
			Str args[] = { S("def"), S("add") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(line_count(got.text) == 1); // the definition, not the prototype
			CHECK(str_index_str(got.text, S("main.c:1:"), 0x0) >= 0);
			CHECK(str_index_str(got.text,
				S("static int add(int x, int y) { return x + y; }"), 0x0) >= 0);
			CHECK(str_index_str(got.text, S("extra.c"), 0x0) < 0);
			OsFile note = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(note.text.len == 0);
		}

		/* callers: the two call sites, not the definition and not the prototype */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/callers.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/callers.err", root);
		{
			Str args[] = { S("callers"), S("add") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(line_count(got.text) == 2);
			CHECK(str_index_str(got.text, S("main.c:2:"), 0x0) >= 0);
			CHECK(str_index_str(got.text, S("extra.c:2:"), 0x0) >= 0);
			OsFile note = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(note.text.len == 0);
		}

		/* refs still lists every occurrence: definition, prototype and calls */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/all.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/all.err", root);
		{
			Str args[] = { S("refs"), S("add") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(line_count(got.text) == 4);
			CHECK(str_index_str(got.text, S("extra.c:1:"), 0x0) >= 0);
			CHECK(str_index_str(got.text, S("main.c:2:"), 0x0) >= 0);
			OsFile note = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(note.text.len == 0);
		}

		/* only declared, and defined but never called: an empty answer, exit 0 */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/decl.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/decl.err", root);
		{
			Str d[] = { S("def"), S("proto_only") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), d, ARRLEN(d)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(got.text.len == 0);
			OsFile note = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(note.text.len == 0);
		}
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/uncalled.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/uncalled.err", root);
		{
			Str c[] = { S("callers"), S("never_called") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), c, ARRLEN(c)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(got.text.len == 0);
			OsFile note = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(note.text.len == 0);
		}

		/* --root reaches an index the cwd walk-up cannot, and without it the
		   query still says there is no index */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/root.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/root.err", root);
		{
			Str args[] = { S("refs"), S("--root"), rproj, S("add") };
			CHECK(run_cmd(&os, str_from_cstr(root), rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(str_index_str(got.text, S("main.c:1:"), 0x0) >= 0);
		}
		/* the other two spellings of the option: --root=DIR, and `--` ending the
		   options so a NAME that looks like one is still a NAME */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/rooteq.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/rooteq.err", root);
		{
			Str args[] = { S("refs"), str_from_cstr(rooteq_c), S("add") };
			CHECK(run_cmd(&os, str_from_cstr(root), rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(str_index_str(got.text, S("main.c:1:"), 0x0) >= 0);
		}
		{
			Str args[] = { S("def"), S("--"), S("add") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rout_c));
			CHECK(err_ok(got.err));
			CHECK(line_count(got.text) == 1);
		}
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/noroot.err", root);
		{
			Str args[] = { S("def"), S("add") };
			CHECK(run_cmd(&os, str_from_cstr(root), rcache2, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 1);
		}
		{
			Arena s = fresh_arena();
			OsFile got = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(err_ok(got.err));
			CHECK(str_index_str(got.text, S("dexter: no index for "), 0x0) >= 0);
		}

		/* an unknown option and an extra argument: exit 2 and say why */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/opt.out", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/opt.err", root);
		{
			Str bad[] = { S("refs"), S("--bogus"), S("add") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), bad, ARRLEN(bad)) == 2);
		}
		{
			Arena s = fresh_arena();
			OsFile msg = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(err_ok(msg.err));
			check_str(msg.text, S("dexter: option `--bogus`: unknown flag\n"));
		}
		{
			Str extra[] = { S("callers"), S("add"), S("extra") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), extra, ARRLEN(extra)) == 2);
		}
		{
			Arena s = fresh_arena();
			OsFile msg = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(err_ok(msg.err));
			check_str(msg.text, S("dexter: callers needs one NAME\n"));
		}
		{
			Str bare[] = { S("refs"), S("add"), S("--root") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), bare, ARRLEN(bare)) == 2);
			Arena s = fresh_arena();
			OsFile msg = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(err_ok(msg.err));
			check_str(msg.text, S("dexter: refs needs one NAME\n"));
		}
		{
			Str novalue[] = { S("refs"), S("--root") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), novalue, ARRLEN(novalue)) == 2);
			Arena s = fresh_arena();
			OsFile msg = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(err_ok(msg.err));
			check_str(msg.text, S("dexter: option `--root`: requires an argument\n"));
		}

		/* a damaged segment: one out-of-date line on stderr, no hits, exit 0 */
		{
			Arena s = fresh_arena();
			Str cache1 = str_dup(&s, rcache);
			Str proj1 = str_dup(&s, rproj);
			Str index_dir = sync_index_dir(&s, cache1, proj1);
			Str seg_dir = path_join(&s, index_dir, S("seg"));
			OsListing segs = os_listing(&os, &s, seg_dir);
			CHECK(err_ok(segs.err));
			// damage only main.c's segment: the first record's attr byte outside
			// the attribute set, its name table intact
			bool damaged = false;
			for (Size i = 0; i < segs.len; ++i) {
				if (!str_match(segs.data[i].name, S(".seg"), STR_TAIL)) {
					continue;
				}
				Arena tmp = s;
				Str seg_path = path_join(&tmp, seg_dir, segs.data[i].name);
				OsFile seg = os_read_file(&os, &tmp, seg_path);
				CHECK(err_ok(seg.err));
				SegHead h = segment_head(seg.text);
				CHECK(h.ok);
				if (!str_eq(h.path, S("main.c"))) {
					continue;
				}
				Size recs = SEG_HEADER_LEN + h.path.len + h.names_bytes
					+ CAST(Size, h.name_count) * SIZEOF(i32);
				CHECK(h.rec_count > 0 && recs + SEG_REC_LEN <= seg.text.len);
				seg.text.s[recs + 11] = 8;
				{
					int fd = open(cstr(seg_path), O_WRONLY | O_TRUNC | O_CLOEXEC);
					CHECK(fd >= 0);
					CHECK(write(fd, seg.text.s, CAST(size_t, seg.text.len)) == seg.text.len);
					close(fd);
				}
				damaged = true;
			}
			CHECK(damaged);
		}
		/* an attr outside the set makes its segment unusable, not a silent miss:
		   main.c drops out whole while extra.c still answers */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/badattr.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/badattr.err", root);
		{
			Str args[] = { S("refs"), S("add") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
			Arena s5 = fresh_arena();
			OsFile hits = os_read_file(&os, &s5, str_from_cstr(rout_c));
			CHECK(err_ok(hits.err));
			CHECK(line_count(hits.text) == 2); // only extra.c's two hits
			CHECK(str_index_str(hits.text, S("main.c"), 0x0) < 0);
			OsFile note = os_read_file(&os, &s5, str_from_cstr(rerr_c));
			CHECK(err_ok(note.err));
			check_str(note.text, S("dexter: index out of date (run dexter sync)\n"));
		}

		/* and a name table whose offsets all point outside the blob */
		{
			Arena s = fresh_arena();
			Str cache1 = str_dup(&s, rcache);
			Str proj1 = str_dup(&s, rproj);
			Str index_dir = sync_index_dir(&s, cache1, proj1);
			Str seg_dir = path_join(&s, index_dir, S("seg"));
			OsListing segs = os_listing(&os, &s, seg_dir);
			CHECK(err_ok(segs.err));
			bool damaged = false;
			for (Size i = 0; i < segs.len; ++i) {
				if (!str_match(segs.data[i].name, S(".seg"), STR_TAIL)) {
					continue;
				}
				Arena tmp = s;
				Str seg_path = path_join(&tmp, seg_dir, segs.data[i].name);
				OsFile seg = os_read_file(&os, &tmp, seg_path);
				CHECK(err_ok(seg.err));
				SegHead h = segment_head(seg.text);
				CHECK(h.ok);
				if (!str_eq(h.path, S("extra.c"))) { // where proto_only lives
					continue;
				}
				Size off = SEG_HEADER_LEN + h.path.len + h.names_bytes;
				Size n = CAST(Size, h.name_count) * SIZEOF(i32);
				CHECK(off + n <= seg.text.len);
				for (Size j = 0; j < n; ++j) {
					seg.text.s[off + j] = 0xff;
				}
				{
					int fd = open(cstr(seg_path), O_WRONLY | O_TRUNC | O_CLOEXEC);
					CHECK(fd >= 0);
					CHECK(write(fd, seg.text.s, CAST(size_t, seg.text.len)) == seg.text.len);
					close(fd);
				}
				damaged = true;
			}
			CHECK(damaged);
		}
		/* the damaged segment answers nothing and says why, exit 0 */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/damaged.txt", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/rproj/damaged.err", root);
		{
			Str args[] = { S("refs"), S("proto_only") };
			CHECK(run_cmd(&os, rproj, rcache, str_from_cstr(rout_c),
				str_from_cstr(rerr_c), args, ARRLEN(args)) == 0);
			Arena s5 = fresh_arena();
			OsFile hits = os_read_file(&os, &s5, str_from_cstr(rout_c));
			CHECK(err_ok(hits.err));
			CHECK(hits.text.len == 0);
			OsFile note = os_read_file(&os, &s5, str_from_cstr(rerr_c));
			CHECK(err_ok(note.err));
			check_str(note.text, S("dexter: index out of date (run dexter sync)\n"));
		}

		/* no index at all: exit 1, and the message says what to run */
		{
			char nproj_c[ROOT_MAX + 32];
			char ncache_c[ROOT_MAX + 32];
			snprintf(nproj_c, sizeof(nproj_c), "%s/nproj", root);
			snprintf(ncache_c, sizeof(ncache_c), "%s/ncache", root);
			CHECK(mkdir(nproj_c, 0700) == 0);
			CHECK(mkdir(ncache_c, 0700) == 0);
			snprintf(rout_c, sizeof(rout_c), "%s/nproj/out.txt", root);
			snprintf(rerr_c, sizeof(rerr_c), "%s/nproj/err.txt", root);
			Arena s6 = fresh_arena();
			Str cwd6 = str_dup(&s6, str_from_cstr(nproj_c));
			Str cache6 = str_dup(&s6, str_from_cstr(ncache_c));
			AppCtx ctx = {0};
			ctx.mem = s6;
			ctx.cwd = cwd6;
			ctx.env.XDG_CACHE_HOME = cache6;
			ctx.ncpu = 1;
			Str args6[] = { S("refs"), S("add") };
			ctx.args = args6;
			ctx.nargs = ARRLEN(args6);
			capture2(str_dup(&s6, str_from_cstr(rout_c)), str_dup(&s6, str_from_cstr(rerr_c)));
			CHECK(dexter_run(&os, &ctx) == 1);
			capture_end();
			Arena s7 = fresh_arena();
			OsFile msg = os_read_file(&os, &s7, str_from_cstr(rerr_c));
			CHECK(err_ok(msg.err));
			CHECK(str_index_str(msg.text, S("dexter: no index for "), 0x0) >= 0);

			/* vim-highlight without an index: exit 1, empty stdout */
			snprintf(rout_c, sizeof(rout_c), "%s/nproj/hl.txt", root);
			snprintf(rerr_c, sizeof(rerr_c), "%s/nproj/hl.err", root);
			{
				Str args[] = { S("vim-highlight"), S("--root"), str_from_cstr(nproj_c) };
				CHECK(run_cmd(&os, str_from_cstr(root), str_from_cstr(ncache_c),
					str_from_cstr(rout_c), str_from_cstr(rerr_c), args, ARRLEN(args)) == 1);
			}
			{
				Arena s8 = fresh_arena();
				OsFile out = os_read_file(&os, &s8, str_from_cstr(rout_c));
				CHECK(err_ok(out.err));
				CHECK(out.text.len == 0);
				OsFile msg2 = os_read_file(&os, &s8, str_from_cstr(rerr_c));
				CHECK(err_ok(msg2.err));
				CHECK(str_index_str(msg2.text, S("dexter: no index for "), 0x0) >= 0);
			}
		}

		/* no NAME: exit 2 with its message on stderr, both captured here */
		snprintf(rout_c, sizeof(rout_c), "%s/rproj/usage.txt", root);
		{
			Arena s4 = fresh_arena();
			AppCtx ctx = {0};
			ctx.mem = s4;
			ctx.env.XDG_CACHE_HOME = rcache;
			ctx.ncpu = 1;
			Str args4[] = { S("refs") };
			ctx.args = args4;
			ctx.nargs = ARRLEN(args4);
			int saved_out = dup(1);
			int saved_err = dup(2);
			CHECK(saved_out >= 0 && saved_err >= 0);
			int outfd = open(rout_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(outfd >= 0);
			CHECK(dup2(outfd, 1) >= 0);
			CHECK(dup2(outfd, 2) >= 0);
			close(outfd);
			int status = dexter_run(&os, &ctx);
			fflush(stdout);
			fflush(stderr);
			CHECK(dup2(saved_out, 1) >= 0);
			CHECK(dup2(saved_err, 2) >= 0);
			close(saved_out);
			close(saved_err);
			CHECK(status == 2);
		}
		{
			Arena s4 = fresh_arena();
			OsFile msg = os_read_file(&os, &s4, str_from_cstr(rout_c));
			CHECK(err_ok(msg.err));
			check_str(msg.text, S("dexter: refs needs one NAME\n"));
		}
	}


	// relative cache base is a hard error
	{
		char rproj_c[ROOT_MAX + 32];
		char rout_c[ROOT_MAX + 64];
		char rerr_c[ROOT_MAX + 64];
		snprintf(rproj_c, sizeof(rproj_c), "%s/relcacheproj", root);
		snprintf(rout_c, sizeof(rout_c), "%s/relcache.out", root);
		snprintf(rerr_c, sizeof(rerr_c), "%s/relcache.err", root);
		CHECK(mkdir(rproj_c, 0700) == 0);
		{
			Str args[] = { S("sync"), S("--root"), str_from_cstr(rproj_c) };
			CHECK(run_cmd(&os, str_from_cstr(rproj_c), S("relcache"),
				str_from_cstr(rout_c), str_from_cstr(rerr_c), args, ARRLEN(args)) == 1);
		}
		{
			Arena s = fresh_arena();
			OsFile msg = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(err_ok(msg.err));
			check_str(msg.text, S("dexter: cache directory must be an absolute path\n"));
		}
		{
			Arena s = fresh_arena();
			AppCtx ctx = {0};
			ctx.mem = s;
			ctx.cwd = str_dup(&s, str_from_cstr(rproj_c));
			ctx.env.HOME = S("relhome");
			ctx.ncpu = 1;
			Str args[] = { S("sync"), S("--root"), str_dup(&s, str_from_cstr(rproj_c)) };
			ctx.args = args;
			ctx.nargs = ARRLEN(args);
			capture2(str_dup(&s, str_from_cstr(rout_c)), str_dup(&s, str_from_cstr(rerr_c)));
			CHECK(dexter_run(&os, &ctx) == 1);
			capture_end();
		}
		{
			Arena s = fresh_arena();
			OsFile msg = os_read_file(&os, &s, str_from_cstr(rerr_c));
			CHECK(err_ok(msg.err));
			check_str(msg.text, S("dexter: cache directory must be an absolute path\n"));
		}
		rmdir(rproj_c);
	}

	// --path: walk-up start (file or dir), --root wins
	{
		char pproj_c[ROOT_MAX + 32];
		char psrc_c[ROOT_MAX + 64];
		char pfile_c[ROOT_MAX + 96];
		char pother_c[ROOT_MAX + 32];
		char pother_file_c[ROOT_MAX + 64];
		char pcache_c[ROOT_MAX + 32];
		char pout_c[ROOT_MAX + 64];
		char perr_c[ROOT_MAX + 64];
		snprintf(pproj_c, sizeof(pproj_c), "%s/pproj", root);
		snprintf(psrc_c, sizeof(psrc_c), "%s/pproj/src", root);
		snprintf(pfile_c, sizeof(pfile_c), "%s/pproj/src/a.c", root);
		snprintf(pother_c, sizeof(pother_c), "%s/pother", root);
		snprintf(pother_file_c, sizeof(pother_file_c), "%s/pother/b.c", root);
		snprintf(pcache_c, sizeof(pcache_c), "%s/pcache", root);
		snprintf(pout_c, sizeof(pout_c), "%s/ppath.out", root);
		snprintf(perr_c, sizeof(perr_c), "%s/ppath.err", root);
		CHECK(mkdir(pproj_c, 0700) == 0);
		CHECK(mkdir(psrc_c, 0700) == 0);
		CHECK(mkdir(pother_c, 0700) == 0);
		CHECK(mkdir(pcache_c, 0700) == 0);
		{
			char git_c[ROOT_MAX + 64];
			snprintf(git_c, sizeof(git_c), "%s/pproj/.git", root);
			CHECK(mkdir(git_c, 0700) == 0);
		}
		{
			int fd = open(pfile_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, "int foo(void) { return 0; }\n", 28) == 28);
			close(fd);
		}
		{
			int fd = open(pother_file_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, "int bar(void) { return 1; }\n", 28) == 28);
			close(fd);
		}

		/* --path <file> discovers root by walking up from file's parent */
		{
			Str args[] = { S("sync"), S("--path"), str_from_cstr(pfile_c) };
			CHECK(run_cmd(&os, str_from_cstr(root), str_from_cstr(pcache_c),
				str_from_cstr(pout_c), str_from_cstr(perr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile out = os_read_file(&os, &s, str_from_cstr(pout_c));
			CHECK(err_ok(out.err));
			CHECK(str_index_str(out.text, S("files=1 indexed=1"), 0x0) >= 0);
		}
		{
			Str args[] = { S("refs"), S("--path"), str_from_cstr(pfile_c), S("foo") };
			CHECK(run_cmd(&os, str_from_cstr(root), str_from_cstr(pcache_c),
				str_from_cstr(pout_c), str_from_cstr(perr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile out = os_read_file(&os, &s, str_from_cstr(pout_c));
			CHECK(err_ok(out.err));
			CHECK(str_index_str(out.text, S("src/a.c:1:"), 0x0) >= 0);
		}

		/* --path <dir> works */
		{
			Str args[] = { S("refs"), S("--path"), str_from_cstr(psrc_c), S("foo") };
			CHECK(run_cmd(&os, str_from_cstr(root), str_from_cstr(pcache_c),
				str_from_cstr(pout_c), str_from_cstr(perr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile out = os_read_file(&os, &s, str_from_cstr(pout_c));
			CHECK(err_ok(out.err));
			CHECK(str_index_str(out.text, S("src/a.c:1:"), 0x0) >= 0);
		}

		/* relative --path resolved against cwd */
		{
			Str args[] = { S("refs"), S("--path"), S("src/a.c"), S("foo") };
			CHECK(run_cmd(&os, str_from_cstr(pproj_c), str_from_cstr(pcache_c),
				str_from_cstr(pout_c), str_from_cstr(perr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile out = os_read_file(&os, &s, str_from_cstr(pout_c));
			CHECK(err_ok(out.err));
			CHECK(str_index_str(out.text, S("src/a.c:1:"), 0x0) >= 0);
		}

		/* --root wins over --path */
		{
			Str args[] = { S("refs"), S("--root"), str_from_cstr(pproj_c),
				S("--path"), str_from_cstr(pother_file_c), S("foo") };
			CHECK(run_cmd(&os, str_from_cstr(root), str_from_cstr(pcache_c),
				str_from_cstr(pout_c), str_from_cstr(perr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile out = os_read_file(&os, &s, str_from_cstr(pout_c));
			CHECK(err_ok(out.err));
			CHECK(str_index_str(out.text, S("src/a.c:1:"), 0x0) >= 0);
			CHECK(str_index_str(out.text, S("pother"), 0x0) < 0);
		}

		/* missing file falls back to parent dir walk-up */
		{
			char missing_c[ROOT_MAX + 96];
			snprintf(missing_c, sizeof(missing_c), "%s/pproj/src/nope.c", root);
			Str args[] = { S("refs"), S("--path"), str_from_cstr(missing_c), S("foo") };
			CHECK(run_cmd(&os, str_from_cstr(root), str_from_cstr(pcache_c),
				str_from_cstr(pout_c), str_from_cstr(perr_c), args, ARRLEN(args)) == 0);
		}
		{
			Arena s = fresh_arena();
			OsFile out = os_read_file(&os, &s, str_from_cstr(pout_c));
			CHECK(err_ok(out.err));
			CHECK(str_index_str(out.text, S("src/a.c:1:"), 0x0) >= 0);
		}

		{
			char git_c[ROOT_MAX + 64];
			snprintf(git_c, sizeof(git_c), "%s/pproj/.git", root);
			rmdir(git_c);
		}
		os_unlink(&os, a, str_from_cstr(pfile_c));
		os_unlink(&os, a, str_from_cstr(pother_file_c));
		rmdir(psrc_c);
		rmdir(pproj_c);
		rmdir(pother_c);
		/* pcache_c may contain index files; leave for temp-root cleanup */
		(void)pcache_c;
	}

	// clean up what the cases made, then the directory itself
	os_unlink(&os, a, empty);
	os_unlink(&os, a, big);
	os_unlink(&os, a, fifo);
	os_unlink(&os, a, link);
	rmdir(cstr(subdir));
	rmdir(cstr(dir));
	rmdir(root);
	return test_result("posix-test");
}
