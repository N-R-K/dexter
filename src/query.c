// query stage: read the segments and answer (included by dexter.c)

//// declarations

// which records a command answers: one bit per parse attribute. a segment's
// attr byte is untrusted, so query_seg bounds it before the shift
enum { Q_ALL = 0xFF, Q_DEF = 1 << PA_DEF, Q_CALL = 1 << PA_CALL };

// where each line of a source starts, so a hit's text is one slice whatever
// order the records come in (a common name hits thousands of times)
typedef struct { u32 *data; Size len, cap; } LineVec;

// a name's place in a segment: `idx` is -1 when it is absent, `ok` is false when
// the table itself is damaged
typedef struct { i32 idx; bool ok; } NameHit;

static LineVec src_line_map(Arena *a, Str src);
static Str     src_line(Str src, LineVec lines, u32 line);
static NameHit seg_bsearch(Str seg, SegHead h, Str name);
static bool    query_seg(Os *os, Arena scratch, Str root, Out *out, Str seg,
                         Str query, u8 attr_mask);
static int     cmd_lookup(Os *os, AppCtx *ctx, Str *args, Size nargs,
                          u8 attr_mask, Str cmd_name);
static int     cmd_def(Os *os, AppCtx *ctx, Str *args, Size nargs);
static int     cmd_refs(Os *os, AppCtx *ctx, Str *args, Size nargs);
static int     cmd_callers(Os *os, AppCtx *ctx, Str *args, Size nargs);
static int     cmd_vim_highlight(Os *os, AppCtx *ctx, Str *args, Size nargs);

//// lookup

static LineVec
src_line_map(Arena *a, Str src)
{
	LineVec ret = {0};
	*vec_push(&ret, a) = 0;
	for (Size i = 0; i < src.len; ++i) {
		if (src.s[i] == '\n') {
			*vec_push(&ret, a) = CAST(u32, i + 1);
		}
	}
	return ret;
}

// the `line`-th line (1-based) of `src` without its ending, empty when the source
// has no such line: the file may have changed since the sync
static Str
src_line(Str src, LineVec lines, u32 line)
{
	if (line == 0 || (u64)line > (u64)lines.len) {
		return (Str){0};
	}
	Str rest = str_shave(src, CAST(Size, lines.data[line - 1]), STR_HEAD);
	Str text = str_chop(rest, '\n', 0x0).head;
	if (text.len > 0 && text.s[text.len - 1] == '\r') {
		text.len--;
	}
	return text;
}

// the segment's sorted name table searched in place, so no Str array has to be
// built for it. the seg dir is user-writable, so the table is untrusted: every
// offset is bounded by the blob and a name with no NUL in the blob is damage.
static NameHit
seg_bsearch(Str seg, SegHead h, Str name)
{
	NameHit ret = { .idx = -1 };
	const u8 *blob = seg.s + SEG_HEADER_LEN + h.path.len;
	const u8 *table = blob + h.names_bytes;
	Size lo = 0;
	Size hi = CAST(Size, h.name_count);
	while (lo < hi) {
		Size mid = lo + (hi - lo) / 2;
		i64 off = load_i32le(table + mid * SIZEOF(i32));
		if (off < 0 || off >= h.names_bytes) {
			return ret;
		}
		Str rest = { (u8 *)blob + off, CAST(Size, h.names_bytes - off) };
		Size end = str_index(rest, 0x0, 0x0);
		if (end < 0) {
			return ret; // the name runs into the offset table
		}
		Str got = { rest.s, end };
		int cmp = str_cmp(got, name);
		if (cmp < 0) {
			lo = mid + 1;
		} else if (cmp > 0) {
			hi = mid;
		} else {
			ret.idx = CAST(i32, mid);
			ret.ok = true;
			return ret;
		}
	}
	ret.ok = true; // a clean walk that found nothing
	return ret;
}

// true when the segment could not be used: stale format or damage that leaves
// the answer incomplete
static bool
query_seg(Os *os, Arena scratch, Str root, Out *out, Str seg, Str query, u8 attr_mask)
{
	SegHead h = segment_head(seg);
	if (!h.ok) {
		return true;
	}
	Size nrecs = CAST(Size, h.rec_count);
	NameHit hit = seg_bsearch(seg, h, query);
	if (!hit.ok) {
		return true;
	}
	if (hit.idx < 0) {
		return false;
	}
	const u8 *table = seg.s + SEG_HEADER_LEN + h.path.len + h.names_bytes;
	i32 want = load_i32le(table + CAST(Size, hit.idx) * SIZEOF(i32)); // blob offset
	const u8 *recs = table + CAST(Size, h.name_count) * SIZEOF(i32);

	Str abs = path_join(&scratch, root, h.path);
	OsFile src = os_read_file(os, &scratch, abs);
	LineVec lines = {0};
	if (err_ok(src.err)) {
		lines = src_line_map(&scratch, src.text);
	}
	for (Size i = 0; i < nrecs; ++i) {
		const u8 *rec = recs + i * SEG_REC_LEN;
		if (load_i32le(rec) != want) {
			continue;
		}
		u8 attr = rec[11];
		if (attr >= 8) {
			return true; // an attr outside the attribute set is damage, not a miss
		}
		if (!(attr_mask & (1u << attr))) {
			continue;
		}
		u32 line = load_u32le(rec + 4);
		out_str(out, abs);
		out_str(out, S(":"));
		out_i64(out, line);
		out_str(out, S(":"));
		out_i64(out, load_u16le(rec + 8));
		out_str(out, S(": "));
		out_str(out, src_line(src.text, lines, line));
		out_str(out, S("\n"));
	}
	return false;
}

