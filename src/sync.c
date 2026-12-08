// sync stage: discover, index and sweep the sources (included by dexter.c)

typedef struct {
	Str path;
	Str err;
} PathRes;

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

static Str
sync_err_path(Str err)
{
	if (err.s == NULL) {
		return S("failed");
	}
	return err;
}

static PathRes
sync_root(Os *os, Arena *a, AppCtx *ctx, Str root_arg)
{
	PathRes ret = {0};
	if (root_arg.s != NULL) {
		if (!path_abs(root_arg) && ctx->cwd.s == NULL) {
			ret.err = S("cannot resolve --root: current directory is unknown");
			return ret;
		}
		Str canon = path_canon(a, ctx->cwd, root_arg);
		if (canon.s == NULL) {
			ret.err = S("cannot resolve --root");
			return ret;
		}
		ret.path = canon;
		return ret;
	}

	if (ctx->cwd.s == NULL) {
		ret.err = S("current directory is unknown");
		return ret;
	}
	Str cur = ctx->cwd;
	for (;;) {
		Str git = path_join(a, cur, S(".git"));
		Str hg = path_join(a, cur, S(".hg"));
		Str svn = path_join(a, cur, S(".svn"));
		OsStat st = os_stat(os, *a, git);
		if (st.ok) {
			ret.path = cur;
			return ret;
		}
		st = os_stat(os, *a, hg);
		if (st.ok) {
			ret.path = cur;
			return ret;
		}
		st = os_stat(os, *a, svn);
		if (st.ok) {
			ret.path = cur;
			return ret;
		}
		Str parent = path_parent(cur);
		if (str_eq(parent, cur)) {
			break;
		}
		cur = parent;
	}
	ret.path = ctx->cwd;
	return ret;
}

