// sync stage: discover, index and sweep the sources (included by dexter.c)

typedef struct {
	Str     path;
	OsError err;
} PathRes;

typedef struct {
	StrVec  files;
	OsError err;
} DiscoverRes;

typedef struct {
	OsError err;
	bool    reset;
} FormatRes;

typedef struct {
	Size files;
	Size indexed;
	Size skipped;
	Size removed;
	Size errors;
} SyncStats;

//// sync

static bool
is_c_source(Str name)
{
	return str_match(name, S(".c"), STR_TAIL) || str_match(name, S(".h"), STR_TAIL);
}

static PathRes
sync_root(Os *os, Arena *a, AppCtx *ctx, Str root_arg, Str path_arg)
{
	PathRes ret = {0};
	if (root_arg.s != NULL) {
		if (!path_abs(root_arg) && ctx->cwd.s == NULL) {
			ret.err = err_fail(S("cannot resolve --root: current directory is unknown"));
			return ret;
		}
		Str canon = path_canon(a, ctx->cwd, root_arg);
		if (canon.s == NULL) {
			ret.err = err_fail(S("cannot resolve --root"));
			return ret;
		}
		ret.path = canon;
		return ret;
	}

	Str start = ctx->cwd;
	if (path_arg.s != NULL) {
		if (!path_abs(path_arg) && ctx->cwd.s == NULL) {
			ret.err = err_fail(S("cannot resolve --path: current directory is unknown"));
			return ret;
		}
		Str canon = path_canon(a, ctx->cwd, path_arg);
		if (canon.s == NULL) {
			ret.err = err_fail(S("cannot resolve --path"));
			return ret;
		}
		OsStat st = os_stat(os, *a, canon);
		if (err_ok(st.err) && st.kind == OS_DIR) {
			start = canon;
		} else {
			start = path_parent(canon);
		}
	}
	if (start.s == NULL) {
		ret.err = err_fail(S("current directory is unknown"));
		return ret;
	}
	Str cur = start;
	for (;;) {
		Arena tmp = *a; // a fresh copy per round: the caller's front stays put
		Str git = path_join(&tmp, cur, S(".git"));
		Str hg = path_join(&tmp, cur, S(".hg"));
		Str svn = path_join(&tmp, cur, S(".svn"));
		if (err_ok(os_stat(os, tmp, git).err) || err_ok(os_stat(os, tmp, hg).err) ||
		    err_ok(os_stat(os, tmp, svn).err)) {
			ret.path = cur;
			return ret;
		}
		Str parent = path_parent(cur);
		if (str_eq(parent, cur)) {
			break;
		}
		cur = parent;
	}
	ret.path = start;
	return ret;
}

