// sync stage: discover, index and sweep the sources (included by dexter.c)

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
	bool        has_disc; // false: the refresh discovers for itself
} DiscoverIn;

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

enum { OUT_PENDING = 0, OUT_INDEXED, OUT_SKIPPED, OUT_REMOVED, OUT_ERROR, OUT_SILENT };

// one file's fate in a refresh: settled files are decided in the serial stat
// pass, queued files by their worker; replayed in name order after the join
typedef struct {
	OsError err;
	u8      code;
	bool    keep;
} FileOutcome;

typedef struct {
	Os         *os;
	StrVec     *files;
	SegOrder   *order;    // queued indices, size descending
	OsStat     *stats;
	FileOutcome *outcomes;
	Str         root;
	Str         seg_dir;
	GrammarFn **langs;
	Size        nq;       // queued (stat-ok regular) file count
	Size        next;     // atomic counter workers draw from; plain Size
	bool        force;    // skip the sync_current gate: an event proved the change
} SyncJob;

typedef struct Worker {
	Arena   scratch; // this worker's slice of the parent arena; reset per file
	SyncJob *job;    // shared: one job (one atomic counter) for all workers
	iptr     os_thread_handle; // the platform's thread id, 0 until started
} Worker;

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

typedef struct { Size idx; OsStat old; } StatSave;

// lookup output modes, shared with query.c (which is included after this
// file, so the session loop needs the enum and the prototype up here)
enum { LOOKUP_CLI = 0, LOOKUP_TSV };
// which records a query answers: one bit per parse attribute
enum { Q_ALL = 0xFF, Q_DEF = 1 << PA_DEF, Q_CALL = 1 << PA_CALL };
static int lookup_prepared(Os *os, AppCtx *ctx, Str root, Str index, Cli cli,
                           u8 attr_mask, int mode, Arena scratch);
static OsLock  sync_lock_file(Os *os, Str index, Out *err, Arena scratch);
static OsLock  sync_lock_index(Os *os, Str index, Out *err, Arena scratch);
static OsError sync_unlink_seg(Os *os, Str seg_path, Arena scratch);
static OsError sync_maybe_highlight(Os *os, Str index, Str seg_dir, Out *err, Arena scratch);
static Size    filetab_find(FileTable *tab, Str rel);
static void    filetab_insert(FileTable *tab, Arena *perm, Str rel);
static void    filetab_remove(FileTable *tab, Size idx);
static bool    sync_delete_rel(Os *os, Str seg_dir, FileTable *tab, Out *err, Str rel, Arena scratch);
static bool    sync_refresh_dirty(Os *os, AppCtx *ctx, Str root, Str index, Str seg_dir, FileTable *tab, Arena *perm, StrVec *dirty, StrVec *del, Arena *req, bool force);

// worker slices below this lose more to oom() than parallelism buys:
// sqlite3.c (9.6 MB source) peaks at 27.7 MiB of worker arena
enum { SYNC_MIN_SLICE = 128 << 20 };

//// sync

static bool
is_source(Str name)
{
	return lang_of(name) != LANG_NONE;
}

// a segment is a regular file named *.seg; seg is user-writable, so a directory
// or symlink left in it is harmless and is never read or unlinked as a segment
static bool
is_segment(OsEnt ent)
{
	return ent.kind == OS_FILE && str_match(ent.name, S(".seg"), STR_TAIL);
}

typedef struct {
	Str     root;
	Str     index;
	OsError err;
} IndexRes;

static PathRes
sync_init_root(Os *os, Arena *a, AppCtx *ctx, Str root_arg)
{
	PathRes ret = {0};
	Str root = root_arg.s != NULL ? root_arg : ctx->cwd;
	if (root.s == NULL) {
		ret.err = err_fail(S("current directory is unknown"));
		return ret;
	}
	Str canon = path_canon(a, ctx->cwd, root);
	if (canon.s == NULL) {
		ret.err = err_fail(S("cannot resolve ROOT: current directory is unknown"));
		return ret;
	}
	OsStat st = os_stat(os, canon, OS_STAT_FOLLOW, *a);
	if (!err_ok(st.err)) {
		ret.err = st.err;
		return ret;
	}
	if (st.kind != OS_DIR) {
		ret.err = err_fail(S("ROOT is not a directory"));
		return ret;
	}
	ret.path = canon;
	return ret;
}

static IndexRes
sync_find(Os *os, Arena *a, AppCtx *ctx, Str path_arg)
{
	IndexRes ret = {0};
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
		OsStat st = os_stat(os, canon, 0, *a);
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
		Arena tmp = *a;
		Str marker = path_join(&tmp, cur, S(".dexter"));
		OsStat st = os_stat(os, marker, 0, tmp);
		if (err_ok(st.err)) {
			ret.root = cur;
			ret.index = path_join(a, cur, S(".dexter"));
			return ret;
		}
		if (st.err.code != OS_ERR_MISSING) {
			ret.err = st.err;
			return ret;
		}
		Str parent = path_parent(cur);
		if (str_eq(parent, cur)) {
			break;
		}
		cur = parent;
	}
	ret.err = err_fail(S("no .dexter index found (run dexter init)"));
	return ret;
}