//// commands

// the three query commands are one read path over an attribute mask: `refs`
// answers everything, `def` definitions only, `callers` call sites only
static int
cmd_lookup(Os *os, AppCtx *ctx, Str *args, Size nargs, u8 attr_mask, Str cmd_name)
{
	Str root_arg = {0};
	Str path_arg = {0};
	OptCtx o = { .args = args, .nargs = nargs };
	while (opt_next(&o)) {
		Str arg = {0};
		if (opt(&o, 0, S("root")) && opt_arg(&o, &arg)) {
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
	if (o.nargs != 1) {
		Out *err = out_create(&ctx->mem, os, 2, 1024);
		out_strv(err, S("dexter: "), cmd_name, S(" needs one NAME\n"));
		out_flush(err);
		return 2;
	}
	Str query = o.args[0];

	Arena a = ctx->mem;
	Out *out = out_create(&a, os, 1, 1 << 14);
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
	Str seg_dir = path_join(&a, index, S("seg"));

	// a query never creates, writes or locks anything: the seg listing says
	// whether an index is there at all
	OsListing ls = os_listing(os, &a, seg_dir);
	if (!err_ok(ls.err)) {
		out_strv(err, S("dexter: no index for "), root.path, S(" (run dexter sync)\n"));
		out_flush(err);
		return 1;
	}
	bool stale = false;
	for (Size i = 0; i < ls.len; ++i) {
		Arena scratch = a; // the same front each round: a segment's reads at a time
		Str seg_name = ls.data[i].name;
		if (!str_match(seg_name, S(".seg"), STR_TAIL)) {
			continue;
		}
		Str seg_path = path_join(&scratch, seg_dir, seg_name);
		OsFile seg = os_read_file(os, &scratch, seg_path);
		if (!err_ok(seg.err)) {
			// a racing sync unlinks segments; any other refusal is damage
			stale |= seg.err.code != OS_ERR_MISSING;
			continue;
		}
		stale |= query_seg(os, scratch, root.path, out, seg.text, query, attr_mask);
	}
	out_flush(out);
	if (stale) {
		out_str(err, S("dexter: index out of date (run dexter sync)\n"));
	}
	out_flush(err);
	if (out->err || err->err) { // a lost write loses the answer
		return 1;
	}
	return 0;
}

static int
cmd_def(Os *os, AppCtx *ctx, Str *args, Size nargs)
{
	return cmd_lookup(os, ctx, args, nargs, Q_DEF, S("def"));
}

static int
cmd_refs(Os *os, AppCtx *ctx, Str *args, Size nargs)
{
	return cmd_lookup(os, ctx, args, nargs, Q_ALL, S("refs"));
}

static int
cmd_callers(Os *os, AppCtx *ctx, Str *args, Size nargs)
{
	return cmd_lookup(os, ctx, args, nargs, Q_CALL, S("callers"));
}

// the cached syntax-keyword file `dexter sync` writes: print its path and let
// the Vim glue source it. Read only, like the other queries
static int
cmd_vim_highlight(Os *os, AppCtx *ctx, Str *args, Size nargs)
{
	Str root_arg = {0};
	Str path_arg = {0};
	OptCtx o = { .args = args, .nargs = nargs };
	Arena scratch = ctx->mem;
	Out *err = out_create(&scratch, os, 2, 1024);

	while (opt_next(&o)) {
		Str arg = {0};
		if (opt(&o, 0, S("root")) && opt_arg(&o, &arg)) {
			root_arg = arg;
		} else if (opt(&o, 0, S("path")) && opt_arg(&o, &arg)) {
			path_arg = arg;
		}
	}
	if (o.err) {
		out_strv(err, S("dexter: option `"), o.flag, S("`: "), OPT_ERR_MSG[o.err], S("\n"));
		out_flush(err);
		return 2;
	}
	if (o.nargs > 0) {
		out_strv(err, S("dexter: vim-highlight takes no NAME\n"));
		out_flush(err);
		return 2;
	}

	PathRes root = sync_root(os, &scratch, ctx, root_arg, path_arg);
	if (root.path.s == NULL) {
		out_strv(err, S("dexter: "), root.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	PathRes cache = sync_cache_base(&scratch, ctx);
	if (cache.path.s == NULL) {
		out_strv(err, S("dexter: "), cache.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	Str index = sync_index_dir(&scratch, cache.path, root.path);

	// the format marker says an index is there at all, like the queries use the
	// seg listing; a missing or foreign one means sync has not run here
	Str fmt_path = path_join(&scratch, index, S("format"));
	OsFile fmt = os_read_file(os, &scratch, fmt_path);
	u8 hex[16];
	Str want = hex_u64(hex, SEG_FORMAT);
	if (!err_ok(fmt.err) || !str_eq(fmt.text, want)) {
		out_strv(err, S("dexter: no index for "), root.path, S(" (run dexter sync)\n"));
		out_flush(err);
		return 1;
	}

	Str hl = path_join(&scratch, index, S("highlight.vim"));
	OsStat st = os_stat(os, scratch, hl);
	if (!err_ok(st.err) || st.kind != OS_FILE) {
		out_strv(err, S("dexter: no highlight cache for "), root.path, S(" (run dexter sync)\n"));
		out_flush(err);
		return 1;
	}

	Out *out = out_create(&scratch, os, 1, 1024);
	out_str(out, hl);
	out_str(out, S("\n"));
	out_flush(out);
	return out->err ? 1 : 0;
}
