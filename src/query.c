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
typedef struct { Str root; Str index; bool ok; } QueryReady;

static LineVec src_line_map(Arena *a, Str src);
static Str     src_line(Str src, LineVec lines, u32 line);
static NameHit seg_bsearch(Str seg, SegHead h, Str name);
static bool    query_seg(Os *os, Str root, Out *out, Str seg,
                         Str query, u8 attr_mask, Arena scratch);
static QueryReady query_prepare(Os *os, Arena *a, AppCtx *ctx, Cli cli);
static int     cmd_lookup(Os *os, AppCtx *ctx, Cli cli, u8 attr_mask);
static int     cmd_def(Os *os, AppCtx *ctx, Cli cli);
static int     cmd_refs(Os *os, AppCtx *ctx, Cli cli);
static int     cmd_callers(Os *os, AppCtx *ctx, Cli cli);
static int     cmd_vim_highlight(Os *os, AppCtx *ctx, Cli cli);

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
query_seg(Os *os, Str root, Out *out, Str seg, Str query, u8 attr_mask, Arena scratch)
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

// the returned root and index stay allocated in `a` for the query that follows
static QueryReady
query_prepare(Os *os, Arena *a, AppCtx *ctx, Cli cli)
{
	QueryReady ret = {0};
	IndexRes found = sync_find(os, a, ctx, cli.path);
	if (found.root.s == NULL) {
		out_strv(ctx->err, S("dexter: "), found.err.text, S("\n"));
		out_flush(ctx->err);
		return ret;
	}
	// refresh is silent; diagnostics still go to the context's stderr
	Out log = { .fd = -2 };
	if (sync_update(os, found.root, found.index, &log, ctx->err, *a) != 0) {
		return ret;
	}
	ret.root = found.root;
	ret.index = found.index;
	ret.ok = true;
	return ret;
}

// the three query commands are one read path over an attribute mask: `refs`
// answers everything, `def` definitions only, `callers` call sites only
static int
cmd_lookup(Os *os, AppCtx *ctx, Cli cli, u8 attr_mask)
{
	Arena a = ctx->mem;
	Out *out = ctx->out;
	Out *err = ctx->err;
	QueryReady ready = query_prepare(os, &a, ctx, cli);
	if (!ready.ok) {
		return 1;
	}
	Str seg_dir = path_join(&a, ready.index, S("seg"));
	OsListing ls = os_listing(os, &a, seg_dir);
	if (!err_ok(ls.err)) {
		out_strv(err, S("dexter: cannot read index: "), ls.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	bool valid = true;
	for (Size i = 0; i < ls.len; ++i) {
		Arena scratch = a;
		if (!is_segment(ls.data[i])) {
			continue;
		}
		Str seg_path = path_join(&scratch, seg_dir, ls.data[i].name);
		OsFile seg = os_read_file(os, &scratch, seg_path);
		if (!err_ok(seg.err)) {
			valid = false;
			continue;
		}
		valid &= !query_seg(os, ready.root, out, seg.text, cli.name, attr_mask, scratch);
	}
	out_flush(out);
	if (!valid) {
		out_str(err, S("dexter: index changed while querying\n"));
	}
	out_flush(err);
	if (!valid || out->err || err->err) {
		return 1;
	}
	return 0;
}

static int
cmd_def(Os *os, AppCtx *ctx, Cli cli)
{
	return cmd_lookup(os, ctx, cli, Q_DEF);
}

static int
cmd_refs(Os *os, AppCtx *ctx, Cli cli)
{
	return cmd_lookup(os, ctx, cli, Q_ALL);
}

static int
cmd_callers(Os *os, AppCtx *ctx, Cli cli)
{
	return cmd_lookup(os, ctx, cli, Q_CALL);
}

// print the refreshed syntax-keyword file and let the Vim glue source it
static int
cmd_vim_highlight(Os *os, AppCtx *ctx, Cli cli)
{
	Arena a = ctx->mem;
	Out *out = ctx->out;
	QueryReady ready = query_prepare(os, &a, ctx, cli);
	if (!ready.ok) {
		return 1;
	}
	Str hl = path_join(&a, ready.index, S("highlight.vim"));
	out_str(out, hl);
	out_str(out, S("\n"));
	out_flush(out);
	return out->err ? 1 : 0;
}