static OsError
sync_ensure(Os *os, Str index, Arena scratch)
{
	OsStat st = os_stat(os, index, 0, scratch);
	if (!err_ok(st.err) && st.err.code != OS_ERR_MISSING) {
		return st.err;
	}
	if (st.err.code == OS_ERR_MISSING) {
		OsError err = os_mkdir(os, index, scratch);
		if (!err_ok(err)) {
			return err;
		}
	}
	Str seg_dir = path_join(&scratch, index, S("seg"));
	return os_mkdir(os, seg_dir, scratch);
}

// lock only, logging a failure
static OsLock
sync_lock_file(Os *os, Str index, Out *err, Arena scratch)
{
	Str lock_path = path_join(&scratch, index, S("lock"));
	OsLock lock = os_lock(os, lock_path, scratch);
	if (!err_ok(lock.err)) {
		out_strv(err, S("dexter: cannot lock index: "), lock.err.text, S("\n"));
	}
	return lock;
}

static OsLock
sync_lock_index(Os *os, Str index, Out *err, Arena scratch)
{
	OsError ensure = sync_ensure(os, index, scratch);
	if (!err_ok(ensure)) {
		out_strv(err, S("dexter: cannot prepare index: "), ensure.text, S("\n"));
		return (OsLock){ .err = ensure };
	}
	return sync_lock_file(os, index, err, scratch);
}

static FormatRes
sync_format(Os *os, Str index, Arena scratch)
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
		UNUSED(os_unlink(os, p, tmp)); // a directory in seg fails and stays
	}
	OsFd fd = os_create(os, fmt_path, scratch);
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
	// the patterns must mirror EXTS in parse.c, the extension table's home
	Str argv[] = { S("git"), S("-C"), root, S("ls-files"), S("-co"),
	               S("--exclude-standard"), S("--"), S("*.c"), S("*.h"),
	               S("*.cc"), S("*.cpp"), S("*.cxx"), S("*.hh"), S("*.hpp"), S("*.hxx") };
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
		if (line.len > 0 && is_source(line)) {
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
		} else if (ls.data[i].kind == OS_FILE && is_source(name)) {
			*vec_push(files, a) = child_rel;
		}
	}
	return (OsError){0};
}

static DiscoverRes
sync_discover(Os *os, Arena *a, Str root)
{
	StrVec files = {0};
	bool git = git_list(os, a, root, &files);
	if (!git) {
		files = (StrVec){0}; // the walk has to start from an empty list
		OsError err = walk_list(os, a, root, (Str){0}, &files);
		if (!err_ok(err)) {
			return (DiscoverRes){ .err = err };
		}
	}
	return (DiscoverRes){ .files = files, .git = git };
}

static bool
segment_data_ok(Str bytes, SegHead h)
{
	Size end = SEG_HEADER_LEN + h.path.len + CAST(Size, h.names_bytes)
		+ CAST(Size, h.name_count) * SIZEOF(i32)
		+ CAST(Size, h.rec_count) * SEG_REC_LEN;
	if (end != bytes.len) {
		return false;
	}
	const u8 *blob = bytes.s + SEG_HEADER_LEN + h.path.len;
	const u8 *table = blob + h.names_bytes;
	Size next = 0;
	Str prev = {0};
	for (Size i = 0; i < CAST(Size, h.name_count); ++i) {
		i32 off = load_i32le(table + i * SIZEOF(i32));
		if (off < 0 || CAST(Size, off) != next || next >= CAST(Size, h.names_bytes)) {
			return false;
		}
		Str rest = { (u8 *)blob + next, CAST(Size, h.names_bytes) - next };
		Size len = str_index(rest, 0x0, 0x0);
		if (len <= 0) {
			return false;
		}
		Str name = str_grab(rest, len, STR_HEAD);
		if (i > 0 && str_cmp(prev, name) >= 0) {
			return false;
		}
		prev = name;
		next += len + 1;
	}
	if (next != CAST(Size, h.names_bytes)) {
		return false;
	}
	const u8 *recs = table + CAST(Size, h.name_count) * SIZEOF(i32);
	for (Size i = 0; i < CAST(Size, h.rec_count); ++i) {
		const u8 *rec = recs + i * SEG_REC_LEN;
		i32 off = load_i32le(rec);
		if (off < 0 || off >= h.names_bytes || (off > 0 && blob[off - 1] != 0)) {
			return false;
		}
		i32 soff = load_i32le(rec + 4);
		if (soff != -1 && (soff < 0 || soff >= h.names_bytes ||
			(soff > 0 && blob[soff - 1] != 0))) {
			return false;
		}
		if (rec[14] > PK_PARAM || rec[15] >= 8) {
			return false;
		}
	}
	return true;
}

static bool
sync_current(Os *os, Str seg_path, Str rel, i64 size, i64 mtime_ns, Arena scratch)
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
	// metadata can survive data corruption; validate now so damage is rebuilt
	// instead of looking like a miss and being swept without a replacement
	return segment_data_ok(seg.text, h);
}

