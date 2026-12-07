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