static PathRes
sync_cache_base(Arena *a, AppCtx *ctx)
{
	PathRes ret = {0};
	Str base = ctx->env.XDG_CACHE_HOME;
	if (base.s == NULL || base.len == 0) {
		if (ctx->env.HOME.s == NULL || ctx->env.HOME.len == 0) {
			ret.err = S("neither XDG_CACHE_HOME nor HOME is set");
			return ret;
		}
		base = path_join(a, ctx->env.HOME, S(".cache"));
	}
	if (!path_abs(base) && ctx->cwd.s == NULL) {
		ret.err = S("cannot resolve cache directory: current directory is unknown");
		return ret;
	}
	Str canon = path_canon(a, ctx->cwd, base);
	if (canon.s == NULL) {
		ret.err = S("cannot resolve cache directory");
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

static OsErr
mkdir_p(Os *os, Arena *a, Str path)
{
	StrVec parts = {0};
	Str rest = path;
	for (;;) {
		StrPair pair = str_chop(rest, '/', 0x0);
		Str part = pair.head;
		if (part.len == 0 || str_eq(part, S("."))) {
			/* skip */
		} else if (str_eq(part, S(".."))) {
			if (parts.len > 0) {
				parts.len--;
			}
		} else {
			*vec_push(&parts, a) = part;
		}
		if (!pair.found) {
			break;
		}
		rest = pair.tail;
	}

	Str cur = S("/");
	for (Size i = 0; i < parts.len; ++i) {
		if (i == 0) {
			cur = str_cat(a, S("/"), parts.data[i]);
		} else {
			cur = str_cat(a, cur, S("/"));
			cur = str_cat(a, cur, parts.data[i]);
		}
		OsErr err = os_mkdir(os, *a, cur);
		if (!err.ok) {
			return err;
		}
	}
	return (OsErr){ .ok = true };
}

static OsErr
sync_ensure(Os *os, Arena *a, Str index, Str root)
{
	OsErr err = mkdir_p(os, a, index);
	if (!err.ok) {
		return err;
	}
	Str seg_dir = path_join(a, index, S("seg"));
	err = mkdir_p(os, a, seg_dir);
	if (!err.ok) {
		return err;
	}

	Str root_path = path_join(a, index, S("root"));
	OsFd fd = os_create(os, *a, root_path);
	if (!fd.ok) {
		return (OsErr){ .err = fd.err };
	}
	{
		OsErr w = os_write(os, fd.fd, root.s, root.len);
		OsErr c = os_close(os, fd.fd);
		if (!w.ok) {
			return w;
		}
		if (!c.ok) {
			return c;
		}
	}
	return (OsErr){ .ok = true };
}

static OsErr
sync_format(Os *os, Arena *a, Str index)
{
	Str seg_dir = path_join(a, index, S("seg"));
	Str fmt_path = path_join(a, index, S("format"));
	OsFile fmt = os_read_file(os, a, fmt_path);
	bool stale = true;
	if (fmt.ok && str_eq(fmt.text, S("2\n"))) {
		stale = false;
	}
	if (!stale) {
		return (OsErr){ .ok = true };
	}
	{
		Arena scratch = *a;
		OsListing ls = os_listing(os, &scratch, seg_dir);
		if (ls.ok) {
			for (Size i = 0; i < ls.len; ++i) {
				Arena tmp = scratch;
				Str name = ls.data[i].name;
				Str p = path_join(&tmp, seg_dir, name);
				(void)os_unlink(os, tmp, p);
			}
		}
	}
	{
		OsFd f = os_create(os, *a, fmt_path);
		if (!f.ok) {
			return (OsErr){ .err = f.err };
		}
		OsErr w = os_write(os, f.fd, (u8 *)"2\n", 2);
		OsErr c = os_close(os, f.fd);
		if (!w.ok) {
			return w;
		}
		if (!c.ok) {
			return c;
		}
	}
	return (OsErr){ .ok = true };
}

static bool
git_list(Os *os, Arena *a, Str root, StrVec *files)
{
	Str argv[9];
	argv[0] = S("git");
	argv[1] = S("-C");
	argv[2] = root;
	argv[3] = S("ls-files");
	argv[4] = S("-co");
	argv[5] = S("--exclude-standard");
	argv[6] = S("--");
	argv[7] = S("*.c");
	argv[8] = S("*.h");
	OsSpawn sp = os_spawn(os, a, argv, ARRLEN(argv));
	if (!sp.ok || sp.status != 0) {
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

static OsErr
walk_list(Os *os, Arena *a, Str root, Str rel, StrVec *files)
{
	Str dir = rel.len == 0 ? root : path_join(a, root, rel);
	OsListing ls = os_listing(os, a, dir);
	if (!ls.ok) {
		return (OsErr){ .err = ls.err };
	}
	for (Size i = 0; i < ls.len; ++i) {
		Str name = ls.data[i].name;
		if (name.len > 0 && name.s[0] == '.') {
			continue;
		}
		Str child_rel = rel.len == 0 ? str_dup(a, name) : path_join(a, rel, name);
		if (ls.data[i].kind == OS_DIR) {
			OsErr err = walk_list(os, a, root, child_rel, files);
			if (!err.ok) {
				return err;
			}
		} else if (ls.data[i].kind == OS_FILE && is_c_source(name)) {
			*vec_push(files, a) = child_rel;
		}
	}
	return (OsErr){ .ok = true };
}

static OsErr
sync_discover(Os *os, Arena *a, Str root, StrVec *files)
{
	files->data = NULL;
	files->len = 0;
	files->cap = 0;
	if (git_list(os, a, root, files)) {
		return (OsErr){ .ok = true };
	}
	files->data = NULL;
	files->len = 0;
	files->cap = 0;
	return walk_list(os, a, root, (Str){0}, files);
}

static bool
sync_current(Os *os, Arena scratch, Str seg_path, Str rel, i64 size, i64 mtime_ns)
{
	/* TODO: read only the header once a raw read/pread seam exists */
	OsFile seg = os_read_file(os, &scratch, seg_path);
	if (!seg.ok) {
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

static OsErr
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
	if (!fd.ok) {
		return (OsErr){ .err = fd.err };
	}
	OsErr err = segment_write(os, scratch, fd.fd, parsed, meta);
	OsErr close_err = os_close(os, fd.fd);
	if (!err.ok) {
		(void)os_unlink(os, scratch, tmp);
		return err;
	}
	if (!close_err.ok) {
		(void)os_unlink(os, scratch, tmp);
		return close_err;
	}
	OsErr rn = os_rename(os, scratch, tmp, seg_path);
	if (!rn.ok) {
		(void)os_unlink(os, scratch, tmp);
		return rn;
	}
	return (OsErr){ .ok = true };
}

static void
sync_sweep(Os *os, Arena *a, Str seg_dir, StrVec *files, SyncStats *st, Out *log)
{
	OsListing ls = os_listing(os, a, seg_dir);
	if (!ls.ok) {
		return;
	}
	for (Size i = 0; i < ls.len; ++i) {
		Arena scratch = *a;
		Str name = ls.data[i].name;
		Str full = path_join(&scratch, seg_dir, name);
		if (str_match(name, S(".tmp"), STR_TAIL)) {
			OsErr err = os_unlink(os, scratch, full);
			if (err.ok) {
				st->removed++;
				out_strv(log, S("removed "), name, S("\n"));
			}
			continue;
		}
		if (!str_match(name, S(".seg"), STR_TAIL)) {
			continue;
		}
		OsFile seg = os_read_file(os, &scratch, full);
		bool remove = false;
		Str rpath = {0};
		if (!seg.ok) {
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
			OsErr err = os_unlink(os, scratch, full);
			if (err.ok) {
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

static int
cmd_sync(Os *os, AppCtx *ctx, Str *args, Size nargs)
{
	bool quiet = false;
	Str root_arg = {0};
	OptCtx o = { .args = args, .nargs = nargs };
	while (opt_next(&o)) {
		Str arg = {0};
		if (opt(&o, 'q', S("quiet"))) {
			quiet = true;
		} else if (opt(&o, 0, S("root")) && opt_arg(&o, &arg)) {
			root_arg = arg;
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

	PathRes root = sync_root(os, &a, ctx, root_arg);
	if (root.path.s == NULL) {
		out_strv(err, S("dexter: "), sync_err_path(root.err), S("\n"));
		out_flush(err);
		return 1;
	}
	PathRes cache = sync_cache_base(&a, ctx);
	if (cache.path.s == NULL) {
		out_strv(err, S("dexter: "), sync_err_path(cache.err), S("\n"));
		out_flush(err);
		return 1;
	}
	Str index = sync_index_dir(&a, cache.path, root.path);
	OsErr ensure = sync_ensure(os, &a, index, root.path);
	if (!ensure.ok) {
		out_strv(err, S("dexter: cannot prepare index: "), sync_err_path(ensure.err), S("\n"));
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
		out_strv(err, S("dexter: cannot lock index: "), sync_err_path(lock.err), S("\n"));
		out_flush(err);
		return 1;
	}

	{
		OsErr fmt = sync_format(os, &a, index);
		if (!fmt.ok) {
			out_strv(err, S("dexter: cannot prepare index: "), sync_err_path(fmt.err), S("\n"));
			out_flush(err);
			(void)os_close(os, lock.fd);
			return 1;
		}
	}

	StrVec files = {0};
	OsErr disc = sync_discover(os, &a, root.path, &files);
	if (!disc.ok) {
		out_strv(err, S("dexter: cannot list sources: "), sync_err_path(disc.err), S("\n"));
		out_flush(err);
		(void)os_close(os, lock.fd);
		return 1;
	}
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
		if (!stt.ok) {
			if (str_eq(stt.err, S("no such file or directory"))) {
				OsErr rm = os_unlink(os, scratch, seg_path);
				if (rm.ok) {
					st.removed++;
					out_strv(out, S("removed "), rel, S("\n"));
				}
				continue;
			}
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), sync_err_path(stt.err), S("\n"));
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
		if (!src.ok) {
			if (str_eq(src.err, S("no such file or directory"))) {
				OsErr rm = os_unlink(os, scratch, seg_path);
				if (rm.ok) {
					st.removed++;
					out_strv(out, S("removed "), rel, S("\n"));
				}
				keep[i] = 0;
				continue;
			}
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), sync_err_path(src.err), S("\n"));
			continue;
		}
		OsErr wr = sync_store(os, scratch, seg_path, rel, src.text, stt.size, stt.mtime_ns);
		if (!wr.ok) {
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), sync_err_path(wr.err), S("\n"));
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
	sync_sweep(os, &a, seg_dir, &live, &st, out);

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
	if (st.errors > 0) {
		return 1;
	}
	return 0;
}