// init can skip discovery only when the local layout and every cached segment
// are usable; anything incomplete takes the ordinary repair path
static bool
sync_layout_current(Os *os, Str index, Arena scratch)
{
	Str fmt_path = path_join(&scratch, index, S("format"));
	OsFile fmt = os_read_file(os, &scratch, fmt_path);
	u8 hex[16];
	if (!err_ok(fmt.err) || !str_eq(fmt.text, hex_u64(hex, SEG_FORMAT))) {
		return false;
	}
	Str hl_path = path_join(&scratch, index, S("highlight.vim"));
	OsStat hl = os_stat(os, hl_path, 0, scratch);
	if (!err_ok(hl.err) || hl.kind != OS_FILE) {
		return false;
	}
	Str seg_dir = path_join(&scratch, index, S("seg"));
	OsListing ls = os_listing(os, &scratch, seg_dir);
	if (!err_ok(ls.err)) {
		return false;
	}
	for (Size i = 0; i < ls.len; ++i) {
		if (!is_segment(ls.data[i])) {
			continue;
		}
		Arena tmp = scratch;
		Str path = path_join(&tmp, seg_dir, ls.data[i].name);
		OsFile seg = os_read_file(os, &tmp, path);
		SegHead h = segment_head(seg.text);
		if (!err_ok(seg.err) || !h.ok || !segment_data_ok(seg.text, h)) {
			return false;
		}
	}
	return true;
}

static OsError
sync_store(Os *os, GrammarFn **langs, Str seg_path, Str rel, Str src, i64 size, i64 mtime_ns, Arena scratch)
{
	Parsed parsed = parse_source(langs, &scratch, rel, src);
	SegMeta meta = {0};
	meta.path = rel;
	meta.src_size = size;
	meta.mtime_ns = mtime_ns;
	meta.src_hash = str_hash(src);
	meta.path_hash = str_hash(rel);

	Str tmp = str_cat(&scratch, seg_path, S(".tmp"));
	OsFd fd = os_create(os, tmp, scratch);
	if (!err_ok(fd.err)) {
		return fd.err;
	}
	OsError err = segment_write(os, fd.fd, parsed, meta, scratch);
	OsError close_err = os_close(os, fd.fd);
	if (!err_ok(err)) {
		UNUSED(os_unlink(os, tmp, scratch));
		return err;
	}
	if (!err_ok(close_err)) {
		UNUSED(os_unlink(os, tmp, scratch));
		return close_err;
	}
	OsError rn = os_rename(os, tmp, seg_path, scratch);
	if (!err_ok(rn)) {
		UNUSED(os_unlink(os, tmp, scratch));
		return rn;
	}
	return (OsError){0};
}

static OsError
sync_sweep(Os *os, Str seg_dir, StrVec *files, SyncStats *st, Out *log, Arena scratch)
{
	// segment filenames are a pure function of the relpath, so the expected
	// set needs no segment reads; the sweep is a filename set-difference
	StrVec expected = {0};
	for (Size i = 0; i < files->len; ++i) {
		Str name = segment_name(&scratch, files->data[i]);
		*vec_push(&expected, &scratch) = name;
	}
	sort_str(expected.data, expected.len);
	OsListing ls = os_listing(os, &scratch, seg_dir);
	if (!err_ok(ls.err)) {
		return ls.err;
	}
	for (Size i = 0; i < ls.len; ++i) {
		Arena tmp = scratch;
		Str name = ls.data[i].name;
		if (ls.data[i].kind != OS_FILE) {
			continue; // never a cache entry; unlink would only fail
		}
		Str full = path_join(&tmp, seg_dir, name);
		if (str_match(name, S(".tmp"), STR_TAIL)) {
			OsError err = os_unlink(os, full, tmp);
			if (!err_ok(err)) {
				return err;
			}
			st->removed++;
			out_strv(log, S("removed "), name, S("\n"));
			continue;
		}
		if (!is_segment(ls.data[i])) {
			continue;
		}
		if (strs_bsearch(expected.data, expected.len, name) >= 0) {
			continue;
		}
		OsError err = os_unlink(os, full, tmp);
		if (!err_ok(err)) {
			return err;
		}
		st->removed++;
		out_strv(log, S("removed "), name, S("\n"));
	}
	return (OsError){0};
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
sync_highlight(Os *os, Str hl_path, Str seg_dir, Arena scratch)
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
		if (!is_segment(ls.data[i])) {
			continue;
		}
		Arena tmp = pool;
		Str seg_path = path_join(&tmp, seg_dir, name);
		OsFile seg = os_read_file(os, &tmp, seg_path);
		if (!err_ok(seg.err)) {
			return seg.err;
		}
		SegHead h = segment_head(seg.text);
		if (!h.ok || !segment_data_ok(seg.text, h)) {
			return err_fail(S("invalid segment"));
		}
		pool = tmp; // copy names past this segment, not over it
		const u8 *blob = seg.text.s + SEG_HEADER_LEN + h.path.len;
		const u8 *recs = blob + h.names_bytes + CAST(Size, h.name_count) * SIZEOF(i32);
		for (Size r = 0; r < CAST(Size, h.rec_count); ++r) {
			const u8 *rec = recs + r * SEG_REC_LEN;
			if (rec[15] != PA_DEF) {
				continue;
			}
			StrVec *into = NULL;
			u8 kind = rec[14];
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

	define.len = strs_sortuniq(define.data, define.len);
	type.len = strs_sortuniq(type.data, type.len);
	constant.len = strs_sortuniq(constant.data, constant.len);

	Str tmp_path = str_cat(&pool, hl_path, S(".tmp"));
	OsFd fd = os_create(os, tmp_path, pool);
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
		UNUSED(os_unlink(os, tmp_path, pool));
		return !err_ok(werr) ? werr : cerr;
	}
	OsError rn = os_rename(os, tmp_path, hl_path, pool);
	if (!err_ok(rn)) {
		UNUSED(os_unlink(os, tmp_path, pool));
		return rn;
	}
	return (OsError){0};
}

