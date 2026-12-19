// query stage: read the segments and answer

//// declarations

// where each line of a source starts, so a hit's text is one slice whatever
// order the records come in (a common name hits thousands of times)
typedef struct { i32 *data; Size len, cap; } LineVec;

typedef struct { Str root; Str index; bool ok; } QueryReady;

// the scope an --at query resolved to, compared by name text because a scope's
// blob offset differs per segment: `use` is false for a name-wide answer, and
// `only_buf` (a resolved local, which lives in the cursor's file) restricts
// the emit scan to the buffer's segment, `buf_rel`
typedef struct { bool use; bool only_buf; Str scope; Str buf_rel; } AtRes;

//// lookup

static LineVec
src_line_map(Arena *a, Str src)
{
	LineVec ret = {0};
	*vec_push(&ret, a) = 0;
	for (Size i = 0; i < src.len; ++i) {
		if (src.s[i] == '\n') {
			*vec_push(&ret, a) = CAST(i32, i + 1);
		}
	}
	return ret;
}

// the `line`-th line (1-based) of `src` without its ending, empty when the source
// has no such line: the file may have changed since the sync
static Str
src_line(Str src, LineVec lines, Size line)
{
	if (line < 1 || line > lines.len) {
		return (Str){0};
	}
	Str rest = str_shave(src, lines.data[line - 1], STR_HEAD);
	Str text = str_chop(rest, '\n', 0x0).head;
	if (str_match(text, S("\r"), STR_TAIL)) {
		text.len--;
	}
	return text;
}