static PathRes
sync_cache_base(Arena *a, AppCtx *ctx)
{
	PathRes ret = {0};
	Str base = ctx->env.XDG_CACHE_HOME;
	if (base.s == NULL || base.len == 0) {
		if (ctx->env.HOME.s == NULL || ctx->env.HOME.len == 0) {
			ret.err = err_fail(S("neither XDG_CACHE_HOME nor HOME is set"));
			return ret;
		}
		base = path_join(a, ctx->env.HOME, S(".cache"));
	}
	if (!path_abs(base)) {
		ret.err = err_fail(S("cache directory must be an absolute path"));
		return ret;
	}
	Str canon = path_canon(a, (Str){0}, base);
	if (canon.s == NULL) {
		ret.err = err_fail(S("cannot resolve cache directory"));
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

// create every level of `path`, which the callers have canonicalized already;
// the split and rejoin keeps `//`, `.` and `..` away from os_mkdir
static OsError
mkdir_p(Os *os, Arena scratch, Str path)
{
	ASSERT(path_abs(path));
	StrVec parts = {0};
	path_canon_push(&parts, &scratch, path);
	Str cur = S("/");
	for (Size i = 0; i < parts.len; ++i) {
		if (i > 0) {
			cur = str_cat(&scratch, cur, S("/"));
		}
		cur = str_cat(&scratch, cur, parts.data[i]);
		OsError err = os_mkdir(os, scratch, cur);
		if (!err_ok(err)) {
			return err;
		}
	}
	return (OsError){0};
}

static OsError
sync_ensure(Os *os, Arena scratch, Str index, Str root)
{
	OsError err = mkdir_p(os, scratch, index);
	if (!err_ok(err)) {
		return err;
	}
	Str seg_dir = path_join(&scratch, index, S("seg"));
	err = mkdir_p(os, scratch, seg_dir);
	if (!err_ok(err)) {
		return err;
	}

	Str root_path = path_join(&scratch, index, S("root"));
	OsFd fd = os_create(os, scratch, root_path);
	if (!err_ok(fd.err)) {
		return fd.err;
	}
	OsError w = os_write(os, fd.fd, root.s, root.len);
	OsError c = os_close(os, fd.fd);
	if (!err_ok(w)) {
		return w;
	}
	if (!err_ok(c)) {
		return c;
	}
	return (OsError){0};
}

static FormatRes
sync_format(Os *os, Arena scratch, Str index)
{
	Str seg_dir = path_join(&scratch, index, S("seg"));
	Str fmt_path = path_join(&scratch, index, S("format"));
	u8 buf[16];
	Str want = hex_u64(buf, SEG_FORMAT); // the marker is the segment format
	OsFile have = os_read_file(os, &scratch, fmt_path);
	if (err_ok(have.err) && str_eq(have.text, want)) {
		return (FormatRes){0};
	}
	// the cache belongs to an older format: drop what it left in seg
	OsListing ls = os_listing(os, &scratch, seg_dir);
	if (!err_ok(ls.err)) {
		return (FormatRes){ .reset = true, .err = ls.err };
	}
	for (Size i = 0; i < ls.len; ++i) {
		Arena tmp = scratch;
		Str p = path_join(&tmp, seg_dir, ls.data[i].name);
		(void)os_unlink(os, tmp, p);
	}
	OsFd fd = os_create(os, scratch, fmt_path);
	if (!err_ok(fd.err)) {
		return (FormatRes){ .reset = true, .err = fd.err };
	}
	OsError w = os_write(os, fd.fd, want.s, want.len);
	OsError c = os_close(os, fd.fd);
	if (!err_ok(w)) {
		return (FormatRes){ .reset = true, .err = w };
	}
	if (!err_ok(c)) {
		return (FormatRes){ .reset = true, .err = c };
	}
	return (FormatRes){ .reset = true };
}

static bool
git_list(Os *os, Arena *a, Str root, StrVec *files)
{
	Str argv[] = { S("git"), S("-C"), root, S("ls-files"), S("-co"),
	               S("--exclude-standard"), S("--"), S("*.c"), S("*.h") };
	// the bump arena never reallocates, so the listing (allocated first) survives
	// the copies of its lines that grow `a` after it
	OsSpawn sp = os_spawn(os, a, argv, ARRLEN(argv));
	if (!err_ok(sp.err) || sp.status != 0) {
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

static OsError
walk_list(Os *os, Arena *a, Str root, Str rel, StrVec *files)
{
	Str dir = rel.len == 0 ? root : path_join(a, root, rel);
	// the bump arena never reallocates, so the listing (allocated first) survives
	// the names copied out of it that grow `a` after it
	OsListing ls = os_listing(os, a, dir);
	if (!err_ok(ls.err)) {
		return ls.err;
	}
	for (Size i = 0; i < ls.len; ++i) {
		Str name = ls.data[i].name;
		if (str_match(name, S("."), STR_HEAD)) {
			continue;
		}
		Str child_rel = rel.len == 0 ? str_dup(a, name) : path_join(a, rel, name);
		if (ls.data[i].kind == OS_DIR) {
			OsError err = walk_list(os, a, root, child_rel, files);
			if (!err_ok(err)) {
				return err;
			}
		} else if (ls.data[i].kind == OS_FILE && is_c_source(name)) {
			*vec_push(files, a) = child_rel;
		}
	}
	return (OsError){0};
}

static DiscoverRes
sync_discover(Os *os, Arena *a, Str root)
{
	StrVec files = {0};
	if (!git_list(os, a, root, &files)) {
		files = (StrVec){0}; // the walk has to start from an empty list
		OsError err = walk_list(os, a, root, (Str){0}, &files);
		if (!err_ok(err)) {
			return (DiscoverRes){ .err = err };
		}
	}
	return (DiscoverRes){ .files = files };
}

static bool
sync_current(Os *os, Arena scratch, Str seg_path, Str rel, i64 size, i64 mtime_ns)
{
	/* TODO: read only the header once a raw read/pread seam exists */
	OsFile seg = os_read_file(os, &scratch, seg_path);
	if (!err_ok(seg.err)) {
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

static OsError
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
	if (!err_ok(fd.err)) {
		return fd.err;
	}
	OsError err = segment_write(os, scratch, fd.fd, parsed, meta);
	OsError close_err = os_close(os, fd.fd);
	if (!err_ok(err)) {
		(void)os_unlink(os, scratch, tmp);
		return err;
	}
	if (!err_ok(close_err)) {
		(void)os_unlink(os, scratch, tmp);
		return close_err;
	}
	OsError rn = os_rename(os, scratch, tmp, seg_path);
	if (!err_ok(rn)) {
		(void)os_unlink(os, scratch, tmp);
		return rn;
	}
	return (OsError){0};
}

static void
sync_sweep(Os *os, Arena scratch, Str seg_dir, StrVec *files, SyncStats *st, Out *log)
{
	OsListing ls = os_listing(os, &scratch, seg_dir);
	if (!err_ok(ls.err)) {
		return;
	}
	for (Size i = 0; i < ls.len; ++i) {
		Arena tmp = scratch;
		Str name = ls.data[i].name;
		Str full = path_join(&tmp, seg_dir, name);
		if (str_match(name, S(".tmp"), STR_TAIL)) {
			OsError err = os_unlink(os, tmp, full);
			if (err_ok(err)) {
				st->removed++;
				out_strv(log, S("removed "), name, S("\n"));
			}
			continue;
		}
		if (!str_match(name, S(".seg"), STR_TAIL)) {
			continue;
		}
		OsFile seg = os_read_file(os, &tmp, full);
		bool remove = false;
		Str rpath = {0};
		if (!err_ok(seg.err)) {
			remove = true;
		} else {
			SegHead h = segment_head(seg.text);
			if (!h.ok || h.format != SEG_FORMAT) {
				remove = true;
			} else if (strs_bsearch(files->data, files->len, h.path) < 0) {
				remove = true;
				rpath = h.path;
			}
		}
		if (remove) {
			OsError err = os_unlink(os, tmp, full);
			if (err_ok(err)) {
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

static void
highlight_dedup(StrVec *v)
{
	if (v->len <= 1) {
		return;
	}
	sort_str(v->data, v->len);
	Size u = 1;
	for (Size i = 1; i < v->len; ++i) {
		if (!str_eq(v->data[i], v->data[u - 1])) {
			v->data[u++] = v->data[i];
		}
	}
	v->len = u;
}

// one `syn keyword` group, 512 names per line; nothing for an empty group
static void
highlight_group(Out *out, Str group, StrVec *names)
{
	enum { PER_LINE = 512 };
	for (Size i = 0; i < names->len; ++i) {
		if (i % PER_LINE == 0) {
			if (i > 0) {
				out_str(out, S("\n"));
			}
			out_strv(out, S("syn keyword "), group);
		}
		out_str(out, S(" "));
		out_str(out, names->data[i]);
	}
	if (names->len > 0) {
		out_str(out, S("\n"));
	}
}

// write the names Vim highlights as syntax keywords: macro, type and enum
// definitions from every segment, sorted and unique. `scratch` is the caller's
// arena by value; nothing here outlives the call
static OsError
sync_highlight(Os *os, Arena scratch, Str hl_path, Str seg_dir)
{
	StrVec define = {0};
	StrVec type = {0};
	StrVec constant = {0};
	Arena pool = scratch;

	OsListing ls = os_listing(os, &pool, seg_dir);
	if (!err_ok(ls.err)) {
		return ls.err;
	}
	for (Size i = 0; i < ls.len; ++i) {
		Str name = ls.data[i].name;
		if (!str_match(name, S(".seg"), STR_TAIL)) {
			continue;
		}
		Arena tmp = pool;
		Str seg_path = path_join(&tmp, seg_dir, name);
		OsFile seg = os_read_file(os, &tmp, seg_path);
		if (!err_ok(seg.err)) {
			continue; // a racing sync unlinks; a missing segment is not fatal
		}
		SegHead h = segment_head(seg.text);
		if (!h.ok) {
			continue; // damaged segments are skipped, like the queries do
		}
		pool = tmp; // copy names past this segment, not over it
		const u8 *blob = seg.text.s + SEG_HEADER_LEN + h.path.len;
		const u8 *recs = blob + h.names_bytes + CAST(Size, h.name_count) * SIZEOF(i32);
		for (Size r = 0; r < CAST(Size, h.rec_count); ++r) {
			const u8 *rec = recs + r * SEG_REC_LEN;
			if (rec[11] != PA_DEF) {
				continue;
			}
			StrVec *into = NULL;
			u8 kind = rec[10];
			if (kind == PK_MACRO) {
				into = &define;
			} else if (kind == PK_TYPE) {
				into = &type;
			} else if (kind == PK_ENUM) {
				into = &constant;
			} else {
				continue;
			}
			i32 off = load_i32le(rec);
			if (off < 0 || off >= h.names_bytes) {
				continue;
			}
			Str rest = { (u8 *)blob + off, CAST(Size, h.names_bytes - off) };
			Size end = str_index(rest, 0x0, 0x0);
			if (end <= 0) {
				continue;
			}
			Str nm = { rest.s, end };
			*vec_push(into, &pool) = nm;
		}
	}

	highlight_dedup(&define);
	highlight_dedup(&type);
	highlight_dedup(&constant);

	Str tmp_path = str_cat(&pool, hl_path, S(".tmp"));
	OsFd fd = os_create(os, pool, tmp_path);
	if (!err_ok(fd.err)) {
		return fd.err;
	}
	Out *out = out_create(&pool, os, fd.fd, 1 << 14);
	highlight_group(out, S("dexterDefine"), &define);
	highlight_group(out, S("dexterType"), &type);
	highlight_group(out, S("dexterConstant"), &constant);
	out_flush(out);
	OsError werr = out->err ? err_fail(S("cannot write the highlight file")) : (OsError){0};
	OsError cerr = os_close(os, fd.fd);
	if (!err_ok(werr) || !err_ok(cerr)) {
		(void)os_unlink(os, pool, tmp_path);
		return !err_ok(werr) ? werr : cerr;
	}
	OsError rn = os_rename(os, pool, tmp_path, hl_path);
	if (!err_ok(rn)) {
		(void)os_unlink(os, pool, tmp_path);
		return rn;
	}
	return (OsError){0};
}
static int
cmd_sync(Os *os, AppCtx *ctx, Str *args, Size nargs)
{
	bool quiet = false;
	Str root_arg = {0};
	Str path_arg = {0};
	OptCtx o = { .args = args, .nargs = nargs };
	while (opt_next(&o)) {
		Str arg = {0};
		if (opt(&o, 'q', S("quiet"))) {
			quiet = true;
		} else if (opt(&o, 0, S("root")) && opt_arg(&o, &arg)) {
			root_arg = arg;
		} else if (opt(&o, 0, S("path")) && opt_arg(&o, &arg)) {
			path_arg = arg;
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

	PathRes root = sync_root(os, &a, ctx, root_arg, path_arg);
	if (root.path.s == NULL) {
		out_strv(err, S("dexter: "), root.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	PathRes cache = sync_cache_base(&a, ctx);
	if (cache.path.s == NULL) {
		out_strv(err, S("dexter: "), cache.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	Str index = sync_index_dir(&a, cache.path, root.path);
	OsError ensure = sync_ensure(os, a, index, root.path);
	if (!err_ok(ensure)) {
		out_strv(err, S("dexter: cannot prepare index: "), ensure.text, S("\n"));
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
		out_strv(err, S("dexter: cannot lock index: "), lock.err.text, S("\n"));
		out_flush(err);
		return 1;
	}

	FormatRes fmt = sync_format(os, a, index);
	if (!err_ok(fmt.err)) {
		out_strv(err, S("dexter: cannot prepare index: "), fmt.err.text, S("\n"));
		out_flush(err);
		(void)os_close(os, lock.fd);
		return 1;
	}
	bool fmt_reset = fmt.reset;

	DiscoverRes disc = sync_discover(os, &a, root.path);
	if (!err_ok(disc.err)) {
		out_strv(err, S("dexter: cannot list sources: "), disc.err.text, S("\n"));
		out_flush(err);
		(void)os_close(os, lock.fd);
		return 1;
	}
	StrVec files = disc.files;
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
		if (!err_ok(stt.err)) {
			if (stt.err.code == OS_ERR_MISSING) {
				OsError rm = os_unlink(os, scratch, seg_path);
				if (err_ok(rm)) {
					st.removed++;
					out_strv(out, S("removed "), rel, S("\n"));
				}
				continue;
			}
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), stt.err.text, S("\n"));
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
		if (!err_ok(src.err)) {
			if (src.err.code == OS_ERR_MISSING) {
				OsError rm = os_unlink(os, scratch, seg_path);
				if (err_ok(rm)) {
					st.removed++;
					out_strv(out, S("removed "), rel, S("\n"));
				}
				keep[i] = 0;
				continue;
			}
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), src.err.text, S("\n"));
			continue;
		}
		OsError wr = sync_store(os, scratch, seg_path, rel, src.text, stt.size, stt.mtime_ns);
		if (!err_ok(wr)) {
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), wr.text, S("\n"));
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
	sync_sweep(os, a, seg_dir, &live, &st, out);
	Str hl_path = path_join(&a, index, S("highlight.vim"));
	OsStat hl = os_stat(os, a, hl_path);
	bool hl_missing = !err_ok(hl.err) || hl.kind != OS_FILE;
	if (st.indexed + st.removed > 0 || fmt_reset || hl_missing) {
		OsError he = sync_highlight(os, a, hl_path, seg_dir);
		if (!err_ok(he)) {
			st.errors++;
			out_strv(err, S("dexter: cannot write highlight: "), he.text, S("\n"));
		}
	}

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
	if (st.errors > 0 || out->err || err->err) { // a lost write loses the report
		return 1;
	}
	return 0;
}