// unlink a segment; never logs, each caller keeps its own error policy
static OsError
sync_unlink_seg(Os *os, Str seg_path, Arena scratch)
{
	return os_unlink(os, seg_path, scratch);
}

// regenerate highlight.vim, logging a failure; the returned error lets the
// caller flush (session) or count it (sync_refresh) as it did inline before
static OsError
sync_maybe_highlight(Os *os, Str index, Str seg_dir, Out *err, Arena scratch)
{
	Str hl_path = path_join(&scratch, index, S("highlight.vim"));
	OsError he = sync_highlight(os, hl_path, seg_dir, scratch);
	if (!err_ok(he)) {
		out_strv(err, S("dexter: cannot write highlight: "), he.text, S("\n"));
	}
	return he;
}

static i32
sync_nthreads(AppCtx *ctx)
{
	i32 fallback = ctx->ncpu > 0 ? ctx->ncpu : 1;
	if (ctx->env.DEXTER_NTHREADS.s == NULL) {
		return fallback;
	}
	// strict whole-string decimal; a positive overflow is a huge request the
	// caps in sync_refresh bound anyway, never garbage
	I64Res r = parse_i64(ctx->env.DEXTER_NTHREADS, 1, MAXOF(i32));
	if (r.err == PARSE_OK) {
		return CAST(i32, r.val);
	}
	if (r.err == PARSE_TOO_HIGH) {
		return MAXOF(i32);
	}
	return fallback;
}

static void
sync_worker(Worker *ws)
{
	SyncJob *job = ws->job;
	for (;;) {
		// GNU atomic builtin for now; abstracting it behind backends (GNU
		// builtins vs C11 <stdatomic.h>) is later work
		Size draw = __atomic_fetch_add(&job->next, 1, __ATOMIC_RELAXED);
		if (draw >= job->nq) {
			break;
		}
		Size i = job->order[draw].idx;
		FileOutcome *oc = &job->outcomes[i];
		Arena tmp = ws->scratch; // fresh front per file; ws->scratch never bumps
		Str rel = job->files->data[i];
		OsStat stt = job->stats[i];
		Str seg_path = segment_path(&tmp, job->seg_dir, rel);
		if (!job->force && sync_current(job->os, seg_path, rel, stt.size, stt.mtime_ns, tmp)) {
			oc->code = OUT_SKIPPED;
			continue;
		}
		Str abs = path_join(&tmp, job->root, rel);
		OsFile src = read_source_file(job->os, &tmp, abs);
		if (!err_ok(src.err)) {
			if (src.err.code == OS_ERR_MISSING) {
				OsError rm = sync_unlink_seg(job->os, seg_path, tmp);
				if (err_ok(rm)) {
					oc->code = OUT_REMOVED;
				} else if (rm.code != OS_ERR_MISSING) {
					oc->code = OUT_ERROR;
					oc->err = rm;
				} else {
					oc->code = OUT_SILENT;
				}
				oc->keep = false;
				continue;
			}
			oc->code = OUT_ERROR;
			oc->err = src.err;
			continue;
		}
		OsError wr = sync_store(job->os, job->langs, seg_path, rel, src.text,
			stt.size, stt.mtime_ns, tmp);
		if (!err_ok(wr)) {
			oc->code = OUT_ERROR;
			oc->err = wr;
			continue;
		}
		oc->code = OUT_INDEXED;
	}
}