// the first record index whose name offset is not less than `want`, in
// records sorted by name offset (segment_data_ok rejects any other order)
static Size
recs_lower_bound(Str recs, Size nrecs, i32 want)
{
	Size lo = 0;
	Size hi = nrecs;
	while (lo < hi) {
		Size mid = lo + (hi - lo) / 2;
		if (load_i32le(recs.s + mid * SEG_REC_LEN) < want) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return lo;
}

// true when the segment could be used and the answer is complete; false on
// stale format or damage that leaves the answer incomplete
static bool
seg_query(Os *os, Str root, Out *out, Str front, SegHead head, Str recs, Str query, u8 attr_mask, AtRes at, int mode, Arena scratch)
{
	ASSERT(head.ok && recs.s != NULL);
	if (at.only_buf && !str_eq(head.path, at.buf_rel)) {
		return true; // a resolved local lives in the cursor's own segment
	}
	Size nrecs = CAST(Size, head.rec_count);
	OffHit hit = segment_name_off(front, head, query);
	if (!hit.ok) {
		return false;
	}
	i32 want = hit.off;
	if (want < 0) {
		return true;
	}

	Str abs = path_join(&scratch, root, head.path);
	// session hits carry no source text; a CLI hit pays for its own file's text
	// on the first record that emits, so a masked query leaves the rest unread
	OsFile src = {0};
	LineVec lines = {0};
	bool want_src = mode == LOOKUP_CLI;
	for (Size i = recs_lower_bound(recs, nrecs, want); i < nrecs; ++i) {
		const u8 *rec = recs.s + i * SEG_REC_LEN;
		if (load_i32le(rec) != want) {
			break;
		}
		u8 attr = rec[15];
		if (attr >= 8) {
			return false; // an attr outside the attribute set is damage, not a miss
		}
		if (!(attr_mask & (1u << attr))) {
			continue;
		}
		if (at.use) {
			ScopeHit sh = segment_scope_str(front, head, load_i32le(rec + 4));
			if (!sh.ok) {
				return false;
			}
			if (!str_eq(sh.text, at.scope)) {
				continue;
			}
		}
		i32 line = load_i32le(rec + 8);
		if (mode == LOOKUP_TSV) {
			out_str_pct(out, abs);
			out_str(out, S("\t"));
			out_i64(out, line);
			out_str(out, S("\t"));
			out_i64(out, load_u16le(rec + 12));
			out_str(out, S("\n"));
		} else {
			if (want_src) {
				src = read_source_file(os, &scratch, abs);
				if (err_ok(src.err)) {
					lines = src_line_map(&scratch, src.text);
				}
				want_src = false;
			}
			out_str(out, abs);
			out_str(out, S(":"));
			out_i64(out, line);
			out_str(out, S(":"));
			out_i64(out, load_u16le(rec + 12));
			out_str(out, S(": "));
			out_str(out, src_line(src.text, lines, line));
			out_str(out, S("\n"));
		}
	}
	return true;
}

// resolve an --at cursor to the scope its definitions are restricted to: the
// record under the cursor is found in the buffer file's own segment (named by
// the hash of its root-relative path), then definitions of the name in that
// segment are preferred in that record's scope, then file-scope definitions
// anywhere; with neither, the answer stays name-wide. scoped to the buffer
// segment only, so a same-named function in another file cannot match. `def`
// takes any resolved scope; `refs` and `assign` only a non-empty one whose
// definition is a local variable or parameter, since a global's uses live in
// many scopes (and an assign record carries its enclosing function, never
// the empty file scope, so strict scoping would answer nothing for globals). a
// field use (`p.x`) never resolves: the parser cannot know its struct, so a
// same-named local must not claim it. a miss anywhere leaves `use` false,
// which is today's name-only answer
static AtRes
resolve_at(Os *os, Str seg_dir, Str buf_rel, Cli cli, OsListing ls, SegsStore *store, Arena *a, u8 attr_mask)
{
	AtRes ret = {0};
	Str cursor_scope = {0};
	bool found = false;
	{
		// read into `*a` itself: the scope dup below then allocates past the
		// segment instead of over its start
		Str seg_path = segment_path(a, seg_dir, buf_rel);
		SegLoad p = segment_load(store, os, a, seg_path, 0x0);
		if (!p.ok || !str_eq(p.head.path, buf_rel)) {
			return ret;
		}
		OffHit hit = segment_name_off(p.front, p.head, cli.name);
		if (!hit.ok || hit.off < 0) {
			return ret;
		}
		SegLoad l = p.recs.s != NULL ? p : segment_load(store, os, a, seg_path, SEGS_WANT_RECS);
		if (!l.ok) {
			return ret;
		}
		if (p.recs.s == NULL) {
			hit = segment_name_off(l.front, l.head, cli.name);
			if (!hit.ok || hit.off < 0) {
				return ret;
			}
		}
		for (Size i = recs_lower_bound(l.recs, CAST(Size, l.head.rec_count), hit.off); i < CAST(Size, l.head.rec_count); ++i) {
			const u8 *rec = l.recs.s + i * SEG_REC_LEN;
			if (load_i32le(rec) != hit.off) {
				break;
			}
			u16 col = load_u16le(rec + 12);
			Size at = cli.at_col;
			Size beg = col;
			if (CAST(Size, load_i32le(rec + 8)) == cli.at_line && beg <= at &&
			    at < beg + cli.name.len) {
				if (rec[14] == PK_FIELD && rec[15] != PA_DEF) {
					return ret; // a field use: name-wide, as today
				}
				ScopeHit sh = segment_scope_str(l.front, l.head, load_i32le(rec + 4));
				if (!sh.ok) {
					return ret;
				}
				cursor_scope = str_dup(a, sh.text);
				found = true;
				break;
			}
		}
	}
	if (!found) {
		return ret;
	}
	bool match_s = false, has_empty = false;
	bool local_s = false, local_empty = false;
	for (Size i = 0; i < ls.len; ++i) {
		Arena scratch = *a;
		if (!is_segment(ls.data[i])) {
			continue;
		}
		Str seg_path = path_join(&scratch, seg_dir, ls.data[i].name);
		SegLoad p = segment_load(store, os, &scratch, seg_path, 0x0);
		if (!p.ok) {
			continue;
		}
		bool in_buf = str_eq(p.head.path, buf_rel);
		OffHit hit = segment_name_off(p.front, p.head, cli.name);
		if (!hit.ok || hit.off < 0) {
			continue;
		}
		SegLoad l = p.recs.s != NULL ? p : segment_load(store, os, &scratch, seg_path, SEGS_WANT_RECS);
		if (!l.ok) {
			continue;
		}
		if (p.recs.s == NULL) {
			hit = segment_name_off(l.front, l.head, cli.name);
			if (!hit.ok || hit.off < 0) {
				continue;
			}
		}
		for (Size j = recs_lower_bound(l.recs, CAST(Size, l.head.rec_count), hit.off); j < CAST(Size, l.head.rec_count); ++j) {
			const u8 *rec = l.recs.s + j * SEG_REC_LEN;
			if (load_i32le(rec) != hit.off) {
				break;
			}
			if (rec[15] != PA_DEF) {
				continue;
			}
			i32 soff = load_i32le(rec + 4);
			ScopeHit sh = segment_scope_str(l.front, l.head, soff);
			if (!sh.ok) {
				continue;
			}
			bool local = rec[14] == PK_VAR || rec[14] == PK_PARAM;
			if (in_buf && str_eq(sh.text, cursor_scope)) {
				match_s = true;
				local_s = local_s || local;
			}
			if (soff == -1) {
				has_empty = true;
				local_empty = local_empty || local;
			}
		}
	}
	Str dscope;
	bool dlocal;
	if (match_s) {
		dscope = cursor_scope;
		dlocal = local_s;
	} else if (has_empty) {
		dscope = (Str){0};
		dlocal = local_empty;
	} else {
		return ret; // no definition in either scope: name-wide, as today
	}
	if (attr_mask == Q_DEF ||
	    ((attr_mask == Q_ALL || attr_mask == Q_ASSIGN) && dscope.len > 0 && dlocal))
	{
		ret.use = true;
		ret.scope = dscope;
	}
	if (ret.use && dscope.len > 0 && dlocal) {
		ret.only_buf = true; // a local variable or parameter lives in this file
		ret.buf_rel = buf_rel;
	}
	return ret;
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
	Out log = out_silent();
	if (sync_update(os, ctx, found.root, found.index, &log, ctx->err, NULL, NULL, *a) != 0) {
		return ret;
	}
	ret.root = found.root;
	ret.index = found.index;
	ret.ok = true;
	return ret;
}

// scan the index at `root`/`index` for `cli` under `attr_mask`, writing
// hits to the context's stdout in `mode`'s framing. returns 0 on a clean
// scan, 1 when the index could not even be listed, and 2 when the scan
// ran but met damage (the CLI's "index changed while querying"). the
// scan allocates in a working copy of the caller's `scratch` stream
static int
lookup_prepared(Os *os, AppCtx *ctx, Str root, Str index, Cli cli, u8 attr_mask, int mode, SegsStore *store, Arena scratch)
{
	Arena scan = scratch;
	Out *out = ctx->out;
	Out *err = ctx->err;
	Str seg_dir = path_join(&scan, index, S("seg"));
	OsListing ls = os_listing(os, &scan, seg_dir);
	if (!err_ok(ls.err)) {
		out_strv(err, S("dexter: cannot read index: "), ls.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	// the buffer file --path names, as a root-relative path: an --at cursor
	// resolves against it, and `def` orders hits by closeness to it; without
	// one there is no buffer to resolve or order against
	AtRes at = {0};
	Str buf_rel = {0};
	bool have_rel = false;
	if (cli.path.s != NULL && (attr_mask == Q_DEF || (cli.has_at && attr_mask != Q_CALL))) {
		Str abs = path_canon(&scan, ctx->cwd, cli.path);
		if (abs.s != NULL) {
			Str rel = path_rel_under(root, abs);
			if (rel.s != NULL) {
				buf_rel = rel;
				have_rel = true;
			}
		}
		if (cli.has_at && attr_mask != Q_CALL && have_rel && cli.path.s != NULL) {
			at = resolve_at(os, seg_dir, buf_rel, cli, ls, store, &scan, attr_mask);
		}
	}
	bool valid = true;
	if (attr_mask == Q_DEF && have_rel) {
		Size nseg = 0;
		for (Size i = 0; i < ls.len; ++i) {
			if (is_segment(ls.data[i])) {
				++nseg;
			}
		}
		if (nseg > 0) {
			SegOrder *order = arena_array(&scan, SegOrder, nseg);
			Size n = 0;
			for (Size i = 0; i < ls.len; ++i) {
				Arena tmp = scan;
				if (!is_segment(ls.data[i])) {
					continue;
				}
				Str seg_path = path_join(&tmp, seg_dir, ls.data[i].name);
				SegLoad p = segment_load(store, os, &tmp, seg_path, 0x0);
				Size score = 0;
				if (p.ok) {
					score = path_common_score(p.head.path, buf_rel);
				} else {
					valid = false;
				}
				order[n].idx = i;
				order[n].score = score;
				++n;
			}
			sort_segorder(order, nseg);
			for (Size k = 0; k < nseg; ++k) {
				Size i = order[k].idx;
				Arena tmp = scan;
				Str seg_path = path_join(&tmp, seg_dir, ls.data[i].name);
				SegLoad p = segment_load(store, os, &tmp, seg_path, 0x0);
				if (!p.ok) {
					valid = false;
					continue;
				}
				if (at.only_buf && !str_eq(p.head.path, at.buf_rel)) {
					continue;
				}
				OffHit hit = segment_name_off(p.front, p.head, cli.name);
				if (!hit.ok) {
					valid = false;
					continue;
				}
				if (hit.off < 0) {
					continue;
				}
				SegLoad l = p;
				if (attr_mask == Q_DEF && p.defs.s != NULL) { // defs retained in memory
					l.head.rec_count = p.defs.len / SEG_REC_LEN;
					l.recs = p.defs;
				} else {
					l = p.recs.s != NULL ? p : segment_load(store, os, &tmp, seg_path, SEGS_WANT_RECS);
				}
				if (!l.ok) {
					valid = false;
					continue;
				}
				valid &= seg_query(os, root, out, l.front, l.head, l.recs, cli.name, attr_mask, at, mode, tmp);
			}
		}
	} else {
		for (Size i = 0; i < ls.len; ++i) {
			Arena tmp = scan;
			if (!is_segment(ls.data[i])) {
				continue;
			}
			Str seg_path = path_join(&tmp, seg_dir, ls.data[i].name);
			SegLoad p = segment_load(store, os, &tmp, seg_path, 0x0);
			if (!p.ok) {
				valid = false;
				continue;
			}
			if (at.only_buf && !str_eq(p.head.path, at.buf_rel)) {
				continue;
			}
			OffHit hit = segment_name_off(p.front, p.head, cli.name);
			if (!hit.ok) {
				valid = false;
				continue;
			}
			if (hit.off < 0) {
				continue;
			}
			SegLoad l = p;
			if (attr_mask == Q_DEF && p.defs.s != NULL) { // defs retained in memory
				l.head.rec_count = p.defs.len / SEG_REC_LEN;
				l.recs = p.defs;
			} else {
				l = p.recs.s != NULL ? p : segment_load(store, os, &tmp, seg_path, SEGS_WANT_RECS);
			}
			if (!l.ok) {
				valid = false;
				continue;
			}
			valid &= seg_query(os, root, out, l.front, l.head, l.recs, cli.name, attr_mask, at, mode, tmp);
		}
	}
	out_flush(out);
	return valid ? 0 : 2;
}

// the query commands are one read path over an attribute mask: `refs`
// answers everything, `def` definitions only, `callers` call sites only,
// `assign` assignment sites only.
// one-shot calls find and refresh the index first, then scan it in CLI
// framing; the session scans the already-refreshed retained index in TSV
static int
cmd_lookup(Os *os, AppCtx *ctx, Cli cli, u8 attr_mask)
{
	Arena a = ctx->work;
	QueryReady ready = query_prepare(os, &a, ctx, cli);
	if (!ready.ok) {
		return 1;
	}
	int status = lookup_prepared(os, ctx, ready.root, ready.index, cli,
	                             attr_mask, LOOKUP_CLI, NULL, a);
	Out *err = ctx->err;
	if (status == 2) {
		out_str(err, S("dexter: index changed while querying\n"));
	}
	out_flush(err);
	if (status != 0 || ctx->out->err || err->err) {
		return 1;
	}
	return 0;
}

// print the refreshed syntax-keyword file and let the Vim glue source it
static int
cmd_vim_highlight(Os *os, AppCtx *ctx, Cli cli)
{
	Arena a = ctx->work;
	Out *out = ctx->out;
	QueryReady ready = query_prepare(os, &a, ctx, cli);
	if (!ready.ok) {
		return 1;
	}
	Str hl = path_join(&a, ready.index, S("highlight"));
	out_str(out, hl);
	out_str(out, S("\n"));
	out_flush(out);
	return out->err ? 1 : 0;
}
