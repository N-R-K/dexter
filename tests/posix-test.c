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
	OsErr r = os_mkdir(&os, a, dir);
	CHECK(r.ok);
	CHECK(r.err.s == NULL);
	r = os_mkdir(&os, a, dir);
	CHECK(r.ok);
	OsStat st = os_stat(&os, a, dir);
	CHECK(st.ok);
	CHECK(st.kind == OS_DIR);

	// a missing parent is an error with a clause
	r = os_mkdir(&os, a, missing);
	CHECK(!r.ok);
	CHECK(r.err.s != NULL);
	CHECK(r.err.len > 0);

	// write, read back, stat
	OsFd f = os_create(&os, a, file);
	CHECK(f.ok);
	Str hello = S("hello\n");
	CHECK(os_write(&os, f.fd, hello.s, hello.len).ok);
	CHECK(os_close(&os, f.fd).ok);
	OsFile back = os_read_file(&os, &a, file);
	CHECK(back.ok);
	check_str(back.text, hello);
	st = os_stat(&os, a, file);
	CHECK(st.ok);
	CHECK(st.kind == OS_FILE);
	CHECK(st.size == 6);
	CHECK(st.mtime_ns > 0);

	// a non-directory already at the path is an error
	r = os_mkdir(&os, a, file);
	CHECK(!r.ok);
	CHECK(r.err.s != NULL);

	// an empty file is not an error, a directory is not a file
	OsFd e = os_create(&os, a, empty);
	CHECK(e.ok);
	CHECK(os_close(&os, e.fd).ok);
	OsFile none = os_read_file(&os, &a, empty);
	CHECK(none.ok);
	CHECK(none.text.len == 0);
	OsFile unreadable = os_read_file(&os, &a, dir);
	CHECK(!unreadable.ok);
	CHECK(unreadable.err.s != NULL);

	r = os_mkdir(&os, a, subdir);
	CHECK(r.ok);

	// one level, "." and ".." gone, kinds right
	OsListing ls = os_listing(&os, &a, dir);
	CHECK(ls.ok);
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
	CHECK(!no_dir.ok);
	CHECK(no_dir.err.len > 0);

	// a FIFO must not block the open, and is not a file
	CHECK(mkfifo(cstr(fifo), 0600) == 0);
	OsFile blocked = os_read_file(&os, &a, fifo);
	CHECK(!blocked.ok);
	CHECK(blocked.err.len > 0);

	// a file bigger than the arena's free space is an error, never oom()
	OsFd b = os_create(&os, a, big);
	CHECK(b.ok);
	CHECK(ftruncate(CAST(int, b.fd), 8192) == 0);
	CHECK(os_close(&os, b.fd).ok);
	Arena small = arena_create(small_mem, SIZEOF(small_mem));
	OsFile huge = os_read_file(&os, &small, big);
	CHECK(!huge.ok);
	CHECK(huge.err.len > 0);

	// lstat: a symlink is an other, not what it points at
	CHECK(symlink("empty", cstr(link)) == 0);
	st = os_stat(&os, a, link);
	CHECK(st.ok);
	CHECK(st.kind == OS_OTHER);

	// rename replaces the target and the source is gone
	OsFd o = os_create(&os, a, other);
	CHECK(o.ok);
	CHECK(os_write(&os, o.fd, S("old\n").s, 4).ok);
	CHECK(os_close(&os, o.fd).ok);
	r = os_rename(&os, a, file, other);
	CHECK(r.ok);
	OsFile moved = os_read_file(&os, &a, other);
	CHECK(moved.ok);
	check_str(moved.text, hello);
	CHECK(!os_read_file(&os, &a, file).ok);

	// unlink removes, and a read afterwards fails with a clause
	r = os_unlink(&os, a, other);
	CHECK(r.ok);
	OsFile gone = os_read_file(&os, &a, other);
	CHECK(!gone.ok);
	CHECK(gone.err.len > 0);

	// writing to a closed fd fails: this is what Out's sticky err rides on
	OsErr w = os_write(&os, f.fd, hello.s, hello.len);
	CHECK(!w.ok);
	CHECK(w.err.len > 0);

	// os_spawn captures stdout and reports exit status
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("printf 'a\\nb\\n'") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(sp.ok);
		CHECK(sp.status == 0);
		check_str(sp.out, S("a\nb\n"));
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("seq 1 2000") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(sp.ok);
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
		CHECK(!sp.ok);
		CHECK(sp.err.len > 0);
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("sh"), S("-c"), S("exit 3") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(sp.ok);
		CHECK(sp.status == 3);
	}
	{
		Arena s = fresh_arena();
		Str argv[] = { S("/no/such/command-definitely") };
		OsSpawn sp = os_spawn(&os, &s, argv, ARRLEN(argv));
		CHECK(!sp.ok);
	}

	// os_lock: busy then relock after close
	{
		Arena s = fresh_arena();
		Str lock_path = under(&s, "dir/lock");
		OsLock l1 = os_lock(&os, s, lock_path);
		CHECK(l1.code == OS_LOCK_OK);
		OsLock l2 = os_lock(&os, s, lock_path);
		CHECK(l2.code == OS_LOCK_BUSY);
		CHECK(os_close(&os, l1.fd).ok);
		OsLock l3 = os_lock(&os, s, lock_path);
		CHECK(l3.code == OS_LOCK_OK);
		CHECK(os_close(&os, l3.fd).ok);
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
			int fd = open(b_h_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			CHECK(fd >= 0);
			CHECK(write(fd, "#define B 1\n", 12) == 12);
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
			CHECK(out1.ok);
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
			CHECK(segs.ok);
			Size seg_count = 0;
			for (Size i = 0; i < segs.len; ++i) {
				if (str_match(segs.data[i].name, S(".seg"), STR_TAIL)) {
					seg_count++;
				}
			}
			CHECK(seg_count == 2);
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
			CHECK(out2.ok);
			CHECK(str_index_str(out2.text, S("skipped=2"), 0x0) >= 0);
			CHECK(str_index_str(out2.text, S("indexed=0"), 0x0) >= 0);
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
			CHECK(out3.ok);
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
			CHECK(out4.ok);
			CHECK(str_index_str(out4.text, S("removed=1"), 0x0) >= 0);
		}
		{
			Arena s4 = fresh_arena();
			Str proj4 = str_dup(&s4, proj);
			Str cache4 = str_dup(&s4, cache);
			Str index_dir = sync_index_dir(&s4, cache4, proj4);
			Str seg_dir = path_join(&s4, index_dir, S("seg"));
			OsListing segs2 = os_listing(&os, &s4, seg_dir);
			CHECK(segs2.ok);
			Size seg_count = 0;
			for (Size i = 0; i < segs2.len; ++i) {
				if (str_match(segs2.data[i].name, S(".seg"), STR_TAIL)) {
					seg_count++;
				}
			}
			CHECK(seg_count == 1);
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
			CHECK(out6.ok);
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
				CHECK(sp.ok && sp.status == 0);
				Str argv1[] = { S("git"), S("-C"), str_from_cstr(gproj_c), S("add"), S("src/a.c") };
				sp = os_spawn(&os, &sg, argv1, ARRLEN(argv1));
				CHECK(sp.ok && sp.status == 0);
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
				CHECK(out.ok);
				CHECK(str_index_str(out.text, S("errors=0"), 0x0) >= 0);
				CHECK(str_index_str(out.text, S("removed=1"), 0x0) >= 0);

				Str gproj = str_dup(&sg, str_from_cstr(gproj_c));
				Str gcache = str_dup(&sg, str_from_cstr(gcache_c));
				Str index_dir = sync_index_dir(&sg, gcache, gproj);
				Str seg_dir = path_join(&sg, index_dir, S("seg"));
				OsListing segs = os_listing(&os, &sg, seg_dir);
				CHECK(segs.ok);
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