// build the size-ordered queue of OUT_PENDING files and run it on worker
// slices carved out of `scratch` (the slice floor still applies; a
// `force_serial` caller with a small queue skips thread spawns entirely).
// the job struct itself is the caller's: workers read it until the join
static void
sync_run_queue(Os *os, AppCtx *ctx, SyncJob *job, Arena scratch, bool force_serial)
{
	Size nq = 0;
	for (Size i = 0; i < job->files->len; ++i) {
		if (job->outcomes[i].code == OUT_PENDING) {
			++nq;
		}
	}
	job->nq = nq;
	if (nq == 0) {
		return;
	}
	SegOrder *order = arena_array(&scratch, SegOrder, nq);
	Size k = 0;
	for (Size i = 0; i < job->files->len; ++i) {
		if (job->outcomes[i].code == OUT_PENDING) {
			order[k++] = (SegOrder){ .idx = i,
				.score = CAST(Size, job->stats[i].size) };
		}
	}
	ASSERT(k == nq);
	sort_segorder(order, nq);
	job->order = order;

	// carve the arena's remainder into equal per-worker slices; reduce
	// the count until each slice clears the floor (n == 1 keeps all of
	// it, less the ~88 B/file the stat/outcome arrays add over keep[])
	i32 req = force_serial ? 1 : sync_nthreads(ctx);
	Size n = MIN(CAST(Size, req), nq);
	Size remaining = scratch.end - scratch.beg;
	while (n > 1 && remaining / n < (Size)SYNC_MIN_SLICE) {
		--n;
	}
	Worker *ws = arena_array_zero(&scratch, Worker, n);
	u8 *front = scratch.beg;
	Size slice = (scratch.end - front) / n;
	for (Size w = 0; w < n; ++w) {
		ws[w].job = job;
		ws[w].scratch.beg = front + w * slice;
		ws[w].scratch.end = w + 1 == n ? scratch.end
			: front + (w + 1) * slice;
	}
	os_parallel(os, ws, CAST(i32, n), sync_worker);
}

// grow the paired files/stats arrays to hold at least `need` entries
static void
filetab_grow(FileTable *tab, Arena *a, Size need)
{
	if (tab->files.cap >= need) {
		return;
	}
	Size ncap = tab->files.cap != 0 ? tab->files.cap : 16;
	while (ncap < need) {
		ncap *= 2;
	}
	Str *ndata = arena_array(a, Str, ncap);
	OsStat *nstats = arena_array(a, OsStat, ncap); // tail never read before write
	for (Size i = 0; i < tab->files.len; ++i) {
		ndata[i] = tab->files.data[i];
		nstats[i] = tab->stats[i];
	}
	tab->files.data = ndata;
	tab->files.cap = ncap;
	tab->stats = nstats;
}

static Size
filetab_find(FileTable *tab, Str rel)
{
	return strs_bsearch(tab->files.data, tab->files.len, rel);
}

// `rel` must already be perm-owned and absent from the table
static void
filetab_insert(FileTable *tab, Arena *perm, Str rel)
{
	filetab_grow(tab, perm, tab->files.len + 1);
	Size pos = strs_lower_bound(tab->files.data, tab->files.len, rel);
	for (Size i = tab->files.len; i > pos; --i) {
		tab->files.data[i] = tab->files.data[i - 1];
		tab->stats[i] = tab->stats[i - 1];
	}
	tab->files.data[pos] = rel;
	tab->stats[pos] = (OsStat){0};
	tab->files.len++;
}

static void
filetab_remove(FileTable *tab, Size idx)
{
	for (Size i = idx; i + 1 < tab->files.len; ++i) {
		tab->files.data[i] = tab->files.data[i + 1];
		tab->stats[i] = tab->stats[i + 1];
	}
	tab->files.len--;
}

// unlink rel's segment and drop its table entry: true when a segment was
// unlinked (the entry goes whether it was unlinked or already missing);
// a failed unlink is logged and the entry stays
static bool
sync_delete_rel(Os *os, Str seg_dir, FileTable *tab, Out *err, Str rel, Arena scratch)
{
	Arena tmp = scratch;
	Str seg = segment_path(&tmp, seg_dir, rel);
	OsError rm = sync_unlink_seg(os, seg, tmp);
	if (!err_ok(rm) && rm.code != OS_ERR_MISSING) {
		out_strv(err, S("dexter: "), rel, S(": "), rm.text, S("\n"));
		return false;
	}
	Size idx = filetab_find(tab, rel);
	if (idx >= 0) {
		filetab_remove(tab, idx);
	}
	return err_ok(rm);
}

// re-index just the dirty files (and drop the deleted ones) under the
// caller's lock. new stats reach the retained table only for files the
// workers actually indexed, so a failed file keeps its old stat and is
// retried at the next event. returns true when anything was indexed or
// removed (the highlight file is then regenerated whole). `force`
// skips the workers' sync_current gate, re-indexing stat-unchanged files
static bool
sync_refresh_dirty(Os *os, AppCtx *ctx, Str root, Str index, Str seg_dir, FileTable *tab, Arena *perm, StrVec *dirty, StrVec *del, Arena *req, bool force)
{
	Out *err = ctx->err;
	bool changed = false;
	dirty->len = strs_sortuniq(dirty->data, dirty->len);
	del->len = strs_sortuniq(del->data, del->len);

	// deletions first: a path in both sets ends as a fresh add
	for (Size i = 0; i < del->len; ++i) {
		if (sync_delete_rel(os, seg_dir, tab, err, del->data[i], *req)) {
			changed = true;
		}
	}

	// pre-stat into a work temp array first, so no table index moves
	// while the queue is being built: 0 ok, 1 missing, 2 skip
	u8 *state = arena_array_zero(req, u8, dirty->len);
	OsStat *fresh = arena_array_zero(req, OsStat, dirty->len);
	for (Size i = 0; i < dirty->len; ++i) {
		Str rel = dirty->data[i];
		u8 lang = lang_of(rel);
		if (lang != LANG_NONE && tab->langs[lang] == NULL) {
			state[i] = 2; // no grammar: nothing to index until a full refresh loads it
			continue;
		}
		Arena tmp = *req;
		Str abs = path_join(&tmp, root, rel);
		OsStat stt = os_stat(os, abs, 0, tmp);
		if (!err_ok(stt.err)) {
			if (stt.err.code == OS_ERR_MISSING) {
				state[i] = 1;
			} else {
				out_strv(err, S("dexter: "), rel, S(": "), stt.err.text, S("\n"));
				state[i] = 2;
			}
			continue;
		}
		if (stt.kind != OS_FILE) {
			out_strv(err, S("dexter: "), rel, S(": not a regular file\n"));
			state[i] = 2;
			continue;
		}
		fresh[i] = stt;
	}

	// apply missing as deletes, insert newcomers, then queue by index
	StatSave *saves = arena_array(req, StatSave, dirty->len);
	Size *queue = arena_array(req, Size, dirty->len);
	Size nq = 0;
	for (Size i = 0; i < dirty->len; ++i) {
		Str rel = dirty->data[i];
		if (state[i] == 1) {
			if (sync_delete_rel(os, seg_dir, tab, err, rel, *req)) {
				changed = true;
			}
			continue;
		}
		if (state[i] != 0) {
			continue;
		}
		if (filetab_find(tab, rel) < 0) {
			filetab_insert(tab, perm, str_dup(perm, rel));
		}
		Size idx = filetab_find(tab, rel);
		ASSERT(idx >= 0);
		saves[nq] = (StatSave){ .idx = idx, .old = tab->stats[idx] };
		tab->stats[idx] = fresh[i];
		queue[nq++] = idx;
	}
	FileOutcome *outcomes = arena_array_zero(req, FileOutcome, tab->files.len);
	// OUT_PENDING is 0, so the zeroed array already reads as queued: only
	// the dirty files below may pend, or every dirty refresh re-indexes
	// the whole table (force skips the sync_current gate)
	for (Size i = 0; i < tab->files.len; ++i) {
		outcomes[i].code = OUT_SILENT;
	}
	for (Size q = 0; q < nq; ++q) {
		outcomes[queue[q]].code = OUT_PENDING;
		outcomes[queue[q]].keep = true;
	}
	SyncJob job = { .os = os, .files = &tab->files, .stats = tab->stats,
		.outcomes = outcomes, .root = root, .seg_dir = seg_dir,
		.langs = tab->langs, .force = force };
	sync_run_queue(os, ctx, &job, *req, nq < 8);

	// replay in name order (the dirty list was sorted, so queue indices
	// ascend): restore the old stat of anything not indexed, and collect
	// removals for after the loop so no queued index moves under us
	Size *remove_at = arena_array(req, Size, nq);
	Size nrem = 0;
	for (Size q = 0; q < nq; ++q) {
		Size idx = queue[q];
		FileOutcome *oc = &outcomes[idx];
		switch (oc->code) {
		case OUT_INDEXED:
			changed = true;
			break;
		case OUT_REMOVED:
		case OUT_SILENT:
			if (!oc->keep) {
				remove_at[nrem++] = idx;
			}
			break;
		case OUT_ERROR:
			tab->stats[idx] = saves[q].old;
			out_strv(err, S("dexter: "), tab->files.data[idx], S(": "), oc->err.text, S("\n"));
			break;
		default:
			tab->stats[idx] = saves[q].old;
			break;
		}
	}
	for (Size r = nrem; r > 0; --r) {
		filetab_remove(tab, remove_at[r - 1]);
		changed = true;
	}
	out_flush(err);
	if (changed) {
		OsError he = sync_maybe_highlight(os, index, seg_dir, err, *req);
		if (!err_ok(he)) {
			out_flush(err);
		}
	}
	return changed;
}

static int
sync_refresh_disc(Os *os, AppCtx *ctx, Str root, Str index, Out *out, Out *err, Arena *keep, FileTable *tab, DiscoverIn pre, Arena scratch)
{
	// `keep` retains the file table in the caller's long-lived arena while
	// `scratch` is the transient stream; the two must be disjoint ranges,
	// never one bump front under two names (the CLI passes keep == NULL
	// and every allocation aliases the single scratch stream, as before)
	ASSERT((keep == NULL) == (tab == NULL));
	if (keep != NULL) {
		ASSERT(keep->end <= scratch.beg || scratch.end <= keep->beg);
	}
	FormatRes fmt = sync_format(os, index, scratch);
	if (!err_ok(fmt.err)) {
		out_strv(err, S("dexter: cannot prepare index: "), fmt.err.text, S("\n"));
		return 1;
	}
	bool fmt_reset = fmt.reset;

	// a pre-discovered list is borrowed from the caller's work arena:
	// sorted in place below, and the retained branch dups inserts into
	// `keep`, so nothing in `tab` points into it past this call
	DiscoverRes disc = pre.has_disc ? pre.disc : sync_discover(os, &scratch, root);
	if (!err_ok(disc.err)) {
		out_strv(err, S("dexter: cannot list sources: "), disc.err.text, S("\n"));
		return 1;
	}
	sort_str(disc.files.data, disc.files.len);
	StrVec files;
	GrammarFn **langs;
	OsStat *stats;
	if (tab != NULL) {
		// diff-reuse the retained table: discovery ran in scratch, and
		// the merge keeps the path copies and stats slots of surviving
		// files, duping only inserts into keep — a refresh therefore
		// leaks nothing per call beyond amortized array growth
		Str *data;
		Size nold = tab->files.len;
		filetab_grow(tab, keep, disc.files.len);
		data = tab->files.data;
		if (tab->stats == NULL) {
			tab->stats = arena_array_zero(keep, OsStat, tab->files.cap);
		}
		Size w = 0, i = 0, j = 0;
		while (j < disc.files.len) {
			if (i < nold && str_cmp(data[i], disc.files.data[j]) < 0) {
				++i;
			} else if (i < nold && str_eq(data[i], disc.files.data[j])) {
				data[w++] = data[i++];
				++j;
			} else {
				data[w++] = str_dup(keep, disc.files.data[j]);
				++j;
			}
		}
		tab->files.len = w;
		for (Size k = 0; k < tab->files.len; ++k) {
			tab->stats[k] = (OsStat){0}; // the stat pass refills the slots it settles
		}
		tab->git = disc.git;
		if (tab->langs == NULL) {
			tab->langs = arena_array_zero(keep, GrammarFn *, LANG_COUNT);
		}
		langs = tab->langs;
		for (Size lang = 0; lang < LANG_COUNT; ++lang) {
			langs[lang] = NULL; // parse_init_langs fills only loaded slots
		}
		files = tab->files;
		stats = tab->stats;
	} else {
		files = disc.files;
		langs = arena_array_zero(&scratch, GrammarFn *, LANG_COUNT);
		stats = NULL; // allocated below, as before
	}
	InitLangsRes init = parse_init_langs(os, &scratch, files, langs);
	i32 needed = 0;
	for (Size i = 0; i < files.len; ++i) {
		u8 lang = lang_of(files.data[i]);
		if (lang != LANG_NONE) {
			needed |= (i32)1 << lang;
		}
	}
	// a missing grammar skips its language loudly: its files drop out of
	// `live` below, so the sweep removes their segments and no stale
	// answers survive; only a tree with no grammar at all is fatal
	Str first_lib = {0};
	Str first_err = {0};
	for (Size lang = LANG_C; lang < LANG_COUNT; ++lang) {
		i32 bit = (i32)1 << lang;
		if ((needed & bit) == 0 || (init.loaded & bit) != 0) {
			continue;
		}
		Str what = lang == LANG_CPP ? S("C++") : S("C");
		Str lib = LANG_LIBS[lang].lib;
		out_strv(err, S("dexter: cannot load grammar for "), what, S(" ("), lib,
			S("): "), init.err[lang].text, S("; skipping "), what, S(" files\n"));
		if (first_lib.s == NULL) {
			first_lib = lib;
			first_err = init.err[lang].text;
		}
	}
	if (needed != 0 && init.loaded == 0) {
		out_strv(err, S("dexter: no tree-sitter grammar available; install the grammar for your language (e.g. "),
			first_lib, S("): "), first_err, S("\n"));
		out_flush(err);
		return 1;
	}
	if (tab == NULL) {
		stats = arena_array_zero(&scratch, OsStat, files.len);
	}
	FileOutcome *outcomes = arena_array_zero(&scratch, FileOutcome, files.len);
	Str seg_dir = path_join(&scratch, index, S("seg"));

	// serial stat pass: missing and unreadable files settle here, regular
	// files queue for the workers (oc->code stays OUT_PENDING until then)
	Size nq = 0;
	for (Size i = 0; i < files.len; ++i) {
		Arena tmp = scratch;
		Str rel = files.data[i];
		FileOutcome *oc = &outcomes[i];
		u8 lang = lang_of(rel);
		if (lang != LANG_NONE && langs[lang] == NULL) {
			oc->code = OUT_SKIPPED;
			continue;
		}
		Str abs = path_join(&tmp, root, rel);
		OsStat stt = os_stat(os, abs, 0, tmp);
		stats[i] = stt;
		if (!err_ok(stt.err)) {
			if (stt.err.code == OS_ERR_MISSING) {
				Str seg_path = segment_path(&tmp, seg_dir, rel);
				OsError rm = sync_unlink_seg(os, seg_path, tmp);
				if (err_ok(rm)) {
					oc->code = OUT_REMOVED;
				} else if (rm.code != OS_ERR_MISSING) {
					oc->code = OUT_ERROR;
					oc->err = rm;
				} else {
					oc->code = OUT_SILENT;
				}
				continue;
			}
			oc->code = OUT_ERROR;
			oc->err = stt.err;
			oc->keep = true;
			continue;
		}
		if (stt.kind != OS_FILE) {
			oc->code = OUT_ERROR;
			oc->err = err_fail(S("not a regular file"));
			oc->keep = true;
			continue;
		}
		oc->keep = true;
		++nq;
	}

	if (nq > 0) {
		SyncJob job = { .os = os, .files = &files, .stats = stats,
			.outcomes = outcomes, .root = root, .seg_dir = seg_dir,
			.langs = langs };
		sync_run_queue(os, ctx, &job, scratch, false);
	}

	// replay outcomes in name order: byte-identical to the serial loop
	SyncStats st = {0};
	st.files = files.len;
	for (Size i = 0; i < files.len; ++i) {
		FileOutcome *oc = &outcomes[i];
		Str rel = files.data[i];
		switch (oc->code) {
		case OUT_INDEXED:
			st.indexed++;
			out_strv(out, S("indexed "), rel, S("\n"));
			break;
		case OUT_SKIPPED:
			st.skipped++;
			break;
		case OUT_REMOVED:
			st.removed++;
			out_strv(out, S("removed "), rel, S("\n"));
			break;
		case OUT_ERROR:
			st.errors++;
			out_strv(err, S("dexter: "), rel, S(": "), oc->err.text, S("\n"));
			break;
		case OUT_SILENT:
			break;
		default:
			ASSERT(0); // a queued file always gets its outcome from a worker
		}
	}

	StrVec live = {0};
	for (Size i = 0; i < files.len; ++i) {
		if (outcomes[i].keep) {
			*vec_push(&live, &scratch) = files.data[i];
		}
	}

	OsError sweep = sync_sweep(os, seg_dir, &live, &st, out, scratch);
	if (!err_ok(sweep)) {
		st.errors++;
		out_strv(err, S("dexter: cannot sweep index: "), sweep.text, S("\n"));
	}
	Str hl_path = path_join(&scratch, index, S("highlight.vim"));
	OsStat hl = os_stat(os, hl_path, 0, scratch);
	bool hl_missing = !err_ok(hl.err) || hl.kind != OS_FILE;
	if (st.indexed + st.removed > 0 || fmt_reset || hl_missing) {
		OsError he = sync_maybe_highlight(os, index, seg_dir, err, scratch);
		if (!err_ok(he)) {
			st.errors++;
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
	return st.errors > 0 ? 1 : 0;
}

static int
sync_refresh(Os *os, AppCtx *ctx, Str root, Str index, Out *out, Out *err, Arena *keep, FileTable *tab, Arena scratch)
{
	return sync_refresh_disc(os, ctx, root, index, out, err, keep, tab, (DiscoverIn){0}, scratch);
}

static int
sync_finish(Os *os, iptr lock_fd, int status, Out *out, Out *err)
{
	OsError close_err = os_close(os, lock_fd);
	if (!err_ok(close_err)) {
		out_strv(err, S("dexter: cannot unlock index: "), close_err.text, S("\n"));
		status = 1;
	}
	out_flush(out);
	out_flush(err);
	if (out->err || err->err) {
		return 1;
	}
	return status;
}

static int
sync_update_disc(Os *os, AppCtx *ctx, Str root, Str index, Out *out, Out *err, Arena *keep, FileTable *tab, DiscoverIn pre, Arena scratch)
{
	OsLock lock = sync_lock_index(os, index, err, scratch);
	if (!err_ok(lock.err)) {
		out_flush(err);
		return 1;
	}
	int status = sync_refresh_disc(os, ctx, root, index, out, err, keep, tab, pre, scratch);
	return sync_finish(os, lock.fd, status, out, err);
}

static int
sync_update(Os *os, AppCtx *ctx, Str root, Str index, Out *out, Out *err, Arena *keep, FileTable *tab, Arena scratch)
{
	return sync_update_disc(os, ctx, root, index, out, err, keep, tab, (DiscoverIn){0}, scratch);
}

static int
cmd_init(Os *os, AppCtx *ctx, Cli cli)
{
	Arena a = ctx->work;
	Out *out = ctx->out;
	Out *err = ctx->err;

	PathRes root = sync_init_root(os, &a, ctx, cli.root);
	if (root.path.s == NULL) {
		out_strv(err, S("dexter: cannot initialize ROOT: "), root.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	Str index = path_join(&a, root.path, S(".dexter"));
	OsStat marker = os_stat(os, index, 0, a);
	// ensure only a missing index: an existing one is locked as-is, so the
	// layout check below still finds a missing seg/ and takes the repair path
	OsLock lock;
	if (!err_ok(marker.err)) {
		lock = sync_lock_index(os, index, err, a);
	} else {
		lock = sync_lock_file(os, index, err, a);
	}
	if (!err_ok(lock.err)) {
		out_flush(err);
		return 1;
	}
	if (sync_layout_current(os, index, a)) {
		int status = sync_finish(os, lock.fd, 0, out, err);
		if (status != 0) {
			return status;
		}
		out_str(out, S("already initialized\n"));
		out_flush(out);
		return out->err ? 1 : 0;
	}
	OsError ensure = sync_ensure(os, index, a);
	if (!err_ok(ensure)) {
		UNUSED(os_close(os, lock.fd));
		out_strv(err, S("dexter: cannot prepare index: "), ensure.text, S("\n"));
		out_flush(err);
		return 1;
	}
	int status = sync_refresh(os, ctx, root.path, index, out, err, NULL, NULL, a);
	return sync_finish(os, lock.fd, status, out, err);
}
